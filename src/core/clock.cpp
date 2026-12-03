/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <thread>

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/math.h>

REXCVAR_DEFINE_BOOL(clock_no_scaling, false, "Clock",
                    "Disable clock scaling (inverted: false = scaling enabled)");

REXCVAR_DEFINE_BOOL(clock_source_raw, false, "Clock", "Use raw clock source without scaling");

namespace rex::chrono {

namespace {

constexpr uint64_t kFileTimeTicksPerSecond = 10000000;  // 100ns/10MHz resolution

// floor(value * numerator / denominator) without the 64-bit overflow of value * numerator, as long
// as the remainder times the numerator fits in 64 bits (the clock's ratios are small).
uint64_t MulDiv(uint64_t value, uint64_t numerator, uint64_t denominator) {
  const uint64_t quotient = value / denominator;
  const uint64_t remainder = value % denominator;
  return quotient * numerator + remainder * numerator / denominator;
}

// The point the guest tick count is computed from, and the ratios that convert from it. The guest
// tick count at host tick h is guest + (h - host) * ratio_num / ratio_den: a read writes nothing
// shared, and no remainder is dropped per read. Readers copy it without a lock (a sequence lock,
// odd while a writer replaces it); writers hold tick_mutex_. host == 0: not started yet.
struct TickState {
  uint64_t host = 0;
  uint64_t guest = 0;
  uint64_t ratio_num = 1;
  uint64_t ratio_den = 1;
  uint64_t time_num = 1;
  uint64_t time_den = 1;
};

struct SharedTickState {
  std::atomic<uint64_t> host{0};
  std::atomic<uint64_t> guest{0};
  std::atomic<uint64_t> ratio_num{1};
  std::atomic<uint64_t> ratio_den{1};
  std::atomic<uint64_t> time_num{1};
  std::atomic<uint64_t> time_den{1};
};

// Time scalar applied to all time operations.
std::atomic<double> guest_time_scalar_{1.0};
// Tick frequency of guest.
std::atomic<uint64_t> guest_tick_frequency_{Clock::host_tick_frequency_platform()};
// Base FILETIME of the guest system from app start.
std::atomic<uint64_t> guest_system_time_base_{Clock::QueryHostSystemTime()};

// Native guest ticks: the ratio between host and guest including time scaling (1:1, the guest
// frequency the host's, until a setter replaces it).
SharedTickState tick_state_;
std::atomic<uint32_t> tick_sequence_{0};
// Serializes the setters and the writers of tick_state_.
std::mutex tick_mutex_;

std::pair<uint64_t, uint64_t> SystemTimeRatio(uint64_t guest_tick_frequency) {
  uint64_t numerator = kFileTimeTicksPerSecond;
  uint64_t denominator = guest_tick_frequency;
  reduce_fraction(numerator, denominator);
  return {numerator, denominator};
}

// Reads the tick state. With a host tick pointer, the host tick count is read inside the read, so
// the result pairs the state with a host tick taken while it was current.
TickState ReadTickState(uint64_t* host_tick_count = nullptr) {
  for (;;) {
    const uint32_t before = tick_sequence_.load(std::memory_order_acquire);
    if (before & 1) {
      std::this_thread::yield();
      continue;
    }
    TickState state;
    state.host = tick_state_.host.load(std::memory_order_relaxed);
    state.guest = tick_state_.guest.load(std::memory_order_relaxed);
    state.ratio_num = tick_state_.ratio_num.load(std::memory_order_relaxed);
    state.ratio_den = tick_state_.ratio_den.load(std::memory_order_relaxed);
    state.time_num = tick_state_.time_num.load(std::memory_order_relaxed);
    state.time_den = tick_state_.time_den.load(std::memory_order_relaxed);
    if (host_tick_count) {
      *host_tick_count = Clock::QueryHostTickCount();
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    if (tick_sequence_.load(std::memory_order_relaxed) == before) {
      return state;
    }
  }
}

// Makes the sequence odd and returns the value that ends the write. Holds tick_mutex_.
uint32_t BeginTickWriteLocked() {
  const uint32_t sequence = tick_sequence_.load(std::memory_order_relaxed);
  tick_sequence_.store(sequence + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_seq_cst);
  return sequence + 2;
}

void EndTickWriteLocked(const TickState& state, uint32_t end_sequence) {
  tick_state_.host.store(state.host, std::memory_order_relaxed);
  tick_state_.guest.store(state.guest, std::memory_order_relaxed);
  tick_state_.ratio_num.store(state.ratio_num, std::memory_order_relaxed);
  tick_state_.ratio_den.store(state.ratio_den, std::memory_order_relaxed);
  tick_state_.time_num.store(state.time_num, std::memory_order_relaxed);
  tick_state_.time_den.store(state.time_den, std::memory_order_relaxed);
  tick_sequence_.store(end_sequence, std::memory_order_release);
}

uint64_t GuestTickFrom(const TickState& state, uint64_t host_tick_count) {
  const uint64_t host_tick_delta =
      host_tick_count > state.host ? host_tick_count - state.host : 0;
  return state.guest + MulDiv(host_tick_delta, state.ratio_num, state.ratio_den);
}

// Starts the tick state at its first use: guest tick count 0 now. Holds tick_mutex_.
TickState InitTickStateLocked() {
  TickState state = ReadTickState();
  if (state.host == 0) {
    const auto time_ratio = SystemTimeRatio(guest_tick_frequency_.load(std::memory_order_relaxed));
    state.time_num = time_ratio.first;
    state.time_den = time_ratio.second;
    const uint32_t end_sequence = BeginTickWriteLocked();
    state.host = Clock::QueryHostTickCount();
    state.guest = 0;
    EndTickWriteLocked(state, end_sequence);
  }
  return state;
}

// Returns the guest tick count at a host tick read while the returned state was current.
uint64_t LoadGuestTick(TickState& state) {
  uint64_t host_tick_count = 0;
  state = ReadTickState(&host_tick_count);
  while (state.host == 0) {
    {
      std::lock_guard<std::mutex> lock(tick_mutex_);
      InitTickStateLocked();
    }
    state = ReadTickState(&host_tick_count);
  }
  return GuestTickFrom(state, host_tick_count);
}

// Moves the start of the tick state to now with the old ratios, then replaces the ratios from the
// current frequency and scalar. Holds tick_mutex_.
void RebaseTickStateLocked() {
  const TickState before = InitTickStateLocked();

  // Create a rational number with numerator (first) and denominator (second)
  const double scalar = guest_time_scalar_.load(std::memory_order_relaxed);
  const uint64_t guest_frequency = guest_tick_frequency_.load(std::memory_order_relaxed);
  auto frac = std::make_pair(guest_frequency, Clock::QueryHostTickFrequency());
  // Doing it this way ensures we don't mess up our frequency scaling and
  // precisely controls the precision the guest_time_scalar_ can have.
  if (scalar > 1.0) {
    frac.first *= static_cast<uint64_t>(scalar * 10.0);
    frac.second *= 10;
  } else {
    frac.first *= 10;
    frac.second *= static_cast<uint64_t>(10.0 / scalar);
  }
  // Keep this a rational calculation and reduce the fraction
  reduce_fraction(frac);

  TickState state;
  state.ratio_num = frac.first;
  state.ratio_den = frac.second;
  const auto time_ratio = SystemTimeRatio(guest_frequency);
  state.time_num = time_ratio.first;
  state.time_den = time_ratio.second;
  // The host tick is read once the sequence is odd, so every reader of the old state read its
  // host tick before it: the guest tick count does not go back across the change.
  const uint32_t end_sequence = BeginTickWriteLocked();
  state.host = Clock::QueryHostTickCount();
  state.guest = GuestTickFrom(before, state.host);
  EndTickWriteLocked(state, end_sequence);
}

uint64_t GuestSystemTimeOffset(const TickState& state, uint64_t guest_tick_count) {
  return MulDiv(guest_tick_count, state.time_num, state.time_den);
}

// Offset of the current guest system file time relative to the guest base time.
uint64_t QueryGuestSystemTimeOffset() {
  if (REXCVAR_GET(clock_no_scaling)) {
    return Clock::QueryHostSystemTime() - guest_system_time_base_.load(std::memory_order_relaxed);
  }

  TickState state;
  const uint64_t guest_tick_count = LoadGuestTick(state);
  return GuestSystemTimeOffset(state, guest_tick_count);
}

}  // namespace

uint64_t Clock::QueryHostTickFrequency() {
#if REX_CLOCK_RAW_AVAILABLE
  if (REXCVAR_GET(clock_source_raw)) {
    return host_tick_frequency_raw();
  }
#endif
  return host_tick_frequency_platform();
}
uint64_t Clock::QueryHostTickCount() {
#if REX_CLOCK_RAW_AVAILABLE
  if (REXCVAR_GET(clock_source_raw)) {
    return host_tick_count_raw();
  }
#endif
  return host_tick_count_platform();
}

double Clock::guest_time_scalar() {
  return guest_time_scalar_.load(std::memory_order_relaxed);
}

void Clock::set_guest_time_scalar(double scalar) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return;
  }

