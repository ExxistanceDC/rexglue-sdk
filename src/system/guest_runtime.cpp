/**
 * @file        system/guest_runtime.cpp
 * @brief       The runtime's plain C interface for freestanding generated code
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     rex/ppc/guest_runtime.h. These are what the hosted generated code
 *              (codegen/pch_h.inja without freestanding) does inline with the C++ library
 *              and the SDK headers.
 */

#include <rex/ppc/guest_runtime.h>

#include <array>
#include <atomic>
#include <cmath>
#include <csetjmp>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>

#include <rex/chrono/clock.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ppc/context.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>
#include <rex/system/mmio_handler.h>
#include <rex/thread/mutex.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define REX_GUEST_RUNTIME_CALLER() _ReturnAddress()
#else
#define REX_GUEST_RUNTIME_CALLER() __builtin_return_address(0)
#endif

namespace {

// The hosted code's per-module inline counter, here once for all modules.
std::atomic<int32_t> g_global_lock_count{0};

// A C runtime jmp_buf (256 bytes, 16-aligned on Windows x64; glibc's is smaller).
struct alignas(16) JmpBuffer {
  unsigned char bytes[256];
};
static_assert(sizeof(JmpBuffer) >= sizeof(jmp_buf));
std::unordered_map<uint32_t, JmpBuffer>& JmpBuffers() {
  static thread_local std::unordered_map<uint32_t, JmpBuffer> buffers;  // node-based: addresses stay put
  return buffers;
}

}  // namespace

extern "C" {

void rexrt_mmio_store(uint32_t address, uint32_t value) {
  rex::runtime::MMIOHandler::global_handler()->CheckStore(address, value);
}

uint32_t rexrt_mmio_load(uint32_t address) {
  uint32_t value = 0;
  rex::runtime::MMIOHandler::global_handler()->CheckLoad(address, &value);
  return value;
}

void rexrt_trap(PPCContext* ctx, uint8_t* base, uint16_t trap_type) {
  switch (trap_type) {
    case 20:
    case 26: {
      const uint32_t address = ctx->r3.u32;
#if REX_PLATFORM_WIN32 || (REX_PLATFORM_MAC && REX_ARCH_ARM64)
      const uint32_t host_offset = address >= 0xE0000000u ? 0x1000u : 0u;
#else
      const uint32_t host_offset = 0;
#endif
      std::string_view str(reinterpret_cast<const char*>(base + address + host_offset),
                           ctx->r4.u16);
      REXCPU_DEBUG("(service trap) {}", str);
      break;
    }
    case 0:
    case 22:
      REXCPU_WARN("tw/td trap hit (type {})", trap_type);
      break;
    case 25:
      break;
    default:
      REXCPU_WARN("Unknown trap type {}", trap_type);
      break;
  }
}

void rexrt_unimplemented(uint32_t address, const char* message) {
  REXCPU_ERROR("{} at {:08X}", message, address);
  throw std::runtime_error(message);
}

uint64_t rexrt_query_guest_tick_count() {
  return rex::chrono::Clock::QueryGuestTickCount();
}

// The guest code's sites name themselves and the guest function they were called from, for the
// region's development counters (rex/thread/global_lock_stats.h); off, a plain lock.
void rexrt_global_lock_enter() {
  rex::thread::global_critical_region::mutex().lock(rex::thread::GlobalLockSite::kGuest,
                                                    REX_GUEST_RUNTIME_CALLER());
  g_global_lock_count.fetch_add(1);
}

void rexrt_global_lock_leave() {
  g_global_lock_count.fetch_sub(1);
  rex::thread::global_critical_region::mutex().unlock();
}

uint64_t rexrt_global_lock_check() {
  auto& mutex = rex::thread::global_critical_region::mutex();
  mutex.lock(rex::thread::GlobalLockSite::kGuestCheck, REX_GUEST_RUNTIME_CALLER());
  const uint64_t result = g_global_lock_count.load() ? 0 : 0x8000;
  mutex.unlock();
  return result;
}

void* rexrt_jmpbuf(uint32_t guest_buf_address) {
  return JmpBuffers()[guest_buf_address].bytes;
}

void* rexrt_jmpbuf_find(uint32_t guest_buf_address) {
  auto& buffers = JmpBuffers();
  auto it = buffers.find(guest_buf_address);
  return it == buffers.end() ? nullptr : it->second.bytes;
}

// The C runtime's setjmp itself, reached by a jump: it sees the guest function's return address
// and frame, exactly as when that function calls it directly (what the hosted code does).
// Clang's __builtin_setjmp does not restore a Windows x64 frame correctly.
#if defined(_WIN32)
__attribute__((naked)) int rexrt_setjmp(void*, void*) {
  __asm__ volatile("jmp *__imp___intrinsic_setjmp(%rip)");
}
#else
__attribute__((naked)) int rexrt_setjmp(void*, void*) {
  __asm__ volatile("jmp _setjmp@PLT");
}
#endif

void rexrt_longjmp(void* buf, int value) {
  longjmp(*static_cast<jmp_buf*>(buf), value);
}

void rexrt_abort() {
  std::abort();
}

bool rexrt_registrar_set_function(rex::runtime::IModuleRegistrar* registrar, uint32_t guest_address,
                                  PPCFunc* host) {
  return registrar->SetFunction(guest_address, host);
}

void rexrt_register_recompiled_module(rex::system::KernelState* kernel_state, const char* pe_name,
                                      const char* guest_path, const char* shared_lib_name) {
  kernel_state->RegisterRecompiledModule(pe_name, guest_path, shared_lib_name);
}

void* rexrt_memset(void* dst, int value, size_t size) {
  return std::memset(dst, value, size);
}
void* rexrt_memcpy(void* dst, const void* src, size_t size) {
  return std::memcpy(dst, src, size);
}
void* rexrt_memmove(void* dst, const void* src, size_t size) {
  return std::memmove(dst, src, size);
}
int rexrt_memcmp(const void* a, const void* b, size_t size) {
  return std::memcmp(a, b, size);
}
double rexrt_fma(double a, double b, double c) {
  return std::fma(a, b, c);
}
float rexrt_fmaf(float a, float b, float c) {
  return std::fma(a, b, c);
}
double rexrt_sqrt(double x) {
  return std::sqrt(x);
}
float rexrt_sqrtf(float x) {
  return std::sqrt(x);
}
float rexrt_log2f(float x) {
  return std::log2(x);
}

}  // extern "C"
