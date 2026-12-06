/**
******************************************************************************
* Xenia : Xbox 360 Emulator Research Project                                 *
******************************************************************************
* Copyright 2021 Ben Vanik. All rights reserved.                             *
* Released under the BSD license - see LICENSE in the root for more details. *
******************************************************************************
*
* @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
*/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include <rex/audio/xma/context.h>
#include <rex/audio/xma/decoder.h>
#include <rex/audio/xma/helpers.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/memory/ring_buffer.h>
#include <rex/platform.h>
#include <rex/stream.h>
#include <rex/test_switches.h>

extern "C" {
#if REX_COMPILER_MSVC
#pragma warning(push)
#pragma warning(disable : 4101 4244 5033)
#endif
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
#if REX_COMPILER_MSVC
#pragma warning(pop)
#endif
}  // extern "C"

// Credits for most of this code goes to:
// https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c

// Stream starts and pass ends, for titles that loop a sound by starting its stream again on the
// same context (no clear, no hardware loop fields) and skipping the first 384 samples each time,
// as FMOD does. Two changes, both only on a context with no hardware loop (loop_count 0):
//  - A frame whose header has the start-skip field begins a new stream: the previous stream's
//    held tail (the last frame's 320 samples in carry_frame_) and the codec's overlap history are
//    dropped first, so the new stream decodes exactly as on a cleared context. Without this the
//    old tail and 192 samples of start padding come out in front of the new stream: after a
//    384-sample skip, a 512-sample near-silent hole before the sound.
//  - Every stream begun that way has its last 384 output samples crossfaded (raised cosine) into
//    its own first 384 output samples, the lead-in the title skips, when its last frame (the frame
//    with the end-skip field) is decoded. The output of a stream stops at the start of its last
//    frame (that frame's samples stay held), 128-512 samples before the sound's end; the lead-in
//    runs continuously into the sample the next pass starts on, so the join no longer steps, the
//    first join of a new voice included. A sound that is not played again ends in a 384-sample
//    fade towards its lead-in (near silence) instead of a cut 128-512 samples short of its end.
//    Not when the pass ends much quieter than its lead-in ends (PassEndHoldsLevel).
// Buffer refills of a running stream carry no start-skip field and keep their held tail.
// Evidence (Forza Motorsport 4, disc 1): in all 3,769 mono engine, turbo and road-noise samples,
// 115 stereo UI sounds and the music stream, every first frame carries the start-skip field and
// no other frame does (382,186 middle frames); the end-skip field (0-384) is in the last frame of
// all but 22 UI sounds and nowhere else. Restarting each of the 3,694 engine loops three times on
// one context in an offline harness over this decoder: the join step falls from a median of
// -12.6 to -42.2 dBFS (60 % to 0 % of joins over 8 times the sound's roughness), the first join
// included, and the 512-sample near-silent gap after each restart is gone; streams with no
// end-skip frame, double-buffered or late second buffers, and hardware loops decode
// bit-identically with this on or off.
REXCVAR_DEFINE_BOOL(xma_stream_restart_fix, true, "Audio",
                    "XMA: a new stream drops the previous stream's held samples, and every "
                    "stream's end is crossfaded into its skipped lead-in (smooth loop joins for "
                    "titles that loop by restarting the stream). On by default; false gives the "
                    "old decoding, to compare");