  std::lock_guard<std::mutex> lock(tick_mutex_);
  guest_time_scalar_.store(scalar, std::memory_order_relaxed);
  RebaseTickStateLocked();
}

std::pair<uint64_t, uint64_t> Clock::guest_tick_ratio() {
  const TickState state = ReadTickState();
  return {state.ratio_num, state.ratio_den};
}

uint64_t Clock::guest_tick_frequency() {
  return guest_tick_frequency_.load(std::memory_order_relaxed);
}

void Clock::set_guest_tick_frequency(uint64_t frequency) {
  std::lock_guard<std::mutex> lock(tick_mutex_);
  guest_tick_frequency_.store(frequency, std::memory_order_relaxed);
  RebaseTickStateLocked();
}

uint64_t Clock::guest_system_time_base() {
  return guest_system_time_base_.load(std::memory_order_relaxed);
}

void Clock::set_guest_system_time_base(uint64_t time_base) {
  guest_system_time_base_.store(time_base, std::memory_order_relaxed);
}

uint64_t Clock::QueryGuestTickCount() {
  if (REXCVAR_GET(clock_no_scaling)) {
    // Nothing to update, calculate on the fly
    const uint64_t host_tick_count = QueryHostTickCount();
    const TickState state = ReadTickState();
    return MulDiv(host_tick_count, state.ratio_num, state.ratio_den);
  }

  TickState state;
  return LoadGuestTick(state);
}

