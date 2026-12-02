/**
 * @file        ppc/guest_runtime.h
 * @brief       The runtime's plain C interface for freestanding generated code
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     A project whose manifest sets [project] freestanding = true gets generated code
 *              that needs no C or C++ library and no SDK runtime headers: Clang (or GCC) and
 *              its own headers can build it alone, linking only against the runtime. Everything
 *              the generated code needs from the runtime goes through these functions (and
 *              rex::runtime::ResolveIndirectFunction, rex/ppc/func.h). No C++ library here.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

struct PPCContext;
using PPCFunc = void(PPCContext& ctx, uint8_t* base);

namespace rex::runtime {
class IModuleRegistrar;
}
namespace rex::system {
class KernelState;
}

#if defined(__clang__) || defined(__GNUC__)
#define REXRT_RETURNS_TWICE __attribute__((returns_twice))
#else
#define REXRT_RETURNS_TWICE
#endif

extern "C" {

// MMIO (rex::runtime::MMIOHandler::global_handler()->CheckLoad / CheckStore).
void rexrt_mmio_store(uint32_t address, uint32_t value);
uint32_t rexrt_mmio_load(uint32_t address);

// tw / td traps (service traps 20 / 26 log the guest's string).
void rexrt_trap(PPCContext* ctx, uint8_t* base, uint16_t trap_type);

// An instruction the code generator could not translate (throws, as the hosted code did).
[[noreturn]] void rexrt_unimplemented(uint32_t address, const char* message);

// mftb: the guest's 50 MHz time base.
uint64_t rexrt_query_guest_tick_count();

// mtmsrd r13 / mtmsrd rX / mfmsr: the global critical region, with one count for every module.
void rexrt_global_lock_enter();
void rexrt_global_lock_leave();
uint64_t rexrt_global_lock_check();  // 0x8000 when no guest code holds it, else 0

// setjmp / longjmp: this thread's buffer for a guest jmp_buf address (created), or nullptr if
// setjmp never ran for it. rexrt_setjmp is the C runtime's own setjmp (a jump to it, so it saves
// the caller's frame); call it as setjmp(buf) is lowered: rexrt_setjmp(buf, frame address).
// rexrt_longjmp is the C runtime's longjmp (it unwinds the frames it skips).
void* rexrt_jmpbuf(uint32_t guest_buf_address);
void* rexrt_jmpbuf_find(uint32_t guest_buf_address);
REXRT_RETURNS_TWICE int rexrt_setjmp(void* buf, void* frame);
[[noreturn]] void rexrt_longjmp(void* buf, int value);
[[noreturn]] void rexrt_abort();

// Registration of a module's functions (ReXModule_Register) and of the DLL modules
// (RegisterRecompiledModules), without the C++ classes.
bool rexrt_registrar_set_function(rex::runtime::IModuleRegistrar* registrar, uint32_t guest_address,
                                  PPCFunc* host);
void rexrt_register_recompiled_module(rex::system::KernelState* kernel_state, const char* pe_name,
                                      const char* guest_path, const char* shared_lib_name);

// The C library functions the compiler may call by itself (struct copies, dcbz, maths without an
// instruction): the generated code's link maps memset -> rexrt_memset and so on (Windows), so a
// module needs no C runtime of its own.
void* rexrt_memset(void* dst, int value, size_t size);
void* rexrt_memcpy(void* dst, const void* src, size_t size);
void* rexrt_memmove(void* dst, const void* src, size_t size);
int rexrt_memcmp(const void* a, const void* b, size_t size);
double rexrt_fma(double a, double b, double c);
float rexrt_fmaf(float a, float b, float c);
double rexrt_sqrt(double x);
float rexrt_sqrtf(float x);
float rexrt_log2f(float x);

}  // extern "C"