namespace rex::audio {

using stream::BitStream;

const uint32_t XmaContext::kBitsPerPacketHeader;
const uint32_t XmaContext::kOutputMaxSizeBytes;

namespace {

// Stream statistics (TestSwitch::kXmaStreamStats). Totals over all contexts since the first Work,
// logged every 10 s. A "run-dry" is a Work after which no input buffer is valid; the next input a
// context gets after one (or after a clear) starts a stream. It is classed by where its buffer is:
// right after the last buffer used (contiguous: the same data carried on after an underrun); at
// the start of the last buffer or of the stream that ran dry, split by the buffer's first packet
// against the one seen there before - the same data read from the first frame (a restart), the
// same data read from elsewhere in it (a seek), or new data at that address (a refilled buffer:
// the same stream carrying on); or elsewhere (other data). The decoder still holding the last
// frame's tail at that moment (carry_valid_) is what joins the old stream's end onto the new one.
// A hand-off is a Work that moved to the other input buffer with input still valid: the
// double-buffered case, which starts no stream.
enum StatsEvent : int {
  kStatsDryHeld,
  kStatsDryEmpty,
  kStatsResumeContiguous,
  kStatsResumeRestart,
  kStatsResumeSeek,
  kStatsResumeRefill,
  kStatsResumeElsewhere,
  kStatsResumeNothingHeld,
  kStatsClearHeld,
  kStatsReleaseHeld,
  kStatsHandoff,
  kStatsError4Entered,
  kStatsError4ClearedByTitle,
  kStatsError4EndedByClear,
  kStatsEventCount,
};
constexpr const char* kStatsEventNames[kStatsEventCount] = {
    "ran dry, last frame held", "ran dry, nothing held", "resumed contiguous (tail held)",
    "restarted, same data from its first frame (tail held)",
    "same data read from elsewhere (tail held)", "same address, new data (tail held)",
    "resumed elsewhere (tail held)",
    "resumed, nothing held", "tail dropped by a clear", "tail dropped by a release",
    "buffer hand-offs", "error 4 entered", "error 4 cleared by the title",
    "error 4 ended by a clear or release"};
constexpr int kStatsKindCount = 4;  // (stereo ? 2 : 0) + (looping ? 1 : 0)
constexpr const char* kStatsKindNames[kStatsKindCount] = {"mono", "mono looped", "stereo",
                                                          "stereo looped"};

std::atomic<uint32_t> g_stats[kStatsEventCount][kStatsKindCount];
std::atomic<int64_t> g_stats_error4_cleared_ns{0};
std::atomic<int64_t> g_stats_error4_longest_ns{0};
std::atomic<int32_t> g_stats_error4_now{0};
std::mutex g_stats_report_mutex;
int64_t g_stats_first_ns = 0;
int64_t g_stats_next_report_ns = 0;

bool StatsOn() {
  static const bool on = rex::GetTestSwitch(rex::TestSwitch::kXmaStreamStats) != nullptr;
  return on;
}

int64_t StatsNow() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int StatsKind(const rex::audio::XMA_CONTEXT_DATA& data) {
  return (data.is_stereo ? 2 : 0) + (data.loop_count ? 1 : 0);
}

void StatsCount(StatsEvent event, int kind) {
  g_stats[event][kind].fetch_add(1, std::memory_order_relaxed);
}

void StatsError4Ended(int64_t since, StatsEvent how, int kind) {
  const int64_t held = StatsNow() - since;
  StatsCount(how, kind);
  if (how == kStatsError4ClearedByTitle) {
    g_stats_error4_cleared_ns.fetch_add(held, std::memory_order_relaxed);
  }
  int64_t longest = g_stats_error4_longest_ns.load(std::memory_order_relaxed);
  while (held > longest &&
         !g_stats_error4_longest_ns.compare_exchange_weak(longest, held, std::memory_order_relaxed)) {
  }
  g_stats_error4_now.fetch_sub(1, std::memory_order_relaxed);
}

void StatsMaybeReport() {
  std::unique_lock<std::mutex> lock(g_stats_report_mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    return;
  }
  const int64_t now = StatsNow();
  if (!g_stats_first_ns) {
    g_stats_first_ns = now;
    g_stats_next_report_ns = now + 10'000'000'000ll;
    return;
  }
  if (now < g_stats_next_report_ns) {
    return;
  }
  g_stats_next_report_ns += 10'000'000'000ll;
  std::string line;
  for (int e = 0; e < kStatsEventCount; ++e) {
    uint32_t total = 0;
    std::string kinds;
    for (int k = 0; k < kStatsKindCount; ++k) {
      const uint32_t n = g_stats[e][k].load(std::memory_order_relaxed);
      total += n;
      if (n) {
        kinds += (kinds.empty() ? "" : ", ") + std::string(kStatsKindNames[k]) + " " +
                 std::to_string(n);
      }
    }
    line += "; " + std::string(kStatsEventNames[e]) + " " + std::to_string(total);
    if (!kinds.empty()) {
      line += " (" + kinds + ")";
    }
  }
  uint32_t cleared = 0;
  for (int k = 0; k < kStatsKindCount; ++k) {
    cleared += g_stats[kStatsError4ClearedByTitle][k].load(std::memory_order_relaxed);
  }
  const int64_t cleared_ns = g_stats_error4_cleared_ns.load(std::memory_order_relaxed);
  REXAPU_INFO("[xma stats] {:.0f} s{}; error 4 now {}, cleared by the title after {:.1f} ms on average, "
              "longest stay {:.1f} ms",
              (now - g_stats_first_ns) / 1e9, line,
              g_stats_error4_now.load(std::memory_order_relaxed),
              cleared ? cleared_ns / 1e6 / cleared : 0.0,
              g_stats_error4_longest_ns.load(std::memory_order_relaxed) / 1e6);
}

}  // namespace

XmaContext::XmaContext()
    : work_completion_event_(rex::thread::Event::CreateAutoResetEvent(false)) {}

XmaContext::~XmaContext() {
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
}

int XmaContext::Setup(uint32_t id, memory::Memory* memory, uint32_t guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  // Allocate ffmpeg stuff:
  av_packet_ = av_packet_alloc();
  assert_not_null(av_packet_);
  av_packet_->buf = av_buffer_alloc(128 * 1024);

  // find the XMA2 audio decoder
  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_ERROR("XmaContext {}: Codec not found", id);
    return 1;
  }

  av_context_ = avcodec_alloc_context3(av_codec_);
  if (!av_context_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate context", id);
    return 1;
  }

  // Initialize these to 0. They'll actually be set later.
  av_context_->channels = 0;
  av_context_->sample_rate = 0;

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate frame", id);
    return 1;
  }

  // FYI: We're purposely not opening the codec here. That is done later.
  return 0;
}