uint64_t Clock::QueryGuestSystemTime() {
  if (REXCVAR_GET(clock_no_scaling)) {
    return Clock::QueryHostSystemTime();
  }

  auto guest_system_time_offset = QueryGuestSystemTimeOffset();
  return guest_system_time_base_.load(std::memory_order_relaxed) + guest_system_time_offset;
}

uint32_t Clock::QueryGuestUptimeMillis() {
  return static_cast<uint32_t>(std::min<uint64_t>(QueryGuestSystemTimeOffset() / 10000,
                                                  std::numeric_limits<uint32_t>::max()));
}

void Clock::SetGuestSystemTime(uint64_t system_time) {
  if (REXCVAR_GET(clock_no_scaling)) {
    // Time is fixed to host time.
    return;
  }

  // Query the filetime offset to calculate a new base time.
  std::lock_guard<std::mutex> lock(tick_mutex_);
  const TickState state = InitTickStateLocked();
  const uint64_t guest_system_time_offset =
      GuestSystemTimeOffset(state, GuestTickFrom(state, QueryHostTickCount()));
  guest_system_time_base_.store(system_time - guest_system_time_offset, std::memory_order_relaxed);
}

uint32_t Clock::ScaleGuestDurationMillis(uint32_t guest_ms) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return guest_ms;
  }

  constexpr uint64_t max = std::numeric_limits<uint32_t>::max();

  if (guest_ms >= max) {
    return max;
  } else if (!guest_ms) {
    return 0;
  }
  uint64_t scaled_ms =
      static_cast<uint64_t>((static_cast<uint64_t>(guest_ms) * guest_time_scalar()));
  return static_cast<uint32_t>(std::min(scaled_ms, max));
}

int64_t Clock::ScaleGuestDurationFileTime(int64_t guest_file_time) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return static_cast<uint64_t>(guest_file_time);
  }

  if (!guest_file_time) {
    return 0;
  } else if (guest_file_time > 0) {
    // Absolute time.
    uint64_t guest_time = Clock::QueryGuestSystemTime();
    int64_t relative_time = guest_file_time - static_cast<int64_t>(guest_time);
    int64_t scaled_time = static_cast<int64_t>(relative_time * guest_time_scalar());
    return static_cast<int64_t>(guest_time) + scaled_time;
  } else {
    // Relative time.
    uint64_t scaled_file_time =
        static_cast<uint64_t>((static_cast<uint64_t>(guest_file_time) * guest_time_scalar()));
    // TODO(benvanik): check for overflow?
    return scaled_file_time;
  }
}

void Clock::ScaleGuestDurationTimeval(int32_t* tv_sec, int32_t* tv_usec) {
  if (REXCVAR_GET(clock_no_scaling)) {
    return;
  }

  const double scalar = guest_time_scalar();
  uint64_t scaled_sec = static_cast<uint64_t>(static_cast<uint64_t>(*tv_sec) * scalar);
  uint64_t scaled_usec = static_cast<uint64_t>(static_cast<uint64_t>(*tv_usec) * scalar);
  if (scaled_usec > std::numeric_limits<uint32_t>::max()) {
    uint64_t overflow_sec = scaled_usec / 1000000;
    scaled_usec -= overflow_sec * 1000000;
    scaled_sec += overflow_sec;
  }
  *tv_sec = int32_t(scaled_sec);
  *tv_usec = int32_t(scaled_usec);
}

}  // namespace rex::chrono