bool XmaContext::Work() {
  if (!is_allocated() || !is_enabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(false);

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;

  // Stream statistics: looks at the context before this Work and, through the guard, at what this
  // Work stored; neither changes the context or the output.
  struct StatsGuard {
    XmaContext* context;
    const uint8_t* ptr;
    ~StatsGuard() {
      if (context) {
        context->StatsWorkEnd(ptr);
      }
    }
  } stats_guard{StatsOn() ? this : nullptr, context_ptr};
  if (stats_guard.context) {
    StatsWorkBegin(data);
  }

  if (!data.output_buffer_valid) {
    return true;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);

  // Consume-only context: no input, just drain remaining subframes.
  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0) {
      return true;
    }
    Consume(&output_rb, &data);
    data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  // Minimum free blocks needed before attempting a decode.
  // Use subframe_decode_count (clamped to 1) instead of full frame size.
  const uint32_t effective_sdc = std::max(static_cast<uint32_t>(1), data.subframe_decode_count);
  const int32_t minimum_subframe_decode_count =
      static_cast<int32_t>(effective_sdc) + data.output_buffer_padding;

  if (minimum_subframe_decode_count > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count) {
    Decode(&data);
    Consume(&output_rb, &data);

    if (!data.IsAnyInputBufferValid() || data.error_status == 4) {
      break;
    }
  }

  data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;

  if (output_rb.empty()) {
    data.output_buffer_valid = 0;
  }

  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

void XmaContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(true);
}

bool XmaContext::Block(bool poll) {
  if (!lock_.try_lock()) {
    if (poll) {
      return false;
    }
    lock_.lock();
  }
  lock_.unlock();
  return true;
}

void XmaContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_NOISY_DEBUG("XmaContext: reset context {}", id());

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  if (StatsOn()) {
    StatsReset(false);
  }
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XmaContext::StatsWorkBegin(const XMA_CONTEXT_DATA& data) {
  if (stats_error4_since_ && data.error_status != 4) {
    StatsError4Ended(stats_error4_since_, kStatsError4ClearedByTitle, stats_kind_);
    stats_error4_since_ = 0;
  }
  stats_current_buffer_ = data.current_buffer;
  stats_began_on_input_ = data.IsCurrentInputBufferValid();
  if (!data.IsAnyInputBufferValid()) {
    return;
  }
  stats_kind_ = StatsKind(data);
  const uint8_t buffer =
      data.IsCurrentInputBufferValid() ? data.current_buffer : data.current_buffer ^ 1;
  const uint32_t start = data.GetInputBufferAddress(buffer);
  // The buffer's first packet, hashed when a buffer address is first seen and at a stream start
  // (FNV-1a over its 2 KB; the decoder reads the same packet next).
  uint64_t hash = 0;
  if (stats_dry_ || start != stats_buffer_start_) {
    memory()->ProvidePhysicalMemory(start, kBytesPerPacket);
    const uint8_t* packet = memory()->TranslatePhysical(start);
    hash = 1469598103934665603ull;
    for (uint32_t i = 0; i < kBytesPerPacket; ++i) {
      hash = (hash ^ packet[i]) * 1099511628211ull;
    }
  }
  if (stats_dry_) {
    const bool same_as_buffer = start == stats_buffer_start_;
    const bool same_as_stream = start == stats_stream_start_;
    if (!carry_valid_) {
      StatsCount(kStatsResumeNothingHeld, stats_kind_);
    } else if (start == stats_buffer_end_) {
      StatsCount(kStatsResumeContiguous, stats_kind_);
    } else if (same_as_buffer || same_as_stream) {
      const uint64_t before = same_as_buffer ? stats_buffer_hash_ : stats_stream_hash_;
      if (hash != before) {
        StatsCount(kStatsResumeRefill, stats_kind_);
      } else if (data.input_buffer_read_offset <=
                 std::max(kBitsPerPacketHeader,
                          xma::GetPacketFrameOffset(memory()->TranslatePhysical(start)))) {
        StatsCount(kStatsResumeRestart, stats_kind_);
      } else {
        StatsCount(kStatsResumeSeek, stats_kind_);
      }
    } else {
      StatsCount(kStatsResumeElsewhere, stats_kind_);
    }
    stats_stream_start_ = start;
    stats_stream_hash_ = hash;
    stats_dry_ = false;
  }
  if (hash) {
    stats_buffer_hash_ = hash;
  }
  stats_buffer_start_ = start;
  stats_buffer_end_ = start + data.GetInputBufferPacketCount(buffer) * kBytesPerPacket;
}

void XmaContext::StatsWorkEnd(const uint8_t* context_ptr) {
  const XMA_CONTEXT_DATA data(context_ptr);
  const bool dry = !data.IsAnyInputBufferValid();
  if (dry && !stats_dry_) {
    StatsCount(carry_valid_ ? kStatsDryHeld : kStatsDryEmpty, stats_kind_);
  } else if (!dry && stats_began_on_input_ && data.current_buffer != stats_current_buffer_) {
    StatsCount(kStatsHandoff, stats_kind_);
  }
  stats_dry_ = stats_dry_ || dry;
  if (data.error_status == 4 && !stats_error4_since_) {
    stats_error4_since_ = StatsNow();
    StatsCount(kStatsError4Entered, stats_kind_);
    g_stats_error4_now.fetch_add(1, std::memory_order_relaxed);
  }
  StatsMaybeReport();
}

void XmaContext::StatsReset(bool release) {
  if (carry_valid_) {
    StatsCount(release ? kStatsReleaseHeld : kStatsClearHeld, stats_kind_);
  }
  if (stats_error4_since_) {
    StatsError4Ended(stats_error4_since_, kStatsError4EndedByClear, stats_kind_);
    stats_error4_since_ = 0;
  }
  stats_dry_ = true;
  stats_buffer_start_ = stats_buffer_end_ = stats_stream_start_ = 0;
}

void XmaContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  ResetDecoderState();
}

void XmaContext::ResetDecoderState() {
  // A freed or re-initialized context is a new logical stream, so the previous
  // wave's MDCT overlap-add tail must not survive into frame 0 of the next one.
  // avcodec_flush_buffers() cannot drop it: ff_xmaframes_decoder declares no
  // flush callback, so the call never reaches the code clearing channel[].out.
  // Invalidating the cached format makes PrepareDecoder reopen the codec on the
  // next decode, which does discard the history.
  if (av_context_) {
    av_context_->sample_rate = 0;
    av_context_->channels = 0;
  }
  raw_frame_.fill(0);
  decoded_frame_.fill(0);
  carry_frame_.fill(0);
  carry_valid_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  current_frame_remaining_subframes_ = 0;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
  // xma_stream_restart_fix: no stream end is changed until the next stream start.
  stream_active_ = false;
  stream_lead_in_valid_ = false;
}

void XmaContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(false);
}

void XmaContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  assert_true(is_allocated());

  set_is_allocated(false);
  if (StatsOn()) {
    StatsReset(true);
  }
  ResetDecoderState();
  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XmaContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XmaContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  if (!IsAtLoopEnd(*data)) {
    return;
  }

  const uint32_t loop_start = std::max(kBitsPerPacketHeader, data->loop_start);

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XmaContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

int16_t XmaContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    assert_always();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    assert_always();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<int16_t>(packet_number);
}

uint32_t XmaContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

uint8_t* XmaContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) {
  memory()->ProvidePhysicalMemory(data->GetCurrentInputBufferAddress(),
                                  GetCurrentInputBufferSize(data));
  return memory()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

uint32_t XmaContext::GetAmountOfBitsToRead(uint32_t remaining_stream_bits, uint32_t frame_size) {
  return std::min(remaining_stream_bits, frame_size);
}

const uint8_t* XmaContext::GetNextPacket(XMA_CONTEXT_DATA* data, uint32_t next_packet_index,
                                         uint32_t current_input_packet_count) {
  if (next_packet_index < current_input_packet_count) {
    memory()->ProvidePhysicalMemory(
        data->GetCurrentInputBufferAddress() + next_packet_index * kBytesPerPacket,
        kBytesPerPacket);
    return memory()->TranslatePhysical(data->GetCurrentInputBufferAddress()) +
           next_packet_index * kBytesPerPacket;
  }

  const uint8_t next_buffer_index = data->current_buffer ^ 1;
  if (!data->IsInputBufferValid(next_buffer_index)) {
    return nullptr;
  }

  const uint32_t next_buffer_address = data->GetInputBufferAddress(next_buffer_index);
  if (!next_buffer_address) {
    REXAPU_ERROR("XmaContext {}: Buffer marked valid but has null pointer!", id());
    return nullptr;
  }

  memory()->ProvidePhysicalMemory(next_buffer_address, kBytesPerPacket);
  return memory()->TranslatePhysical(next_buffer_address);
}

uint32_t XmaContext::GetNextPacketReadOffset(uint8_t* buffer, uint32_t next_packet_index,
                                             uint32_t current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    uint8_t* next_packet = buffer + (next_packet_index * kBytesPerPacket);
    const uint32_t packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    if (packet_frame_offset <= kMaxFrameSizeinBits) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }
    next_packet_index++;
  }

  return kBitsPerPacketHeader;
}

memory::RingBuffer XmaContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const uint32_t output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const uint32_t output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const uint32_t output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XmaContext {}: Output buffer exceeds expected size! "
        "(Actual: {} Max: {})",
        id(), output_capacity, kOutputMaxSizeBytes);
  }

  memory()->ProvidePhysicalMemory(data->output_buffer_ptr, output_capacity);
  uint8_t* output_buffer = memory()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.set_read_offset(output_read_offset);
  output_rb.set_write_offset(output_write_offset);
  remaining_subframe_blocks_in_output_buffer_ =
      static_cast<int32_t>(output_rb.write_count()) / kOutputBytesPerBlock;

  return output_rb;
}

kPacketInfo XmaContext::GetPacketInfo(uint8_t* packet, uint32_t frame_offset) {
  kPacketInfo packet_info = {};

  const uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame_ = 0;
    packet_info.current_frame_size_ = first_frame_offset - frame_offset;
  }

  while (true) {
    if (stream.BitsRemaining() < kBitsPerFrameHeader) {
      break;
    }

    const uint64_t frame_size = stream.Peek(kBitsPerFrameHeader);
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      break;
    }

    if (stream.offset_bits() == frame_offset) {
      packet_info.current_frame_ = packet_info.frame_count_;
      packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
    }

    packet_info.frame_count_++;

    if (frame_size > stream.BitsRemaining()) {
      break;
    }

    stream.Advance(frame_size - 1);

    if (stream.Read(1) == 0) {
      break;
    }
  }

  if (xma::IsPacketXma2Type(packet)) {
    const uint8_t xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count_) {
      if (packet_info.current_frame_size_ == 0) {
        packet_info.current_frame_ = packet_info.frame_count_;
      }
      packet_info.frame_count_ = xma2_frame_count;
    }
  }
  return packet_info;
}

void XmaContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, uint8_t* context_ptr) {
  XMA_CONTEXT_DATA fresh(context_ptr);

  fresh.loop_count = data.loop_count;
  fresh.output_buffer_write_offset = data.output_buffer_write_offset;
  if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
    fresh.input_buffer_0_valid = 0;
  }
  if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
    fresh.input_buffer_1_valid = 0;
  }

  if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
    fresh.output_buffer_valid = 0;
  }

  fresh.input_buffer_read_offset = data.input_buffer_read_offset;
  fresh.error_status = data.error_status;
  fresh.current_buffer = data.current_buffer;
  fresh.output_buffer_read_offset = data.output_buffer_read_offset;

  fresh.Store(context_ptr);
}

void XmaContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return;
  }

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return;
    }
  }

  const uint8_t effective_sdc = std::max(static_cast<uint32_t>(1), data->subframe_decode_count);
  int8_t subframes_to_write = std::min(static_cast<int8_t>(current_frame_remaining_subframes_),
                                       static_cast<int8_t>(effective_sdc));

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    const int8_t remaining_until_limit = static_cast<int8_t>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  const int8_t raw_frame_read_offset =
      ((kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo) -
      current_frame_remaining_subframes_;

  output_rb->Write(raw_frame_.data() + (kOutputBytesPerBlock * raw_frame_read_offset),
                   subframes_to_write * kOutputBytesPerBlock);

  const int8_t headroom = (current_frame_remaining_subframes_ - subframes_to_write == 0)
                              ? data->output_buffer_padding
                              : 0;

  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  current_frame_remaining_subframes_ -= subframes_to_write;
}

int XmaContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  uint32_t channels = is_two_channel ? 2 : 1;
  if (av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_NOISY_DEBUG("XmaContext {}: Codec reinit: rate {} -> {}, channels {} -> {}", id(),
                       av_context_->sample_rate, sample_rate, av_context_->channels, channels);
    avcodec_free_context(&av_context_);
    av_context_ = avcodec_alloc_context3(av_codec_);

    av_context_->sample_rate = sample_rate;
    av_context_->channels = channels;
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, NULL) < 0) {
      REXAPU_ERROR("XmaContext: Failed to reopen FFmpeg context");
      return -1;
    }
    return 1;
  }
  return 0;
}

void XmaContext::PreparePacket(uint32_t frame_size, uint32_t frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  assert_true(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XmaContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) {
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error sending packet for decoding: {} ({})", id(), errbuf, ret);
    return false;
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error during decoding: {} ({})", id(), errbuf, ret);
    return false;
  }
  return true;
}

void XmaContext::Decode(XMA_CONTEXT_DATA* data) {
  SCOPE_profile_cpu_f("apu");

  if (!data->IsAnyInputBufferValid()) {
    return;
  }

  if (current_frame_remaining_subframes_ > 0) {
    return;
  }

  if (!data->IsCurrentInputBufferValid()) {
    SwapInputBuffer(data);
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
  }

  uint8_t* current_input_buffer = GetCurrentInputBuffer(data);

  input_buffer_.fill(0);

  // Loop-end frame: decode it here (output limited to loop_subframe_end),
  // jump to loop_start afterwards in the next-offset step.
  const bool is_loop_end_frame = IsAtLoopEnd(*data);
  if (data->loop_count > 0 && data->loop_end < kBitsPerPacketHeader) {
    // Once per run, so a log shows whether a title sets such a loop (it used to be taken as a loop
    // end at the first frame of every input buffer).
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
      REXAPU_INFO("XmaContext {}: loop end {} lies inside the packet header (loop count {}): no loop",
                  id(), static_cast<uint32_t>(data->loop_end),
                  static_cast<uint32_t>(data->loop_count));
    }
  }

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XmaContext {}: Error - Received 0 for output_buffer_block_count!", id());
    return;
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const uint32_t current_input_size = GetCurrentInputBufferSize(data);
  const uint32_t current_input_packet_count = current_input_size / kBytesPerPacket;

  const int16_t packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XmaContext {}: Invalid packet index. Input read offset: {}", id(),
                 static_cast<uint32_t>(data->input_buffer_read_offset));
    return;
  }

  uint8_t* packet = current_input_buffer + (packet_index * kBytesPerPacket);
  const uint32_t packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  uint32_t relative_offset = data->input_buffer_read_offset % kBitsPerPacket;

  if (relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  const uint8_t skip_count = xma::GetPacketSkipCount(packet);

  // Full packet skip (0xFF) -- no new frames begin in this packet.
  if (skip_count == 0xFF) {
    uint32_t next_input_offset =
        GetNextPacketReadOffset(current_input_buffer, packet_index + 1, current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  kPacketInfo packet_info = GetPacketInfo(packet, relative_offset);
  const uint32_t packet_to_skip = skip_count + 1;
  const uint32_t next_packet_index = packet_index + packet_to_skip;

  // Frame header split across packet boundary.
  if (packet_info.current_frame_size_ == 0) {
    const uint8_t* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet) {
      SwapInputBuffer(data);
      return;
    }
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                kBytesPerPacketData);

    BitStream combined(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
    combined.SetOffset(relative_offset - kBitsPerPacketHeader);

    uint64_t frame_size = combined.Peek(kBitsPerFrameHeader);
    if (frame_size == xma::kMaxFrameLength) {
      data->error_status = 4;
      return;
    }
    packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
  }

  BitStream stream(current_input_buffer, (packet_index + 1) * kBitsPerPacket);
  stream.SetOffset(data->input_buffer_read_offset);

  const uint64_t bits_to_copy = GetAmountOfBitsToRead(static_cast<uint32_t>(stream.BitsRemaining()),
                                                      packet_info.current_frame_size_);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XmaContext {}: There are no bits to copy!", id());
    SwapInputBuffer(data);
    return;
  }

  if (packet_info.isLastFrameInPacket()) {
    if (stream.BitsRemaining() < packet_info.current_frame_size_) {
      const uint8_t* next_packet =
          GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet) {
        data->error_status = 4;
        return;
      }
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }
  }

  std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);

  stream = BitStream(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
  stream.SetOffset(relative_offset - kBitsPerPacketHeader);

  xma_frame_.fill(0);

  const uint32_t padding_start =
      static_cast<uint8_t>(stream.Copy(xma_frame_.data() + 1, packet_info.current_frame_size_));

  // xma_stream_restart_fix (see the top of this file); not with the hardware loop, whose joins
  // are exact: neither while a loop count is left nor on the frame a loop jump lands on (the last
  // jump leaves the count at 0, and the loop start is often the stream's first frame).
  const bool stream_fix = REXCVAR_GET(xma_stream_restart_fix) && data->loop_count == 0;
  {
    // Once per run, so a log shows which decoding a session had.
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true, std::memory_order_relaxed)) {
      REXAPU_INFO("XMA stream restarts and pass-end crossfade {} (xma_stream_restart_fix)",
                  REXCVAR_GET(xma_stream_restart_fix) ? "on" : "off");
    }
  }
  FrameSkips skips;
  if (stream_fix) {
    skips = ReadFrameSkips(xma_frame_.data(), 8 + padding_start, packet_info.current_frame_size_,
                           data->is_stereo ? 2 : 1);
    if (skips.parsed && skips.start && !loop_start_skip_pending_) {
      BeginStream();
    }
  }

  decoded_frame_.fill(0);

  if (PrepareDecoder(data->sample_rate, bool(data->is_stereo)) == 1) {
    // Reopening the codec restarts its output; the carried tail belongs to the
    // old stream.
    carry_valid_ = false;
  }
  PreparePacket(packet_info.current_frame_size_, padding_start);
  const bool decoded = DecodePacket(av_context_, av_packet_, av_frame_);
  if (decoded) {
    ConvertFrame(reinterpret_cast<const uint8_t**>(&av_frame_->data), bool(data->is_stereo),
                 decoded_frame_.data());

    // Realign the decoder's output onto the bitstream's sample numbering: the
    // samples of the frame just decoded run from kDecoderStartPadding into this
    // block and finish in the head of the next one.
    const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
    const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;

    // Loop end: limit output to subframes 0..loop_subframe_end.
    const uint8_t decoded_output_limit =
        is_loop_end_frame ? static_cast<uint8_t>((data->loop_subframe_end + 1) << data->is_stereo)
                          : 0;
    // Loop start: skip leading subframes per loop_subframe_skip. skip == 4
    // means the whole frame is a warm-up frame (frame-aligned loop start):
    // decode seeds the codec state, output is fully discarded.
    const uint8_t decoded_start_skip =
        loop_start_skip_pending_ ? static_cast<uint8_t>(data->loop_subframe_skip << data->is_stereo)
                                 : 0;
    loop_start_skip_pending_ = false;

    if (carry_valid_) {
      std::memcpy(raw_frame_.data(), carry_frame_.data(), carry_bytes);
      std::memcpy(raw_frame_.data() + carry_bytes, decoded_frame_.data(), pad_bytes);

      current_frame_remaining_subframes_ = 4 << data->is_stereo;
      loop_frame_output_limit_ = pending_output_limit_;
      current_frame_remaining_subframes_ -=
          std::min(pending_start_skip_, current_frame_remaining_subframes_);

      if (stream_fix && stream_active_) {
        const bool whole = current_frame_remaining_subframes_ == (4 << data->is_stereo) &&
                           loop_frame_output_limit_ == 0;
        if (stream_output_frames_ == 0) {
          // The stream's first output frame: its first 384 samples are the lead-in.
          if (whole) {
            std::memcpy(stream_lead_in_.data(), raw_frame_.data(),
                        kStreamLeadInSamples * kBytesPerSample << data->is_stereo);
            stream_lead_in_valid_ = true;
          }
        } else if (skips.parsed && skips.end && whole && stream_lead_in_valid_ &&
                   PassEndHoldsLevel(bool(data->is_stereo))) {
          // The stream's last frame: this is the pass's last output frame.
          CrossfadePassEnd(bool(data->is_stereo));
        }
        ++stream_output_frames_;
      }
    }

    std::memcpy(carry_frame_.data(), decoded_frame_.data() + pad_bytes, carry_bytes);
    carry_valid_ = true;
    pending_output_limit_ = decoded_output_limit;
    pending_start_skip_ = decoded_start_skip;
  } else {
    // A dropped frame breaks the carry's adjacency; re-prime rather than splice
    // two blocks that are not neighbors.
    carry_valid_ = false;
    stream_active_ = false;
  }
  if (stream_fix && skips.parsed && skips.end) {
    stream_active_ = false;  // the stream's last frame: nothing more to change until the next start
  }

  // Compute where to go next.
  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  if (!packet_info.isLastFrameInPacket()) {
    const uint32_t next_frame_offset =
        (data->input_buffer_read_offset + bits_to_copy) % kBitsPerPacket;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + next_frame_offset;
    return;
  }

  uint32_t next_input_offset =
      GetNextPacketReadOffset(current_input_buffer, next_packet_index, current_input_packet_count);

  if (next_input_offset == kBitsPerPacketHeader) {
    SwapInputBuffer(data);
    if (data->IsAnyInputBufferValid()) {
      memory()->ProvidePhysicalMemory(data->GetCurrentInputBufferAddress(), kBytesPerPacket);
      next_input_offset = xma::GetPacketFrameOffset(
          memory()->TranslatePhysical(data->GetCurrentInputBufferAddress()));

      if (next_input_offset > kMaxFrameSizeinBits) {
        SwapInputBuffer(data);
        return;
      }
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

XmaContext::FrameSkips XmaContext::ReadFrameSkips(const uint8_t* bits, uint32_t frame_offset,
                                                  uint32_t frame_bits, uint32_t channels) {
  // The XMA frame header in the order FFmpeg's decoder reads it (wmaprodec.c decode_frame with
  // XMA's decode flags 0x10d6): the 15-bit length; the tile header (decode_tilehdr: up to 4
  // subframes of 512 >> 0..2 samples, a "fixed layout" bit, per-channel bits only when the
  // channels split differently, a length code 1 bit + 1 bit, none at the last 128 samples); with
  // two channels a post-process bit (then a bit and 4 x 2 x 2 bits); 8 bits of DRC gain; then a
  // skip bit, and under it a start-skip bit with 10 bits and an end-skip bit with 10 bits.
  FrameSkips skips;
  const uint32_t end = frame_offset + frame_bits;
  uint32_t pos = frame_offset;
  bool ok = channels >= 1 && channels <= 2;
  auto get = [&](uint32_t count) -> uint32_t {
    if (!ok || pos + count > end) {
      ok = false;
      return 0;
    }
    uint32_t value = 0;
    for (uint32_t i = 0; i < count; ++i, ++pos) {
      value = (value << 1) | ((bits[pos >> 3] >> (7 - (pos & 7))) & 1);
    }
    return value;
  };
  get(kBitsPerFrameHeader);
  uint32_t samples[2] = {0, 0};
  const bool fixed_layout = get(1) != 0;
  uint32_t min_length = 0;
  uint32_t channels_for_subframe = channels;
  for (int guard = 0; ok && min_length < kSamplesPerFrame; ++guard) {
    if (guard >= 16) {
      ok = false;
      break;
    }
    bool contains[2] = {false, false};
    for (uint32_t c = 0; c < channels; ++c) {
      if (samples[c] == min_length) {
        contains[c] = fixed_layout || channels_for_subframe == 1 ||
                      min_length == kSamplesPerFrame - kSamplesPerSubframe || get(1) != 0;
      }
    }
    uint32_t length = kSamplesPerSubframe;
    if (min_length != kSamplesPerFrame - kSamplesPerSubframe) {
      const uint32_t shift = get(1) ? 1 + get(1) : 0;
      length = kSamplesPerFrame >> shift;
    }
    min_length += length;
    for (uint32_t c = 0; c < channels; ++c) {
      if (contains[c]) {
        samples[c] += length;
        if (samples[c] > kSamplesPerFrame) {
          ok = false;
        }
      } else if (samples[c] <= min_length) {
        if (samples[c] < min_length) {
          channels_for_subframe = 0;
          min_length = samples[c];
        }
        ++channels_for_subframe;
      }
    }
  }
  if (channels > 1 && get(1)) {
    if (get(1)) {
      get(4 * channels * channels);
    }
  }
  get(8);
  if (get(1)) {
    if (get(1)) {
      skips.start = true;
      get(10);
    }
    if (get(1)) {
      skips.end = true;
      get(10);
    }
  }
  skips.parsed = ok;
  return skips;
}

void XmaContext::BeginStream() {
  stream_active_ = true;
  stream_lead_in_valid_ = false;
  stream_output_frames_ = 0;
  // The previous stream's held tail and the codec's overlap history are not part of this one: as
  // on a cleared context (ResetDecoderState's decoder half), the codec reopens on this decode.
  if (carry_valid_ || (av_context_ && av_context_->sample_rate != 0)) {
    if (av_context_) {
      av_context_->sample_rate = 0;
      av_context_->channels = 0;
    }
    carry_valid_ = false;
    pending_output_limit_ = 0;
    pending_start_skip_ = 0;
  }
}

bool XmaContext::PassEndHoldsLevel(bool is_two_channel) const {
  // The crossfade ends on the lead-in's last samples. A sound that ends in silence after a loud
  // start would end on a 10 ms echo of its start instead (FM4's UI_Purchasing_Share_1_V2: its
  // last sample from silence to -25 dBFS), so the fade is made only when the pass's last 64
  // samples are at least half as loud (rms, all channels) as the lead-in's last 64. Evidence: the
  // fade then stays on 3,684 of FM4's 3,694 engine loops and all 140 speech lines, and no UI
  // sound's end gets louder.
  const uint32_t channels = is_two_channel ? 2 : 1;
  const uint32_t count = 64 * channels;
  auto energy = [&](const uint8_t* bytes) {
    double sum = 0;
    for (uint32_t i = 0; i < count; ++i) {
      uint16_t raw;
      std::memcpy(&raw, bytes + i * kBytesPerSample, 2);
      const double v = static_cast<int16_t>(rex::byte_swap(raw));
      sum += v * v;
    }
    return sum;
  };
  const double pass_end =
      energy(raw_frame_.data() + (kSamplesPerFrame - 64) * channels * kBytesPerSample);
  const double lead_in_end =
      energy(stream_lead_in_.data() + (kStreamLeadInSamples - 64) * channels * kBytesPerSample);
  return 4.0 * pass_end >= lead_in_end;
}

void XmaContext::CrossfadePassEnd(bool is_two_channel) {
  // raw_frame_ (big-endian int16, interleaved) is the pass's last output frame: its last 384
  // samples fade from the pass into the stream's lead-in, sample i of one against sample i of
  // the other, with a raised cosine.
  struct Weights {
    float w[kStreamLeadInSamples];
    Weights() {
      for (uint32_t i = 0; i < kStreamLeadInSamples; ++i) {
        w[i] = static_cast<float>(0.5 - 0.5 * std::cos(3.14159265358979323846 * (i + 0.5) /
                                                        kStreamLeadInSamples));
      }
    }
  };
  static const Weights weights;
  const uint32_t channels = is_two_channel ? 2 : 1;
  const uint32_t first = (kSamplesPerFrame - kStreamLeadInSamples) * channels;
  for (uint32_t i = 0; i < kStreamLeadInSamples; ++i) {
    for (uint32_t c = 0; c < channels; ++c) {
      uint16_t a_raw, b_raw;
      uint8_t* out = raw_frame_.data() + (first + i * channels + c) * kBytesPerSample;
      std::memcpy(&a_raw, out, 2);
      std::memcpy(&b_raw, stream_lead_in_.data() + (i * channels + c) * kBytesPerSample, 2);
      const float a = static_cast<int16_t>(rex::byte_swap(a_raw));
      const float b = static_cast<int16_t>(rex::byte_swap(b_raw));
      const float v = std::clamp(std::nearbyint(a + (b - a) * weights.w[i]), -32768.0f, 32767.0f);
      const uint16_t result = rex::byte_swap(static_cast<uint16_t>(static_cast<int16_t>(v)));
      std::memcpy(out, &result, 2);
    }
  }
}

void XmaContext::ConvertFrame(const uint8_t** samples, bool is_two_channel,
                              uint8_t* output_buffer) {
  // Loop through every sample, convert and drop it into the output array.
  // If more than one channel, we need to interleave the samples from each
  // channel next to each other. Always saturate because FFmpeg output is
  // not limited to [-1, 1] (for example 1.095 as seen in 5454082B).
  constexpr float scale = (1 << 15) - 1;
  auto out = reinterpret_cast<int16_t*>(output_buffer);

  // For testing of vectorized versions, stereo audio is common in 4D5307E6,
  // since the first menu frame; the intro cutscene also has more than 2
  // channels.
#if REX_ARCH_AMD64
  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const float*>(samples[0]);
  const __m128 scale_mm = _mm_set1_ps(scale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const float*>(samples[1]);
    const __m128i shufmask = _mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 4) {
      // Load 8 samples, 4 for each channel.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_1[i]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Interleave channels and byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 4] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i * 2]), out_mm);
    }
  } else {
    const __m128i shufmask = _mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 8) {
      // Load 8 samples, as [in_channel_0 + i * 4] and
      // [in_channel_0 + i * 4 + 16] movups.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_0[i + 4]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 2] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i]), out_mm);
    }
  }
#else
  uint32_t o = 0;
  for (uint32_t i = 0; i < kSamplesPerFrame; i++) {
    for (uint32_t j = 0; j <= uint32_t(is_two_channel); j++) {
      // Select the appropriate array based on the current channel.
      auto in = reinterpret_cast<const float*>(samples[j]);

      // Raw samples sometimes aren't within [-1, 1]
      float scaled_sample = rex::clamp_float(in[i], -1.0f, 1.0f) * scale;

      // Convert the sample and output it in big endian.
      auto sample = static_cast<int16_t>(scaled_sample);
      out[o++] = rex::byte_swap(sample);
    }
  }
#endif
}

}  // namespace rex::audio
