/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <bit>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/perf/counter.h>
#include <rex/chrono/clock.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/format/ucode.h>
#include <rex/graphics/gpu_writes.h>
#include <rex/graphics/graphics_system.h>
#include <rex/graphics/pipeline/texture/cache.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/sampler_info.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/memory/ring_buffer.h>
#include <rex/stream.h>
#include <rex/system/kernel_state.h>
#include <rex/system/user_module.h>
#include <rex/test_switches.h>

#include <cstdio>

#include "register_line_stats.h"

REXCVAR_DEFINE_BOOL(vsync, true, "GPU", "Enable vertical sync");
REXCVAR_DEFINE_INT32(gpu_wait_reg_mem_poll_us, 250, "GPU",
                     "WAIT_REG_MEM: microseconds between polls of an unmet condition (0 = the "
                     "packet's own interval, a millisecond or more)");
REXCVAR_DEFINE_BOOL(gpu_log_wait_reg_mem, false, "GPU",
                    "Diagnostic: every 5 s, log the WAIT_REG_MEM packets by what they poll - how "
                    "many, how many slept and how long they waited");

REXCVAR_DEFINE_BOOL(clear_memory_page_state, true, "GPU",
                    "Refresh page-valid state from GPU-written memory at frame end. "
                    "Disable for minor CPU overhead reduction, but may break memory coherency.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(occlusion_query_enable, true, "GPU", "Enable host occlusion query handling")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(readback_resolve, "none", "GPU",
                      "Controls CPU readback of render-to-texture resolve results.\n"
                      " none: Disable readback (default)\n"
                      " fast: Read previous frame (delayed, copy every frame)\n"
                      " some: Read previous frame (delayed, copy on cache miss)\n"
                      " full: Immediate sync readback (accurate but stalls)")
    .allowed({"none", "fast", "some", "full"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_resolve_half_pixel_offset, false, "GPU",
                    "When draw resolution scaling is active, sample from the center of each "
                    "scaled block during resolve readback downscale")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_memexport, true, "GPU",
                    "Enable CPU readback of shader memexport writes for guest memory "
                    "coherency (can reduce correctness issues, but may add GPU/CPU sync cost)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(readback_memexport_fast, true, "GPU",
                    "Use fast double-buffered memexport readback when possible, with "
                    "automatic fallback to full synchronous readback")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(query_occlusion_fake_sample_count, 1000, "GPU",
                     "Fake sample count for occlusion queries")
    .range(1, 100000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(gpu_packet_stats, 0, "GPU",
                     "Log PM4 packet counts (draws in the ring and in indirect buffers, packets "
                     "by opcode) every N swaps; 0 = off");
REXCVAR_DEFINE_INT32(gpu_packet_stats_dump_dwords, 0, "GPU",
                     "With gpu_packet_stats: also log the first N dwords of a few nested "
                     "(depth 2+) indirect buffers per report");
REXCVAR_DEFINE_BOOL(async_shader_compilation, true, "GPU",
                    "Compile shaders and create pipelines asynchronously in background "
                    "threads. This reduces stutter but may cause brief visual artifacts while "
                    "pipelines are being prepared.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics {

using namespace rex::graphics::xenos;

namespace {

ReadbackResolveMode ParseReadbackResolveMode(std::string_view value) {
  if (value == "fast") {
    return ReadbackResolveMode::kFast;
  }
  if (value == "some") {
    return ReadbackResolveMode::kSome;
  }
  if (value == "full") {
    return ReadbackResolveMode::kFull;
  }
  return ReadbackResolveMode::kDisabled;
}

}  // namespace

namespace register_line_stats {

std::atomic<bool> g_on{false};
uint64_t g_written[kWords] = {};
std::atomic<uint64_t> g_written_cpu[kWords] = {};

namespace {

std::atomic<bool> g_for_observers{false};

// One record a frame in the file: kMagic, the frame (swaps so far), its draws, the lines found
// changed without a note (the whole-file checks), then per draw: lines written, lines whose values
// changed, of those the ones in the shader-visible window (0x2000-0x4927: context and constants).
constexpr uint32_t kMagic = 0x31534C52;  // 'RLS1'
struct DrawRecord {
  uint16_t written, changed, changed_window;
};
std::FILE* g_file = nullptr;
std::vector<uint32_t> g_shadow;  // the register file as of the last draw
bool g_primed = false;
uint64_t g_draws = 0;
uint64_t g_frames = 0;
uint32_t g_frame_unnoted = 0;
std::vector<DrawRecord> g_frame;
constexpr uint32_t kWindowFirst = 0x2000, kWindowEnd = 0x4928;
// VGT_DRAW_INITIATOR, VGT_DMA_BASE, VGT_DMA_SIZE (and the event initiator and immediate data
// beside them): every draw's own, carried with the draw, so not counted as a change.
constexpr uint32_t kPerDrawFirst = 0x21F9, kPerDrawLast = 0x21FD;

// Whether line `line` differs from the copy (the per-draw registers left out); copies it.
bool CompareLine(const uint32_t* registers, uint32_t line) {
  const uint32_t first = line * kLineDwords;
  const uint32_t end = std::min<uint32_t>(first + kLineDwords, uint32_t(RegisterFile::kRegisterCount));
  bool changed = false;
  for (uint32_t i = first; i < end; ++i) {
    if (registers[i] != g_shadow[i]) {
      if (i < kPerDrawFirst || i > kPerDrawLast) changed = true;
      g_shadow[i] = registers[i];
    }
  }
  return changed;
}

}  // namespace

void Start() {
  const char* value = rex::GetTestSwitch(rex::TestSwitch::kRegisterLines);
  if (!value || !*value) return;
  g_file = std::fopen(value, "wb");
  if (!g_file) {
    REXGPU_WARN("register line statistics: {} could not be opened", value);
    return;
  }
  g_shadow.assign(RegisterFile::kRegisterCount, 0);
  g_on.store(true, std::memory_order_relaxed);
  REXGPU_INFO("register line statistics (test switch): per draw into {}", value);
}

void EnableForObservers() {
  if (g_for_observers.exchange(true)) return;
  g_on.store(true, std::memory_order_relaxed);
  REXGPU_INFO("register lines: the lines written between draws go to the observers");
}

bool ForObservers() { return g_for_observers.load(std::memory_order_relaxed); }

bool TakeWritten(uint64_t written[kWords]) {
  if (!g_on.load(std::memory_order_relaxed)) return false;
  for (uint32_t w = 0; w < kWords; ++w) {
    written[w] = g_written[w] | g_written_cpu[w].exchange(0, std::memory_order_relaxed);
    g_written[w] = 0;
  }
  return true;
}

void OnDraw(const uint32_t* registers, const uint64_t* written) {
  if (!g_file || !written) return;
  if (!g_primed) {
    std::memcpy(g_shadow.data(), registers, RegisterFile::kRegisterCount * sizeof(uint32_t));
    g_primed = true;
    return;
  }
  uint32_t written_lines = 0, changed = 0, changed_window = 0;
  for (uint32_t w = 0; w < kWords; ++w) {
    for (uint64_t bits = written[w]; bits; bits &= bits - 1) {
      const uint32_t line = w * 64 + uint32_t(std::countr_zero(bits));
      ++written_lines;
      if (CompareLine(registers, line)) {
        ++changed;
        const uint32_t first = line * kLineDwords;
        if (first + kLineDwords > kWindowFirst && first < kWindowEnd) ++changed_window;
      }
    }
  }
  // Every 64th draw: the lines not noted, compared too (writes a path did not note).
  if ((++g_draws & 63) == 0) {
    for (uint32_t line = 0; line < kLines; ++line) {
      if (written[line >> 6] & (uint64_t(1) << (line & 63))) continue;
      if (CompareLine(registers, line)) {
        ++g_frame_unnoted;
        static uint32_t logged = 0;
        if (logged++ < 64) {
          REXGPU_INFO("register line statistics: registers {:04X}-{:04X} changed without a note",
                      line * kLineDwords, line * kLineDwords + kLineDwords - 1);
        }
      }
    }
  }
  g_frame.push_back({uint16_t(std::min<uint32_t>(written_lines, 0xFFFF)),
                     uint16_t(std::min<uint32_t>(changed, 0xFFFF)),
                     uint16_t(std::min<uint32_t>(changed_window, 0xFFFF))});
}

void OnSwap() {
  if (!g_file) return;
  ++g_frames;
  const uint32_t header[4] = {kMagic, uint32_t(g_frames), uint32_t(g_frame.size()), g_frame_unnoted};
  std::fwrite(header, sizeof(header), 1, g_file);
  if (!g_frame.empty()) std::fwrite(g_frame.data(), sizeof(DrawRecord), g_frame.size(), g_file);
  if ((g_frames & 255) == 0) std::fflush(g_file);
  g_frame.clear();
  g_frame_unnoted = 0;
}

}  // namespace register_line_stats

CommandProcessor::CommandProcessor(GraphicsSystem* graphics_system,
                                   system::KernelState* kernel_state)
    : memory_(graphics_system->memory()),
      kernel_state_(kernel_state),
      graphics_system_(graphics_system),
      register_file_(graphics_system_->register_file()),
      worker_running_(true),
      write_ptr_index_event_(rex::thread::Event::CreateAutoResetEvent(false)),
      write_ptr_index_(0) {
  assert_not_null(write_ptr_index_event_);
}

CommandProcessor::~CommandProcessor() = default;

bool CommandProcessor::Initialize() {
  // Initialize the gamma ramps to their default (linear) values - taken from
  // what games set when starting with the sRGB (return value 1)
  // VdGetCurrentDisplayGamma.
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t value = i * 0x3FF / 0xFF;
    reg::DC_LUT_30_COLOR& gamma_ramp_entry = gamma_ramp_256_entry_table_[i];
    gamma_ramp_entry.color_10_blue = value;
    gamma_ramp_entry.color_10_green = value;
    gamma_ramp_entry.color_10_red = value;
  }
  for (uint32_t i = 0; i < 128; ++i) {
    reg::DC_LUT_PWL_DATA gamma_ramp_entry = {};
    gamma_ramp_entry.base = (i * 0xFFFF / 0x7F) & ~UINT32_C(0x3F);
    gamma_ramp_entry.delta = i < 0x7F ? 0x200 : 0;
    for (uint32_t j = 0; j < 3; ++j) {
      gamma_ramp_pwl_rgb_[i][j] = gamma_ramp_entry;
    }
  }

  register_line_stats::Start();

  worker_running_ = true;
  worker_thread_ = system::object_ref<system::XHostThread>(
      new system::XHostThread(kernel_state_, 128 * 1024, 0, [this]() {
        WorkerThreadMain();
        return 0;
      }));
  worker_thread_->set_name("GPU Commands");
  worker_thread_->Create();

  return true;
}

void CommandProcessor::Shutdown() {
  worker_running_ = false;
  write_ptr_index_event_->Set();
  worker_thread_->Wait(0, 0, 0, nullptr);
  worker_thread_.reset();
}

void CommandProcessor::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                               uint32_t title_id, bool blocking) {}

void CommandProcessor::CallInThread(std::function<void()> fn) {
  if (pending_fns_.empty() && system::XThread::IsInThread(worker_thread_.get())) {
    fn();
  } else {
    pending_fns_.push(std::move(fn));
  }
}

void CommandProcessor::ClearCaches() {}

void CommandProcessor::InvalidateGpuMemory() {}

ReadbackResolveMode CommandProcessor::GetReadbackResolveMode(
    bool legacy_readback_resolve_enabled) const {
  ReadbackResolveMode shared_mode = ParseReadbackResolveMode(REXCVAR_GET(readback_resolve));
  bool shared_mode_overrides_legacy = shared_mode != ReadbackResolveMode::kDisabled ||
                                      rex::cvar::HasNonDefaultValue("readback_resolve");
  if (shared_mode_overrides_legacy) {
    return shared_mode;
  }
  return legacy_readback_resolve_enabled ? ReadbackResolveMode::kFast
                                         : ReadbackResolveMode::kDisabled;
}

bool CommandProcessor::IsReadbackMemexportEnabled(bool legacy_backend_flag) const {
  if (legacy_readback_memexport_cvar_name_ &&
      rex::cvar::HasNonDefaultValue(legacy_readback_memexport_cvar_name_)) {
    return legacy_backend_flag;
  }
  return REXCVAR_GET(readback_memexport);
}

void CommandProcessor::SetDesiredSwapPostEffect(SwapPostEffect swap_post_effect) {
  if (swap_post_effect_desired_ == swap_post_effect) {
    return;
  }
  swap_post_effect_desired_ = swap_post_effect;
  CallInThread([this, swap_post_effect]() { swap_post_effect_actual_ = swap_post_effect; });
}

void CommandProcessor::WorkerThreadMain() {
  if (!SetupContext()) {
    rex::FatalError("Unable to setup command processor internal state");
    return;
  }

  while (worker_running_) {
    while (!pending_fns_.empty()) {
      auto fn = std::move(pending_fns_.front());
      pending_fns_.pop();
      fn();
    }

    uint32_t write_ptr_index = write_ptr_index_.load();
    if (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index) {
      SCOPE_profile_cpu_i("gpu", "rex::graphics::CommandProcessor::Stall");
      // We've run out of commands to execute.
      // We spin here waiting for new ones, as the overhead of waiting on our
      // event is too high.
      NotifyObservers([](system::IGpuObserver& o) {
        o.OnCommandProcessorWait(system::IGpuObserver::WaitReason::kRingEmpty);
      });
      PrepareForWait();
      uint32_t loop_count = 0;
      do {
        // If we spin around too much, revert to a "low-power" state.
        if (loop_count > 500) {
          const int wait_time_ms = 5;
          rex::thread::Wait(write_ptr_index_event_.get(), true,
                            std::chrono::milliseconds(wait_time_ms));
        }

        rex::thread::MaybeYield();
        loop_count++;
        write_ptr_index = write_ptr_index_.load();
      } while (worker_running_ && pending_fns_.empty() &&
               (write_ptr_index == 0xBAADF00D || read_ptr_index_ == write_ptr_index));
      ReturnFromWait();
      if (!worker_running_ || !pending_fns_.empty()) {
        continue;
      }
    }
    assert_true(read_ptr_index_ != write_ptr_index);

    // Execute. Note that we handle wraparound transparently.
    read_ptr_index_ = ExecutePrimaryBuffer(read_ptr_index_, write_ptr_index);

    // TODO(benvanik): use reader->Read_update_freq_ and only issue after moving
    //     that many indices.
    if (read_ptr_writeback_ptr_) {
      memory_->ProvidePhysicalMemory(read_ptr_writeback_ptr_, 4);
      memory::store_and_swap<uint32_t>(memory_->TranslatePhysical(read_ptr_writeback_ptr_),
                                       read_ptr_index_);
      GpuWrites().Notify();
    }

    // FIXME: We're supposed to process the WAIT_UNTIL register at this point,
    // but no games seem to actually use it.
  }

  ShutdownContext();
}

void CommandProcessor::Pause() {
  if (paused_) {
    return;
  }
  paused_ = true;

  thread::Fence fence;
  CallInThread([&fence]() {
    fence.Signal();
    thread::Thread::GetCurrentThread()->Suspend();
  });

  fence.Wait();
}

void CommandProcessor::Resume() {
  if (!paused_) {
    return;
  }
  paused_ = false;

  worker_thread_->thread()->Resume();
}

bool CommandProcessor::Save(::rex::stream::ByteStream* stream) {
  assert_true(paused_);

  stream->Write<uint32_t>(primary_buffer_ptr_);
  stream->Write<uint32_t>(primary_buffer_size_);
  stream->Write<uint32_t>(read_ptr_index_);
  stream->Write<uint32_t>(read_ptr_update_freq_);
  stream->Write<uint32_t>(read_ptr_writeback_ptr_);
  stream->Write<uint32_t>(write_ptr_index_.load());

  return true;
}

bool CommandProcessor::Restore(::rex::stream::ByteStream* stream) {
  assert_true(paused_);

  primary_buffer_ptr_ = stream->Read<uint32_t>();
  primary_buffer_size_ = stream->Read<uint32_t>();
  read_ptr_index_ = stream->Read<uint32_t>();
  read_ptr_update_freq_ = stream->Read<uint32_t>();
  read_ptr_writeback_ptr_ = stream->Read<uint32_t>();
  write_ptr_index_.store(stream->Read<uint32_t>());

  return true;
}

bool CommandProcessor::SetupContext() {
  return true;
}

void CommandProcessor::ShutdownContext() {}

void CommandProcessor::InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
  read_ptr_index_ = 0;
  primary_buffer_ptr_ = ptr;
  primary_buffer_size_ = uint32_t(1) << (size_log2 + 3);
}

void CommandProcessor::EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) {
  // CP_RB_RPTR_ADDR Ring Buffer Read Pointer Address 0x70C
  // ptr = RB_RPTR_ADDR, pointer to write back the address to.
  read_ptr_writeback_ptr_ = ptr;
  // CP_RB_CNTL Ring Buffer Control 0x704
  // block_size = RB_BLKSZ, log2 of number of quadwords read between updates of
  //              the read pointer.
  read_ptr_update_freq_ = uint32_t(1) << block_size_log2 >> 2;
}

void CommandProcessor::UpdateWritePointer(uint32_t value) {
  write_ptr_index_ = value;
  write_ptr_index_event_->Set();
}

uint32_t CommandProcessor::ReadRegisterValue(uint32_t index) const {
  if (index < RegisterFile::kRegisterCount) {
    return register_file_->values[index];
  }
  auto it = extended_register_values_.find(index);
  return it != extended_register_values_.end() ? it->second : 0;
}

void CommandProcessor::WriteRegister(uint32_t index, uint32_t value) {
  ++register_writes_;
  RegisterFile& regs = *register_file_;
  if (index >= RegisterFile::kRegisterCount) {
    auto [it, inserted] = extended_register_values_.insert_or_assign(index, value);
    (void)it;
    if (inserted) {
      REXGPU_WARN(
          "CommandProcessor::WriteRegister index out of bounds: {} (stored as extended register)",
          index);
    }
    return;
  }

  // Volatile for the WAIT_REG_MEM loop.
  const_cast<volatile uint32_t&>(regs.values[index]) = value;
  register_line_stats::Note(index, 1);
  // Which registers the register table knows, gathered once: GetRegisterInfo is a switch over the
  // whole table with a guarded static per case, far too slow for every register write.
  static const std::vector<bool> known_registers = [] {
    std::vector<bool> known(RegisterFile::kRegisterCount);
    for (uint32_t i = 0; i < RegisterFile::kRegisterCount; ++i) {
      known[i] = RegisterFile::GetRegisterInfo(i) != nullptr;
    }
    return known;
  }();
  if (!known_registers[index]) {
    REXGPU_DEBUG("GPU: Write to unknown register ({:04X} = {:08X})", index, value);
  }

  // Scratch register writeback.
  if (index >= XE_GPU_REG_SCRATCH_REG0 && index <= XE_GPU_REG_SCRATCH_REG7) {
    uint32_t scratch_reg = index - XE_GPU_REG_SCRATCH_REG0;
    if ((1 << scratch_reg) & regs.values[XE_GPU_REG_SCRATCH_UMSK]) {
      // Enabled - write to address.
      uint32_t scratch_addr = regs.values[XE_GPU_REG_SCRATCH_ADDR];
      uint32_t mem_addr = scratch_addr + (scratch_reg * 4);
      memory_->ProvidePhysicalMemory(mem_addr, 4);
      memory::store_and_swap<uint32_t>(memory_->TranslatePhysical(mem_addr), value);
      GpuWrites().Notify();
    }
  } else {
    switch (index) {
      // If this is a COHER register, set the dirty flag.
      // This will block the command processor the next time it WAIT_REG_MEMs
      // and allow us to synchronize the memory.
      case XE_GPU_REG_COHER_STATUS_HOST: {
        const_cast<volatile uint32_t&>(regs.values[index]) |= UINT32_C(0x80000000);
      } break;

      case XE_GPU_REG_DC_LUT_RW_INDEX: {
        // Reset the sequential read / write component index (see the M56
        // DC_LUT_SEQ_COLOR documentation).
        gamma_ramp_rw_component_ = 0;
      } break;

      case XE_GPU_REG_DC_LUT_SEQ_COLOR: {
        // Should be in the 256-entry table writing mode.
        assert_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        // DC_LUT_SEQ_COLOR is in the red, green, blue order, but the write
        // enable mask is blue, green, red.
        bool write_gamma_ramp_component = (regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] &
                                           (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          // Bits 0:5 are hardwired to zero.
          uint32_t gamma_ramp_seq_color = regs.Get<reg::DC_LUT_SEQ_COLOR>().seq_color >> 6;
          switch (gamma_ramp_rw_component_) {
            case 0:
              gamma_ramp_entry.color_10_red = gamma_ramp_seq_color;
              break;
            case 1:
              gamma_ramp_entry.color_10_green = gamma_ramp_seq_color;
              break;
            case 2:
              gamma_ramp_entry.color_10_blue = gamma_ramp_seq_color;
              break;
          }
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          ++new_gamma_ramp_rw_index.rw_index;
          WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                        rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          OnGammaRamp256EntryTableValueWritten();
        }
      } break;

      case XE_GPU_REG_DC_LUT_PWL_DATA: {
        // Should be in the PWL writing mode.
        assert_not_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        // Bit 7 of the index is ignored for PWL.
        uint32_t gamma_ramp_rw_index_pwl = gamma_ramp_rw_index.rw_index & 0x7F;
        // DC_LUT_PWL_DATA is likely in the red, green, blue order because
        // DC_LUT_SEQ_COLOR is, but the write enable mask is blue, green, red.
        bool write_gamma_ramp_component = (regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] &
                                           (UINT32_C(1) << (2 - gamma_ramp_rw_component_))) != 0;
        if (write_gamma_ramp_component) {
          reg::DC_LUT_PWL_DATA& gamma_ramp_entry =
              gamma_ramp_pwl_rgb_[gamma_ramp_rw_index_pwl][gamma_ramp_rw_component_];
          auto gamma_ramp_value = regs.Get<reg::DC_LUT_PWL_DATA>();
          // Bits 0:5 are hardwired to zero.
          gamma_ramp_entry.base = gamma_ramp_value.base & ~UINT32_C(0x3F);
          gamma_ramp_entry.delta = gamma_ramp_value.delta & ~UINT32_C(0x3F);
        }
        if (++gamma_ramp_rw_component_ >= 3) {
          gamma_ramp_rw_component_ = 0;
          reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
          // TODO(Triang3l): Should this increase beyond 7 bits for PWL?
          // Direct3D 9 explicitly sets rw_index to 0x80 after writing the last
          // PWL entry. However, the DC_LUT_RW_INDEX documentation says that for
          // PWL, the bit 7 is ignored.
          new_gamma_ramp_rw_index.rw_index = (gamma_ramp_rw_index.rw_index & ~UINT32_C(0x7F)) |
                                             ((gamma_ramp_rw_index_pwl + 1) & 0x7F);
          WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                        rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        }
        if (write_gamma_ramp_component) {
          OnGammaRampPWLValueWritten();
        }
      } break;

      case XE_GPU_REG_DC_LUT_30_COLOR: {
        // Should be in the 256-entry table writing mode.
        assert_zero(regs[XE_GPU_REG_DC_LUT_RW_MODE] & 0b1);
        auto gamma_ramp_rw_index = regs.Get<reg::DC_LUT_RW_INDEX>();
        uint32_t gamma_ramp_write_enable_mask = regs[XE_GPU_REG_DC_LUT_WRITE_EN_MASK] & 0b111;
        if (gamma_ramp_write_enable_mask) {
          reg::DC_LUT_30_COLOR& gamma_ramp_entry =
              gamma_ramp_256_entry_table_[gamma_ramp_rw_index.rw_index];
          auto gamma_ramp_value = regs.Get<reg::DC_LUT_30_COLOR>();
          if (gamma_ramp_write_enable_mask & 0b001) {
            gamma_ramp_entry.color_10_blue = gamma_ramp_value.color_10_blue;
          }
          if (gamma_ramp_write_enable_mask & 0b010) {
            gamma_ramp_entry.color_10_green = gamma_ramp_value.color_10_green;
          }
          if (gamma_ramp_write_enable_mask & 0b100) {
            gamma_ramp_entry.color_10_red = gamma_ramp_value.color_10_red;
          }
        }
        // TODO(Triang3l): Should this reset the component write index? If this
        // increase is assumed to behave like a full DC_LUT_RW_INDEX write, it
        // probably should. Currently this also calls WriteRegister for
        // DC_LUT_RW_INDEX, which resets gamma_ramp_rw_component_ as well.
        gamma_ramp_rw_component_ = 0;
        reg::DC_LUT_RW_INDEX new_gamma_ramp_rw_index = gamma_ramp_rw_index;
        ++new_gamma_ramp_rw_index.rw_index;
        WriteRegister(XE_GPU_REG_DC_LUT_RW_INDEX,
                      rex::memory::Reinterpret<uint32_t>(new_gamma_ramp_rw_index));
        if (gamma_ramp_write_enable_mask) {
          OnGammaRamp256EntryTableValueWritten();
        }
      } break;
    }
  }
}

void CommandProcessor::WriteRegistersFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  ++register_writes_;
  // Context registers (0x2000 up to the shader constants) have no side effects in WriteRegister
  // (only the scratch, coherency and gamma ramp registers below do, and the backends' constant
  // ranges above): stored in bulk.
  if (num_registers && start_index >= 0x2000 &&
      start_index + num_registers <= XE_GPU_REG_SHADER_CONSTANT_000_X) {
    memory::copy_and_swap(register_file_->values + start_index, base, num_registers);
    register_line_stats::Note(start_index, num_registers);
    return;
  }
  for (uint32_t i = 0; i < num_registers; ++i) {
    uint32_t data = memory::load_and_swap<uint32_t>(base + i);
    WriteRegister(start_index + i, data);
  }
}

void CommandProcessor::WriteRegisterRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                                  uint32_t num_registers) {
  if (!num_registers) {
    return;
  }
  memory::RingBuffer::ReadRange range = ring->BeginRead(size_t(num_registers) * sizeof(uint32_t));
  // Context registers (0x2000 up to the shader constants) are stored in bulk by
  // WriteRegistersFromMem in every backend (the backends' overrides only act on the constant ranges
  // and pass the rest on unchanged): the same copy without the virtual calls - most type-0 packets
  // and SET_CONSTANT register writes are such ranges.
  if (base >= 0x2000 && base + num_registers <= XE_GPU_REG_SHADER_CONSTANT_000_X) {
    ++register_writes_;
    register_line_stats::Note(base, num_registers);
    if (range.first_length != 0) {
      memory::copy_and_swap(register_file_->values + base, reinterpret_cast<const uint32_t*>(range.first),
                            range.first_length / sizeof(uint32_t));
    }
    if (range.second_length != 0) {
      memory::copy_and_swap(register_file_->values + base + range.first_length / sizeof(uint32_t),
                            reinterpret_cast<const uint32_t*>(range.second),
                            range.second_length / sizeof(uint32_t));
    }
    ring->EndRead(range);
    return;
  }
  if (range.first_length != 0) {
    uint32_t first_count = uint32_t(range.first_length / sizeof(uint32_t));
    WriteRegistersFromMem(base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.first)),
                          first_count);
    base += first_count;
  }
  if (range.second_length != 0) {
    WriteRegistersFromMem(base, reinterpret_cast<uint32_t*>(const_cast<uint8_t*>(range.second)),
                          uint32_t(range.second_length / sizeof(uint32_t)));
  }
  ring->EndRead(range);
}

void CommandProcessor::WriteALURangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                             uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4000, num_registers);
}

void CommandProcessor::WriteFetchRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                               uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4800, num_registers);
}

void CommandProcessor::WriteBoolRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                              uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4900, num_registers);
}

void CommandProcessor::WriteLoopRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                              uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x4908, num_registers);
}

void CommandProcessor::WriteREGISTERSRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                                   uint32_t num_registers) {
  WriteRegisterRangeFromRing(ring, base + 0x2000, num_registers);
}

void CommandProcessor::WriteALURangeFromMem(uint32_t start_index, uint32_t* base,
                                            uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4000, base, num_registers);
}

void CommandProcessor::WriteFetchRangeFromMem(uint32_t start_index, uint32_t* base,
                                              uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4800, base, num_registers);
}

void CommandProcessor::WriteBoolRangeFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4900, base, num_registers);
}

void CommandProcessor::WriteLoopRangeFromMem(uint32_t start_index, uint32_t* base,
                                             uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x4908, base, num_registers);
}

void CommandProcessor::WriteREGISTERSRangeFromMem(uint32_t start_index, uint32_t* base,
                                                  uint32_t num_registers) {
  WriteRegistersFromMem(start_index + 0x2000, base, num_registers);
}

void CommandProcessor::MakeCoherent() {
  SCOPE_profile_cpu_f("gpu");

  // Status host often has 0x01000000 or 0x03000000.
  // This is likely toggling VC (vertex cache) or TC (texture cache).
  // Or, it also has a direction in here maybe - there is probably
  // some way to check for dest coherency (what all the COHER_DEST_BASE_*
  // registers are for).
  // Best docs I've found on this are here:
  // https://web.archive.org/web/20160711162346/https://amd-dev.wpengine.netdna-cdn.com/wordpress/media/2013/10/R6xx_R7xx_3D.pdf
  // https://cgit.freedesktop.org/xorg/driver/xf86-video-radeonhd/tree/src/r6xx_accel.c?id=3f8b6eccd9dba116cc4801e7f80ce21a879c67d2#n454

  // Volatile because this may be called from the WAIT_REG_MEM loop.
  volatile uint32_t* regs_volatile = register_file_->values;
  auto status_host = rex::memory::Reinterpret<reg::COHER_STATUS_HOST>(
      uint32_t(regs_volatile[XE_GPU_REG_COHER_STATUS_HOST]));
  uint32_t base_host = regs_volatile[XE_GPU_REG_COHER_BASE_HOST];
  uint32_t size_host = regs_volatile[XE_GPU_REG_COHER_SIZE_HOST];

  if (!status_host.status) {
    return;
  }

  const char* action = "N/A";
  if (status_host.vc_action_ena && status_host.tc_action_ena) {
    action = "VC | TC";
  } else if (status_host.tc_action_ena) {
    action = "TC";
  } else if (status_host.vc_action_ena) {
    action = "VC";
  }

  // TODO(benvanik): notify resource cache of base->size and type.
  REXGPU_TRACE("Make {:08X} -> {:08X} ({}b) coherent, action = {}", base_host,
               base_host + size_host, size_host, action);

  // Mark coherent.
  ++register_writes_;
  regs_volatile[XE_GPU_REG_COHER_STATUS_HOST] = 0;
  register_line_stats::Note(XE_GPU_REG_COHER_STATUS_HOST, 1);
}

void CommandProcessor::PrepareForWait() {}

void CommandProcessor::ReturnFromWait() {}

uint32_t CommandProcessor::ExecutePrimaryBuffer(uint32_t read_index, uint32_t write_index) {
  SCOPE_profile_cpu_f("gpu");

  // Execute commands!
  memory::RingBuffer reader(memory_->TranslatePhysical(primary_buffer_ptr_), primary_buffer_size_);
  reader.set_read_offset(read_index * sizeof(uint32_t));
  reader.set_write_offset(write_index * sizeof(uint32_t));
  do {
    if (!ExecutePacket(&reader)) {
      // This probably should be fatal - but we're going to continue anyways.
      REXGPU_ERROR("**** PRIMARY RINGBUFFER: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());

  OnPrimaryBufferEnd();

  return write_index;
}

template <typename Fn>
void CommandProcessor::NotifyObservers(Fn&& fn) {
  const uint32_t count = graphics_system_->observer_count();
  for (uint32_t i = 0; i < count; ++i) {
    if (system::IGpuObserver* observer = graphics_system_->observer(i)) {
      fn(*observer);
    }
  }
}

bool CommandProcessor::ObserverClaimsOcclusionQuery() {
  if (!graphics_system_ || !graphics_system_->observer_count()) return false;
  // Set by D3D as BE but struct ABI is LE.
  const uint32_t kQueryFinished = rex::byte_swap(0xFFFFFEED);
  const uint32_t address = register_file_->values[XE_GPU_REG_RB_SAMPLE_COUNT_ADDR];
  memory_->ProvidePhysicalMemory(address, sizeof(xenos::xe_gpu_depth_sample_counts));
  auto* counts = memory_->TranslatePhysical<xenos::xe_gpu_depth_sample_counts*>(address);
  if (!counts) return false;
  const bool end = counts->ZPass_A == kQueryFinished || counts->ZPass_B == kQueryFinished ||
                   counts->ZFail_A == kQueryFinished || counts->ZFail_B == kQueryFinished;
  bool claimed = false;
  NotifyObservers([&](system::IGpuObserver& o) {
    if (o.OnOcclusionQuery(address, end)) claimed = true;
  });
  return claimed;
}

bool CommandProcessor::ObserverRendersDraws() {
  bool renders = false;
  NotifyObservers([&](system::IGpuObserver& o) {
    if (o.RendersDraws()) renders = true;
  });
  return renders;
}

bool CommandProcessor::GetObserverSwapSource(system::GpuSwapSource& source) {
  if (!graphics_system_) return false;
  const uint32_t count = graphics_system_->observer_count();
  for (uint32_t i = 0; i < count; ++i) {
    system::IGpuObserver* observer = graphics_system_->observer(i);
    source = {};
    if (observer && observer->GetSwapSource(source) && source.resource && source.width &&
        source.height) {
      return true;
    }
  }
  return false;
}

void CommandProcessor::GetShaderUsage(Shader& shader, system::GpuShaderUsage* usage) {
  // Backends analyze a shader when they first draw with it, on this thread; doing it a moment
  // earlier changes nothing for them (AnalyzeUcode runs once).
  if (!shader.is_ucode_analyzed()) {
    shader.AnalyzeUcode(observer_ucode_disasm_buffer_);
  }
  const Shader::ConstantRegisterMap& map = shader.constant_register_map();
  std::memcpy(usage->float_constants, map.float_bitmap, sizeof(usage->float_constants));
  usage->float_dynamic_addressing = map.float_dynamic_addressing;
  std::memcpy(usage->bool_constants, map.bool_bitmap, sizeof(usage->bool_constants));
  usage->loop_constants = map.loop_bitmap;
  std::memcpy(usage->vertex_fetch, map.vertex_fetch_bitmap, sizeof(usage->vertex_fetch));
  usage->texture_fetch = 0;
  for (const Shader::TextureBinding& binding : shader.texture_bindings()) {
    usage->texture_fetch |= uint32_t(1) << (binding.fetch_constant & 31);
  }
}

void CommandProcessor::CollectObserverMemoryRanges(system::GpuDrawInfo& info) {
  using Kind = system::GpuMemoryRange::Kind;
  std::vector<system::GpuMemoryRange>& ranges = observer_memory_ranges_;
  ranges.clear();
  auto add = [&ranges](Kind kind, uint32_t slot, uint32_t address, uint32_t length) {
    if (length) {
      ranges.push_back({kind, uint8_t(slot), address & 0x1FFFFFFF, length});
    }
  };
  const RegisterFile& regs = *register_file_;

  if (info.source_select == uint32_t(xenos::SourceSelect::kDMA)) {
    add(Kind::kIndexBuffer, 0, info.index_base, info.index_length_bytes);
  }
  // Vertex buffers the vertex shader fetches from.
  // (Set bits only, in ascending order: the same ranges in the same order as testing every index.)
  const system::GpuShaderUsage& vs = info.vertex_shader_usage;
  for (uint32_t word = 0; word < 3; ++word) {
    for (uint32_t bits = vs.vertex_fetch[word]; bits; bits &= bits - 1) {
      const uint32_t i = word * 32 + uint32_t(std::countr_zero(bits));
      const xenos::xe_gpu_vertex_fetch_t fetch = regs.GetVertexFetch(i);
      add(Kind::kVertexBuffer, i, fetch.address << 2, fetch.size << 2);
    }
  }
  // Textures either shader samples, as the texture cache would load them. The ranges depend on
  // the fetch constant alone (and on whether invalid ones are allowed): remembered by its dwords.
  const uint32_t textures = vs.texture_fetch | info.pixel_shader_usage.texture_fetch;
  const bool allow_invalid = REXCVAR_GET(gpu_allow_invalid_fetch_constants);
  for (uint32_t texture_bits = textures; texture_bits; texture_bits &= texture_bits - 1) {
    const uint32_t i = uint32_t(std::countr_zero(texture_bits));
    {
      const uint32_t* fetch = &regs.values[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + i * 6];
      uint64_t hash = 0;
      for (uint32_t d = 0; d < 6; ++d) {
        hash = (hash ^ fetch[d]) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 29;
      }
      ObserverTextureRanges& entry =
          observer_texture_ranges_[size_t(hash) & (observer_texture_ranges_.size() - 1)];
      if (!entry.valid || entry.allow_invalid != allow_invalid ||
          std::memcmp(entry.fetch, fetch, sizeof(entry.fetch)) != 0) {
        TextureCache::GetGuestMemoryRanges(regs.GetTextureFetch(i), &entry.base_address,
                                           &entry.base_length, &entry.mips_address,
                                           &entry.mips_length);
        std::memcpy(entry.fetch, fetch, sizeof(entry.fetch));
        entry.allow_invalid = allow_invalid;
        entry.valid = true;
      }
      add(Kind::kTextureBase, i, entry.base_address, entry.base_length);
      add(Kind::kTextureMips, i, entry.mips_address, entry.mips_length);
    }
  }
  // Where a resolve writes (at guest resolution; host scaling does not change guest memory).
  info.is_resolve = regs.Get<reg::RB_MODECONTROL>().edram_mode == xenos::EdramMode::kCopy;
  if (info.is_resolve) {
    // The resolve rectangle's vertices (vertex fetch 0, written by the CPU), read by
    // GetResolveInfo - an observer needs them to replay the resolve.
    const xenos::xe_gpu_vertex_fetch_t rectangle = regs.GetVertexFetch(0);
    if (rectangle.type == xenos::FetchConstantType::kVertex) {
      add(Kind::kVertexBuffer, 0, rectangle.address << 2, rectangle.size << 2);
    }
    draw_util::ResolveInfo resolve;
    if (draw_util::GetResolveInfo(regs, *memory_, 1, 1, false, false, resolve)) {
      add(Kind::kResolveDestination, 0, resolve.copy_dest_extent_start,
          resolve.copy_dest_extent_length);
    }
  }
  info.memory_ranges = ranges.data();
  info.memory_range_count = uint32_t(ranges.size());
}

void CommandProcessor::ExecuteIndirectBuffer(uint32_t ptr, uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // Execute commands!
  memory_->ProvidePhysicalMemory(ptr, count * sizeof(uint32_t));
  memory::RingBuffer reader(memory_->TranslatePhysical(ptr), count * sizeof(uint32_t));
  reader.set_write_offset(count * sizeof(uint32_t));
  const uint32_t depth = ++indirect_depth_;
  NotifyObservers([&](system::IGpuObserver& o) { o.OnIndirectBufferBegin(ptr, count, depth); });
  do {
    if (!ExecutePacket(&reader)) {
      // Return up a level if we encounter a bad packet.
      REXGPU_ERROR("**** INDIRECT RINGBUFFER: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());
  NotifyObservers([&](system::IGpuObserver& o) { o.OnIndirectBufferEnd(depth); });
  --indirect_depth_;
}

void CommandProcessor::ReportPacketStats() {
  const PacketStats& s = packet_stats_;
  const double frames = double(s.frames ? s.frames : 1);
  std::string opcodes;
  for (uint32_t op = 0; op < 128; ++op) {
    if (s.type3[op]) opcodes += fmt::format(" {:02X}:{:.1f}", op, double(s.type3[op]) / frames);
  }
  std::string depths;
  for (uint32_t d = 0; d < PacketStats::kDepths; ++d) {
    depths += fmt::format(" [{}{}] draws {:.1f} buffers {:.1f} ({:.0f} dwords)", d,
                          d + 1 == PacketStats::kDepths ? "+" : "", double(s.draws[d]) / frames,
                          double(s.indirect_buffers[d]) / frames,
                          double(s.indirect_dwords[d]) / frames);
  }
  size_t reused = 0, same_size = 0;
  for (const auto& [address, dwords] : s.nested_targets) {
    auto previous = previous_nested_targets_.find(address);
    if (previous == previous_nested_targets_.end()) continue;
    ++reused;
    if (previous->second == dwords) ++same_size;
  }
  std::string samples;
  size_t n = 0;
  for (const auto& [address, dwords] : s.nested_targets) {
    if (n++ == 6) break;
    samples += fmt::format(" {:08X}+{}", address, dwords);
  }
  std::vector<std::pair<uint32_t, uint32_t>> changed(s.nested_changed.begin(),
                                                     s.nested_changed.end());
  std::sort(changed.begin(), changed.end(), [](auto& a, auto& b) { return a.second > b.second; });
  std::string changed_samples;
  for (size_t i = 0; i < changed.size() && i < 6; ++i) {
    changed_samples += fmt::format(" {:08X}x{}", changed[i].first, changed[i].second);
  }
  REXGPU_INFO(
      "PM4 per frame over {} frames: predicated-out draws {:.1f}; type0 {:.1f} packets {:.1f} "
      "registers; by depth:{}; distinct depth-2+ buffers {} ({} also in the last report, {} with "
      "the same size; e.g.{}); their runs: {} same content as the previous run, {} changed ({} "
      "buffers, most:{}); type3 by opcode:{}",
      s.frames, double(s.draws_predicated_out) / frames, double(s.type0_packets) / frames,
      double(s.type0_registers) / frames, depths, s.nested_targets.size(), reused, same_size,
      samples, s.nested_runs_same, s.nested_runs_changed, changed.size(), changed_samples,
      opcodes);
  if (const int32_t dump = REXCVAR_GET(gpu_packet_stats_dump_dwords); dump > 0) {
    n = 0;
    for (const auto& [address, dwords] : s.nested_targets) {
      if (n++ == 4) break;
      const auto* words = memory_->TranslatePhysical<const uint32_t*>(address);
      std::string text;
      for (uint32_t i = 0; i < std::min<uint32_t>(uint32_t(dump), dwords); ++i) {
        text += fmt::format(" {:08X}", rex::byte_swap(words[i]));
      }
      REXGPU_INFO("PM4 buffer {:08X}+{}:{}", address, dwords, text);
    }
  }
  previous_nested_targets_ = std::move(packet_stats_.nested_targets);
  packet_stats_ = {};
}

void CommandProcessor::ExecutePacket(uint32_t ptr, uint32_t count) {
  // Execute commands!
  memory_->ProvidePhysicalMemory(ptr, count * sizeof(uint32_t));
  memory::RingBuffer reader(memory_->TranslatePhysical(ptr), count * sizeof(uint32_t));
  reader.set_write_offset(count * sizeof(uint32_t));
  do {
    if (!ExecutePacket(&reader)) {
      REXGPU_ERROR("**** ExecutePacket: Failed to execute packet.");
      assert_always();
      break;
    }
  } while (reader.read_count());
}

bool CommandProcessor::ExecutePacket(memory::RingBuffer* reader) {
  const uint32_t packet = reader->ReadAndSwap<uint32_t>();
  const uint32_t packet_type = packet >> 30;
  if (packet == 0) {
    return true;
  }

  if (packet == 0xCDCDCDCD) {
    REXGPU_WARN("GPU packet is CDCDCDCD - probably read uninitialized memory!");
  }

  switch (packet_type) {
    case 0x00:
      return ExecutePacketType0(reader, packet);
    case 0x01:
      return ExecutePacketType1(reader, packet);
    case 0x02:
      return ExecutePacketType2(reader, packet);
    case 0x03:
      return ExecutePacketType3(reader, packet);
    default:
      assert_unhandled_case(packet_type);
      return false;
  }
}

bool CommandProcessor::ExecutePacketType0(memory::RingBuffer* reader, uint32_t packet) {
  // Type-0 packet.
  // Write count registers in sequence to the registers starting at
  // (base_index << 2).

  uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
  if (reader->read_count() < count * sizeof(uint32_t)) {
    REXGPU_ERROR("ExecutePacketType0 overflow (read count {:08X}, packet count {:08X})",
                 reader->read_count(), count * sizeof(uint32_t));
    return false;
  }

  if (REXCVAR_GET(gpu_packet_stats) > 0) {
    ++packet_stats_.type0_packets;
    packet_stats_.type0_registers += count;
  }

  uint32_t base_index = (packet & 0x7FFF);
  uint32_t write_one_reg = (packet >> 15) & 0x1;
  if (!write_one_reg) {
    // A register range: the backends write known ranges (constants, fetch constants, context
    // registers) in bulk.
    WriteRegisterRangeFromRing(reader, base_index, count);
    return true;
  }
  for (uint32_t m = 0; m < count; m++) {
    uint32_t reg_data = reader->ReadAndSwap<uint32_t>();
    uint32_t target_index = write_one_reg ? base_index : base_index + m;
    WriteRegister(target_index, reg_data);
  }

  return true;
}

bool CommandProcessor::ExecutePacketType1(memory::RingBuffer* reader, uint32_t packet) {
  // Type-1 packet.
  // Contains two registers of data. Type-0 should be more common.
  uint32_t reg_index_1 = packet & 0x7FF;
  uint32_t reg_index_2 = (packet >> 11) & 0x7FF;
  uint32_t reg_data_1 = reader->ReadAndSwap<uint32_t>();
  uint32_t reg_data_2 = reader->ReadAndSwap<uint32_t>();
  WriteRegister(reg_index_1, reg_data_1);
  WriteRegister(reg_index_2, reg_data_2);
  return true;
}

bool CommandProcessor::ExecutePacketType2(memory::RingBuffer* reader, uint32_t packet) {
  // Type-2 packet.
  // No-op. Do nothing.
  return true;
}

bool CommandProcessor::ExecutePacketType3(memory::RingBuffer* reader, uint32_t packet) {
  // Type-3 packet.
  uint32_t opcode = (packet >> 8) & 0x7F;
  uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
  auto data_start_offset = reader->read_offset();

  if (reader->read_count() < count * sizeof(uint32_t)) {
    REXGPU_ERROR("ExecutePacketType3 overflow (read count {:08X}, packet count {:08X})",
                 reader->read_count(), count * sizeof(uint32_t));
    return false;
  }

  // & 1 == predicate - when set, we do bin check to see if we should execute
  // the packet. Only type 3 packets are affected.
  // We also skip predicated swaps, as they are never valid (probably?).
  const bool is_draw = opcode == PM4_DRAW_INDX || opcode == PM4_DRAW_INDX_2;
  const bool stats = REXCVAR_GET(gpu_packet_stats) > 0;
  if (packet & 1) {
    bool any_pass = (bin_select_ & bin_mask_) != 0;
    if (!any_pass || opcode == PM4_XE_SWAP) {
      if (stats && is_draw) ++packet_stats_.draws_predicated_out;
      reader->AdvanceRead(count * sizeof(uint32_t));
      return true;
    }
  }
  if (stats) {
    ++packet_stats_.type3[opcode];
    if (is_draw) {
      ++packet_stats_.draws[std::min(indirect_depth_, PacketStats::kDepths - 1)];
    }
  }

  bool result = false;
  switch (opcode) {
    case PM4_ME_INIT:
      result = ExecutePacketType3_ME_INIT(reader, packet, count);
      break;
    case PM4_NOP:
      result = ExecutePacketType3_NOP(reader, packet, count);
      break;
    case PM4_INTERRUPT:
      result = ExecutePacketType3_INTERRUPT(reader, packet, count);
      break;
    case PM4_XE_SWAP:
      result = ExecutePacketType3_XE_SWAP(reader, packet, count);
      break;
    case PM4_INDIRECT_BUFFER:
    case PM4_INDIRECT_BUFFER_PFD:
      result = ExecutePacketType3_INDIRECT_BUFFER(reader, packet, count);
      break;
    case PM4_WAIT_REG_MEM:
      result = ExecutePacketType3_WAIT_REG_MEM(reader, packet, count);
      break;
    case PM4_REG_RMW:
      result = ExecutePacketType3_REG_RMW(reader, packet, count);
      break;
    case PM4_REG_TO_MEM:
      result = ExecutePacketType3_REG_TO_MEM(reader, packet, count);
      break;
    case PM4_MEM_WRITE:
      result = ExecutePacketType3_MEM_WRITE(reader, packet, count);
      break;
    case PM4_COND_WRITE:
      result = ExecutePacketType3_COND_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE:
      result = ExecutePacketType3_EVENT_WRITE(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_SHD:
      result = ExecutePacketType3_EVENT_WRITE_SHD(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_EXT:
      result = ExecutePacketType3_EVENT_WRITE_EXT(reader, packet, count);
      break;
    case PM4_EVENT_WRITE_ZPD:
      result = ExecutePacketType3_EVENT_WRITE_ZPD(reader, packet, count);
      break;
    case PM4_DRAW_INDX:
      result = ExecutePacketType3_DRAW_INDX(reader, packet, count);
      break;
    case PM4_DRAW_INDX_2:
      result = ExecutePacketType3_DRAW_INDX_2(reader, packet, count);
      break;
    case PM4_SET_CONSTANT:
      result = ExecutePacketType3_SET_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_CONSTANT2:
      result = ExecutePacketType3_SET_CONSTANT2(reader, packet, count);
      break;
    case PM4_LOAD_ALU_CONSTANT:
      result = ExecutePacketType3_LOAD_ALU_CONSTANT(reader, packet, count);
      break;
    case PM4_SET_SHADER_CONSTANTS:
      result = ExecutePacketType3_SET_SHADER_CONSTANTS(reader, packet, count);
      break;
    case PM4_IM_LOAD:
      result = ExecutePacketType3_IM_LOAD(reader, packet, count);
      break;
    case PM4_IM_LOAD_IMMEDIATE:
      result = ExecutePacketType3_IM_LOAD_IMMEDIATE(reader, packet, count);
      break;
    case PM4_INVALIDATE_STATE:
      result = ExecutePacketType3_INVALIDATE_STATE(reader, packet, count);
      break;
    case PM4_VIZ_QUERY:
      result = ExecutePacketType3_VIZ_QUERY(reader, packet, count);
      break;

    case PM4_SET_BIN_MASK_LO: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_MASK_HI: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (bin_mask_ & 0xFFFFFFFFull) | (static_cast<uint64_t>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_LO: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (bin_select_ & 0xFFFFFFFF00000000ull) | value;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT_HI: {
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (bin_select_ & 0xFFFFFFFFull) | (static_cast<uint64_t>(value) << 32);
      result = true;
    } break;
    case PM4_SET_BIN_MASK: {
      assert_true(count == 2);
      uint64_t val_hi = reader->ReadAndSwap<uint32_t>();
      uint64_t val_lo = reader->ReadAndSwap<uint32_t>();
      bin_mask_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_SET_BIN_SELECT: {
      assert_true(count == 2);
      uint64_t val_hi = reader->ReadAndSwap<uint32_t>();
      uint64_t val_lo = reader->ReadAndSwap<uint32_t>();
      bin_select_ = (val_hi << 32) | val_lo;
      result = true;
    } break;
    case PM4_CONTEXT_UPDATE: {
      assert_true(count == 1);
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      REXGPU_INFO("GPU context update = {:08X}", value);
      assert_true(value == 0);
      result = true;
      break;
    }
    case PM4_WAIT_FOR_IDLE: {
      // This opcode is used by 5454084E while going / being ingame.
      assert_true(count == 1);
      uint32_t value = reader->ReadAndSwap<uint32_t>();
      REXGPU_INFO("GPU wait for idle = {:08X}", value);
      result = true;
      break;
    }

    default:
      REXGPU_INFO("Unimplemented GPU OPCODE: 0x{:02X}\t\tCOUNT: {}\n", opcode, count);
      assert_always();
      reader->AdvanceRead(count * sizeof(uint32_t));
      break;
  }

  assert_true(reader->read_offset() ==
              (data_start_offset + (count * sizeof(uint32_t))) % reader->capacity());
  return result;
}

bool CommandProcessor::ExecutePacketType3_ME_INIT(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  // initialize CP's micro-engine
  me_bin_.clear();
  for (uint32_t i = 0; i < count; i++) {
    me_bin_.push_back(reader->ReadAndSwap<uint32_t>());
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3_NOP(memory::RingBuffer* reader, uint32_t packet,
                                              uint32_t count) {
  // skip N 32-bit words to get to the next packet
  // No-op, ignore some data.
  reader->AdvanceRead(count * sizeof(uint32_t));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INTERRUPT(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // generate interrupt from the command stream
  uint32_t cpu_mask = reader->ReadAndSwap<uint32_t>();
  for (int n = 0; n < 6; n++) {
    if (cpu_mask & (1 << n)) {
      if (graphics_system_) {
        graphics_system_->DispatchInterruptCallback(1, n);
      }
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_XE_SWAP(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

#ifdef REXGLUE_ENABLE_PERF_COUNTERS
  {
    static uint64_t last_frame_tick = 0;
    uint64_t now = rex::chrono::Clock::QueryHostTickCount();
    if (last_frame_tick) {
      uint64_t freq = rex::chrono::Clock::QueryHostTickFrequency();
      int64_t dt_us = static_cast<int64_t>((now - last_frame_tick) * 1000000 / freq);
      PROFILE_FRAME_TIME_US(dt_us);
      PROFILE_FPS(freq / (now - last_frame_tick));
    }
    last_frame_tick = now;
  }
#endif
  rex::perf::Profiler::Flip();

  // Xenia-specific VdSwap hook.
  // VdSwap will post this to tell us we need to swap the screen/fire an
  // interrupt.
  // 63 words here, but only the first has any data.
  uint32_t magic = reader->ReadAndSwap<memory::fourcc_t>();
  assert_true(magic == kSwapSignature);

  // TODO(benvanik): only swap frontbuffer ptr.
  uint32_t frontbuffer_ptr = reader->ReadAndSwap<uint32_t>();
  uint32_t frontbuffer_width = reader->ReadAndSwap<uint32_t>();
  uint32_t frontbuffer_height = reader->ReadAndSwap<uint32_t>();
  reader->AdvanceRead((count - 4) * sizeof(uint32_t));

  if (graphics_system_->observer_count()) {
    system::GpuSwapInfo swap;
    swap.frontbuffer_address = frontbuffer_ptr;
    swap.width = frontbuffer_width;
    swap.height = frontbuffer_height;
    swap.registers = register_file_->values;
    swap.register_count = RegisterFile::kRegisterCount;
    uint32_t mips_address, mips_length;
    swap.frontbuffer_texture.kind = system::GpuMemoryRange::Kind::kTextureBase;
    TextureCache::GetGuestMemoryRanges(register_file_->GetTextureFetch(0),
                                       &swap.frontbuffer_texture.address,
                                       &swap.frontbuffer_texture.length, &mips_address,
                                       &mips_length);
    static_assert(sizeof(reg::DC_LUT_PWL_DATA) == sizeof(uint32_t) &&
                  sizeof(reg::DC_LUT_30_COLOR) == sizeof(uint32_t));
    swap.gamma_ramp_pwl = &gamma_ramp_pwl_rgb_[0][0].value;
    swap.gamma_ramp_table = &gamma_ramp_256_entry_table_[0].value;
    NotifyObservers([&](system::IGpuObserver& o) { o.OnSwap(swap); });
  }
  IssueSwap(frontbuffer_ptr, frontbuffer_width, frontbuffer_height);
  register_line_stats::OnSwap();

  if (const int32_t every = REXCVAR_GET(gpu_packet_stats); every > 0) {
    if (++packet_stats_.frames >= uint64_t(every)) ReportPacketStats();
  }

  ++counter_;
  return true;
}

bool CommandProcessor::ExecutePacketType3_INDIRECT_BUFFER(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // indirect buffer dispatch
  uint32_t list_ptr = CpuToGpu(reader->ReadAndSwap<uint32_t>());
  uint32_t list_length = reader->ReadAndSwap<uint32_t>();
  assert_zero(list_length & ~0xFFFFF);
  list_length &= 0xFFFFF;
  if (REXCVAR_GET(gpu_packet_stats) > 0) {
    // The buffer runs one level below the packet that calls it.
    const uint32_t depth = std::min(indirect_depth_ + 1, PacketStats::kDepths - 1);
    ++packet_stats_.indirect_buffers[depth];
    packet_stats_.indirect_dwords[depth] += list_length;
    if (depth >= 2) {
      packet_stats_.nested_targets[list_ptr] = list_length;
      const uint64_t hash = XXH3_64bits(memory_->TranslatePhysical(list_ptr),
                                        size_t(list_length) * sizeof(uint32_t));
      auto [it, inserted] = nested_hashes_.try_emplace(list_ptr, hash);
      if (!inserted) {
        if (it->second == hash) {
          ++packet_stats_.nested_runs_same;
        } else {
          ++packet_stats_.nested_runs_changed;
          ++packet_stats_.nested_changed[list_ptr];
          it->second = hash;
        }
      }
    }
  }
  ExecuteIndirectBuffer(GpuToCpu(list_ptr), list_length);
  return true;
}

bool CommandProcessor::ExecutePacketType3_WAIT_REG_MEM(memory::RingBuffer* reader, uint32_t packet,
                                                       uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // wait until a register or memory location is a specific value

  uint32_t wait_info = reader->ReadAndSwap<uint32_t>();
  uint32_t poll_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t ref = reader->ReadAndSwap<uint32_t>();
  uint32_t mask = reader->ReadAndSwap<uint32_t>();
  uint32_t wait = reader->ReadAndSwap<uint32_t>();

  bool is_memory = (wait_info & 0x10) != 0;

  // gpu_log_wait_reg_mem: what the waits poll and how long they take, summed over 5 s.
  const bool log_waits = REXCVAR_GET(gpu_log_wait_reg_mem);
  const auto wait_start = log_waits ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
  uint32_t sleeps = 0;
  bool observers_told = false;

  bool matched = false;
  do {
    uint32_t value = 0;
    if (is_memory) {
      memory_->ProvidePhysicalMemory(poll_reg_addr & ~uint32_t(0x3), 4);
      value =
          *reinterpret_cast<uint32_t*>(memory_->TranslatePhysical(poll_reg_addr & ~uint32_t(0x3)));
      value = xenos::GpuSwap(value, static_cast<xenos::Endian>(poll_reg_addr & 0x3));
    } else {
      value = ReadRegisterValue(poll_reg_addr);
      if (poll_reg_addr == XE_GPU_REG_COHER_STATUS_HOST) {
        MakeCoherent();
        value = ReadRegisterValue(poll_reg_addr);
      }
    }
    switch (wait_info & 0x7) {
      case 0x0:  // Never.
        matched = false;
        break;
      case 0x1:  // Less than reference.
        matched = (value & mask) < ref;
        break;
      case 0x2:  // Less than or equal to reference.
        matched = (value & mask) <= ref;
        break;
      case 0x3:  // Equal to reference.
        matched = (value & mask) == ref;
        break;
      case 0x4:  // Not equal to reference.
        matched = (value & mask) != ref;
        break;
      case 0x5:  // Greater than or equal to reference.
        matched = (value & mask) >= ref;
        break;
      case 0x6:  // Greater than reference.
        matched = (value & mask) > ref;
        break;
      case 0x7:  // Always
        matched = true;
        break;
    }
    if (!matched) {
      // Wait.
      if (wait >= 0x100) {
        if (!observers_told) {
          // Once per wait: observers may hand their recorded work to the GPU first.
          observers_told = true;
          NotifyObservers([](system::IGpuObserver& o) {
            o.OnCommandProcessorWait(system::IGpuObserver::WaitReason::kWaitRegMem);
          });
        }
        PrepareForWait();
        if (!REXCVAR_GET(vsync)) {
          // User wants it fast and dangerous.
          rex::thread::MaybeYield();
        } else {
          // gpu_wait_reg_mem_poll_us (default 250 us) instead of the packet's own interval
          // (wait / 0x100 ms): Forza Motorsport 4's frames wait here twice for a value its CPU side
          // writes (its swap pacing), and a late wake-up delays the whole next frame - with a
          // heavy frame, past the next vblank.
          const int poll_us = REXCVAR_GET(gpu_wait_reg_mem_poll_us);
          rex::thread::Sleep(poll_us > 0
                                 ? std::chrono::microseconds(poll_us)
                                 : std::chrono::microseconds(std::chrono::milliseconds(wait / 0x100)));
          ++sleeps;
        }
        rex::thread::SyncMemory();
        ReturnFromWait();

        if (!worker_running_) {
          // Short-circuited exit.
          return false;
        }
      } else {
        rex::thread::MaybeYield();
      }
    }
  } while (!matched);

  if (log_waits) {
    struct Stats {
      uint64_t waits = 0, sleeping_waits = 0, sleeps = 0, wait_us = 0;
    };
    static std::map<std::pair<uint32_t, uint32_t>, Stats> stats;  // (wait_info, address) -> stats
    static auto last_report = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    Stats& s = stats[{wait_info, poll_reg_addr}];
    ++s.waits;
    s.sleeping_waits += sleeps ? 1 : 0;
    s.sleeps += sleeps;
    s.wait_us += uint64_t(
        std::chrono::duration_cast<std::chrono::microseconds>(now - wait_start).count());
    if (now - last_report >= std::chrono::seconds(5)) {
      for (const auto& [key, v] : stats) {
        REXGPU_INFO(
            "WAIT_REG_MEM {} {:08X} (info {:02X}, wait {:X}): {} waits, {} slept ({} sleeps), "
            "{:.1f} ms waiting in all, {:.0f} us a wait",
            (key.first & 0x10) ? "memory" : "register", key.second, key.first, wait, v.waits,
            v.sleeping_waits, v.sleeps, v.wait_us / 1000.0,
            v.waits ? double(v.wait_us) / double(v.waits) : 0.0);
      }
      stats.clear();
      last_report = now;
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_REG_RMW(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  // register read/modify/write
  // ? (used during shader upload and edram setup)
  uint32_t rmw_info = reader->ReadAndSwap<uint32_t>();
  uint32_t and_mask = reader->ReadAndSwap<uint32_t>();
  uint32_t or_mask = reader->ReadAndSwap<uint32_t>();
  uint32_t value = register_file_->values[rmw_info & 0x1FFF];
  if ((rmw_info >> 31) & 0x1) {
    // & reg
    value &= register_file_->values[and_mask & 0x1FFF];
  } else {
    // & imm
    value &= and_mask;
  }
  if ((rmw_info >> 30) & 0x1) {
    // | reg
    value |= register_file_->values[or_mask & 0x1FFF];
  } else {
    // | imm
    value |= or_mask;
  }
  WriteRegister(rmw_info & 0x1FFF, value);
  return true;
}

bool CommandProcessor::ExecutePacketType3_REG_TO_MEM(memory::RingBuffer* reader, uint32_t packet,
                                                     uint32_t count) {
  // Copy Register to Memory (?)
  // Count is 2, assuming a Register Addr and a Memory Addr.

  uint32_t reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t mem_addr = reader->ReadAndSwap<uint32_t>();

  uint32_t reg_val = ReadRegisterValue(reg_addr);

  auto endianness = static_cast<xenos::Endian>(mem_addr & 0x3);
  mem_addr &= ~0x3;
  reg_val = GpuSwap(reg_val, endianness);
  memory_->ProvidePhysicalMemory(mem_addr, 4);
  memory::store(memory_->TranslatePhysical(mem_addr), reg_val);
  GpuWrites().Notify();

  return true;
}

bool CommandProcessor::ExecutePacketType3_MEM_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  uint32_t write_addr = reader->ReadAndSwap<uint32_t>();
  for (uint32_t i = 0; i < count - 1; i++) {
    uint32_t write_data = reader->ReadAndSwap<uint32_t>();

    auto endianness = static_cast<xenos::Endian>(write_addr & 0x3);
    auto addr = write_addr & ~0x3;
    write_data = GpuSwap(write_data, endianness);
    memory_->ProvidePhysicalMemory(addr, 4);
    memory::store(memory_->TranslatePhysical(addr), write_data);
    write_addr += 4;
  }
  GpuWrites().Notify();

  return true;
}

bool CommandProcessor::ExecutePacketType3_COND_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                     uint32_t count) {
  // conditional write to memory or register
  uint32_t wait_info = reader->ReadAndSwap<uint32_t>();
  uint32_t poll_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t ref = reader->ReadAndSwap<uint32_t>();
  uint32_t mask = reader->ReadAndSwap<uint32_t>();
  uint32_t write_reg_addr = reader->ReadAndSwap<uint32_t>();
  uint32_t write_data = reader->ReadAndSwap<uint32_t>();
  uint32_t value;
  if (wait_info & 0x10) {
    // Memory.
    auto endianness = static_cast<xenos::Endian>(poll_reg_addr & 0x3);
    poll_reg_addr &= ~0x3;
    memory_->ProvidePhysicalMemory(poll_reg_addr, 4);
    value = memory::load<uint32_t>(memory_->TranslatePhysical(poll_reg_addr));
    value = GpuSwap(value, endianness);
  } else {
    // Register.
    value = ReadRegisterValue(poll_reg_addr);
  }
  bool matched = false;
  switch (wait_info & 0x7) {
    case 0x0:  // Never.
      matched = false;
      break;
    case 0x1:  // Less than reference.
      matched = (value & mask) < ref;
      break;
    case 0x2:  // Less than or equal to reference.
      matched = (value & mask) <= ref;
      break;
    case 0x3:  // Equal to reference.
      matched = (value & mask) == ref;
      break;
    case 0x4:  // Not equal to reference.
      matched = (value & mask) != ref;
      break;
    case 0x5:  // Greater than or equal to reference.
      matched = (value & mask) >= ref;
      break;
    case 0x6:  // Greater than reference.
      matched = (value & mask) > ref;
      break;
    case 0x7:  // Always
      matched = true;
      break;
  }
  if (matched) {
    // Write.
    if (wait_info & 0x100) {
      // Memory.
      auto endianness = static_cast<xenos::Endian>(write_reg_addr & 0x3);
      write_reg_addr &= ~0x3;
      write_data = GpuSwap(write_data, endianness);
      memory_->ProvidePhysicalMemory(write_reg_addr, 4);
      memory::store(memory_->TranslatePhysical(write_reg_addr), write_data);
      GpuWrites().Notify();
    } else {
      // Register.
      WriteRegister(write_reg_addr, write_data);
    }
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE(memory::RingBuffer* reader, uint32_t packet,
                                                      uint32_t count) {
  // generate an event that creates a write to memory when completed
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  if (count == 1) {
    // Just an event flag? Where does this write?
  } else {
    // Write to an address.
    assert_always();
    reader->AdvanceRead((count - 1) * sizeof(uint32_t));
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_SHD(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // generate a VS|PS_done event
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  uint32_t value = reader->ReadAndSwap<uint32_t>();

  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  uint32_t data_value;
  if ((initiator >> 31) & 0x1) {
    // Write counter (GPU vblank counter?).
    data_value = counter_;
  } else {
    // Write value.
    data_value = value;
  }
  auto endianness = static_cast<xenos::Endian>(address & 0x3);
  address &= ~0x3;
  data_value = GpuSwap(data_value, endianness);
  memory_->ProvidePhysicalMemory(address, 4);
  memory::store(memory_->TranslatePhysical(address), data_value);
  GpuWrites().Notify();
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_EXT(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // generate a screen extent event
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  auto endianness = static_cast<xenos::Endian>(address & 0x3);
  address &= ~0x3;

  // Let us hope we can fake this.
  // This callback tells the driver the xy coordinates affected by a previous
  // drawcall.
  // https://www.google.com/patents/US20060055701
  uint16_t extents[] = {
      0 >> 3,                                    // min x
      xenos::kTexture2DCubeMaxWidthHeight >> 3,  // max x
      0 >> 3,                                    // min y
      xenos::kTexture2DCubeMaxWidthHeight >> 3,  // max y
      0,                                         // min z
      1,                                         // max z
  };
  assert_true(endianness == xenos::Endian::k8in16);
  memory_->ProvidePhysicalMemory(address, sizeof(extents));
  memory::copy_and_swap_16_unaligned(memory_->TranslatePhysical(address), extents,
                                     rex::countof(extents));
  GpuWrites().Notify();
  return true;
}

bool CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader,
                                                          uint32_t packet, uint32_t count) {
  // Set by D3D as BE but struct ABI is LE
  const uint32_t kQueryFinished = rex::byte_swap(0xFFFFFEED);
  assert_true(count == 1);
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  // Writeback initiator.
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
  if (ObserverClaimsOcclusionQuery()) return true;

  // Occlusion queries:
  // This command is send on query begin and end.
  // As a workaround report some fixed amount of passed samples.
  auto fake_sample_count = REXCVAR_GET(query_occlusion_fake_sample_count);
  if (fake_sample_count >= 0) {
    memory_->ProvidePhysicalMemory(register_file_->values[XE_GPU_REG_RB_SAMPLE_COUNT_ADDR],
                                   sizeof(xe_gpu_depth_sample_counts));
    auto* pSampleCounts = memory_->TranslatePhysical<xe_gpu_depth_sample_counts*>(
        register_file_->values[XE_GPU_REG_RB_SAMPLE_COUNT_ADDR]);
    if (!pSampleCounts) {
      return true;
    }
    // 0xFFFFFEED is written to this two locations by D3D only on D3DISSUE_END
    // and used to detect a finished query.
    bool is_end_via_z_pass =
        pSampleCounts->ZPass_A == kQueryFinished || pSampleCounts->ZPass_B == kQueryFinished;
    // Older versions of D3D also checks for ZFail (4D5307D5).
    bool is_end_via_z_fail =
        pSampleCounts->ZFail_A == kQueryFinished || pSampleCounts->ZFail_B == kQueryFinished;
    std::memset(pSampleCounts, 0, sizeof(xe_gpu_depth_sample_counts));
    if (is_end_via_z_pass || is_end_via_z_fail) {
      pSampleCounts->ZPass_A = fake_sample_count;
      pSampleCounts->Total_A = fake_sample_count;
    }
    GpuWrites().Notify();
  }

  return true;
}

bool CommandProcessor::ExecutePacketType3Draw(memory::RingBuffer* reader, uint32_t packet,
                                              const char* opcode_name, uint32_t viz_query_condition,
                                              uint32_t count_remaining) {
  // if viz_query_condition != 0, this is a conditional draw based on viz query.
  // This ID matches the one issued in PM4_VIZ_QUERY
  // uint32_t viz_id = viz_query_condition & 0x3F;
  // when true, render conditionally based on query result
  // uint32_t viz_use = viz_query_condition & 0x100;

  assert_not_zero(count_remaining);
  if (!count_remaining) {
    REXGPU_ERROR("{}: Packet too small, can't read VGT_DRAW_INITIATOR", opcode_name);
    return false;
  }
  // Whether any register was written since the last draw the observers saw (before this draw's
  // own writes below).
  const uint64_t cpu_register_writes = cpu_register_writes_.load(std::memory_order_relaxed);
  const bool registers_unchanged = register_writes_ == register_writes_at_draw_ &&
                                   cpu_register_writes == cpu_register_writes_at_draw_;
  reg::VGT_DRAW_INITIATOR vgt_draw_initiator;
  vgt_draw_initiator.value = reader->ReadAndSwap<uint32_t>();
  --count_remaining;
  WriteRegister(XE_GPU_REG_VGT_DRAW_INITIATOR, vgt_draw_initiator.value);

  bool draw_succeeded = true;
  // TODO(Triang3l): Remove IndexBufferInfo and replace handling of all this
  // with PrimitiveProcessor when the old Vulkan renderer is removed.
  bool is_indexed = false;
  IndexBufferInfo index_buffer_info;
  switch (vgt_draw_initiator.source_select) {
    case xenos::SourceSelect::kDMA: {
      // Indexed draw.
      is_indexed = true;

      // Two separate bounds checks so if there's only one missing register
      // value out of two, one uint32_t will be skipped in the command buffer,
      // not two.
      assert_not_zero(count_remaining);
      if (!count_remaining) {
        REXGPU_ERROR("{}: Packet too small, can't read VGT_DMA_BASE", opcode_name);
        return false;
      }
      uint32_t vgt_dma_base = reader->ReadAndSwap<uint32_t>();
      --count_remaining;
      WriteRegister(XE_GPU_REG_VGT_DMA_BASE, vgt_dma_base);
      reg::VGT_DMA_SIZE vgt_dma_size;
      assert_not_zero(count_remaining);
      if (!count_remaining) {
        REXGPU_ERROR("{}: Packet too small, can't read VGT_DMA_SIZE", opcode_name);
        return false;
      }
      vgt_dma_size.value = reader->ReadAndSwap<uint32_t>();
      --count_remaining;
      WriteRegister(XE_GPU_REG_VGT_DMA_SIZE, vgt_dma_size.value);

      uint32_t index_size_bytes = vgt_draw_initiator.index_size == xenos::IndexFormat::kInt16
                                      ? sizeof(uint16_t)
                                      : sizeof(uint32_t);
      // The base address must already be word-aligned according to the R6xx
      // documentation, but for safety.
      index_buffer_info.guest_base = vgt_dma_base & ~(index_size_bytes - 1);
      index_buffer_info.endianness = vgt_dma_size.swap_mode;
      index_buffer_info.format = vgt_draw_initiator.index_size;
      index_buffer_info.length = vgt_dma_size.num_words * index_size_bytes;
      index_buffer_info.count = vgt_draw_initiator.num_indices;
    } break;
    case xenos::SourceSelect::kImmediate: {
      // TODO(Triang3l): VGT_IMMED_DATA.
      REXGPU_ERROR(
          "{}: Using immediate vertex indices, which are not supported yet. "
          "Report the game to Xenia developers!",
          opcode_name, uint32_t(vgt_draw_initiator.source_select));
      draw_succeeded = false;
      assert_always();
    } break;
    case xenos::SourceSelect::kAutoIndex: {
      // Auto draw.
      index_buffer_info.guest_base = 0;
      index_buffer_info.length = 0;
    } break;
    default: {
      // Invalid source selection.
      draw_succeeded = false;
      assert_unhandled_case(vgt_draw_initiator.source_select);
    } break;
  }

  // Skip to the next command, for example, if there are immediate indexes that
  // we don't support yet.
  reader->AdvanceRead(count_remaining * sizeof(uint32_t));

  if (draw_succeeded) {
    auto viz_query = register_file_->Get<reg::PA_SC_VIZ_QUERY>();
    // A draw that only feeds a viz query is not executed; observers still see it.
    const bool viz_query_test = viz_query.viz_query_ena && viz_query.kill_pix_post_hi_z;
    bool major_mode_explicit =
        xenos::IsMajorModeExplicit(vgt_draw_initiator.major_mode, vgt_draw_initiator.prim_type);
    bool observer_rendered = false;
    if (graphics_system_->observer_count()) {
      system::GpuDrawInfo info;
      info.registers = register_file_->values;
      info.register_count = RegisterFile::kRegisterCount;
      info.primitive_type = uint32_t(vgt_draw_initiator.prim_type);
      info.index_count = vgt_draw_initiator.num_indices;
      info.source_select = uint32_t(vgt_draw_initiator.source_select);
      info.major_mode_explicit = major_mode_explicit;
      if (is_indexed) {
        info.index_base = index_buffer_info.guest_base;
        info.index_length_bytes = index_buffer_info.length;
        info.index_format = uint32_t(index_buffer_info.format);
        info.index_endianness = uint32_t(index_buffer_info.endianness);
      }
      if (Shader* vs = active_vertex_shader_) {
        info.vertex_shader_ucode = vs->ucode_dwords();
        info.vertex_shader_dwords = uint32_t(vs->ucode_dword_count());
        info.vertex_shader_hash = vs->ucode_data_hash();
        GetShaderUsage(*vs, &info.vertex_shader_usage);
      }
      if (Shader* ps = active_pixel_shader_) {
        info.pixel_shader_ucode = ps->ucode_dwords();
        info.pixel_shader_dwords = uint32_t(ps->ucode_dword_count());
        info.pixel_shader_hash = ps->ucode_data_hash();
        GetShaderUsage(*ps, &info.pixel_shader_usage);
      }
      info.viz_query_condition = viz_query_condition;
      info.viz_query_test = viz_query_test;
      info.registers_unchanged = registers_unchanged;
      // This draw's own register writes are part of what the next one compares with.
      register_writes_at_draw_ = register_writes_;
      cpu_register_writes_at_draw_ = cpu_register_writes;
      CollectObserverMemoryRanges(info);
      uint64_t written_lines[register_line_stats::kWords];
      if (register_line_stats::TakeWritten(written_lines)) {
        register_line_stats::OnDraw(register_file_->values, written_lines);
        if (register_line_stats::ForObservers()) {
          info.written_register_lines = written_lines;
          info.written_register_line_count = register_line_stats::kLines;
        }
      }
      NotifyObservers([&](system::IGpuObserver& o) { o.OnDraw(info); });
      observer_rendered = ObserverRendersDraws();
    }
    if (!viz_query_test && !observer_rendered) {
      // TODO(Triang3l): Don't drop the draw call completely if the vertex
      // shader has memexport.
      // TODO(Triang3l || JoelLinn): Handle this properly in the render
      // backends.
      draw_succeeded = IssueDraw(vgt_draw_initiator.prim_type, vgt_draw_initiator.num_indices,
                                 is_indexed ? &index_buffer_info : nullptr, major_mode_explicit);
      if (!draw_succeeded) {
        auto vgt_output_path_cntl = register_file_->Get<reg::VGT_OUTPUT_PATH_CNTL>();
        auto vgt_hos_cntl = register_file_->Get<reg::VGT_HOS_CNTL>();
        auto rb_modecontrol = register_file_->Get<reg::RB_MODECONTROL>();
        REXGPU_ERROR(
            "{}({}, {}, {}): Failed in backend "
            "(major_mode={}, explicit_major={}, path_select={}, tess_mode={}, edram_mode={})",
            opcode_name, static_cast<uint32_t>(vgt_draw_initiator.num_indices),
            uint32_t(vgt_draw_initiator.prim_type), uint32_t(vgt_draw_initiator.source_select),
            uint32_t(vgt_draw_initiator.major_mode), uint32_t(major_mode_explicit),
            uint32_t(vgt_output_path_cntl.path_select), uint32_t(vgt_hos_cntl.tess_mode),
            uint32_t(rb_modecontrol.edram_mode));
      }
    }
  }

  // If read the packed correctly, but merely couldn't execute it (because of,
  // for instance, features not supported by the host), don't terminate command
  // buffer processing as that would leave rendering in a way more inconsistent
  // state than just a single dropped draw command.
  return true;
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  // "initiate fetch of index buffer and draw"
  // Generally used by Xbox 360 Direct3D 9 for kDMA and kAutoIndex sources.
  // With a viz query token as the first one.
  uint32_t count_remaining = count;
  assert_not_zero(count_remaining);
  if (!count_remaining) {
    REXGPU_ERROR("PM4_DRAW_INDX: Packet too small, can't read the viz query token");
    return false;
  }
  uint32_t viz_query_condition = reader->ReadAndSwap<uint32_t>();
  --count_remaining;
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX", viz_query_condition,
                                count_remaining);
}

bool CommandProcessor::ExecutePacketType3_DRAW_INDX_2(memory::RingBuffer* reader, uint32_t packet,
                                                      uint32_t count) {
  // "draw using supplied indices in packet"
  // Generally used by Xbox 360 Direct3D 9 for kAutoIndex source.
  // No viz query token.
  return ExecutePacketType3Draw(reader, packet, "PM4_DRAW_INDX_2", 0, count);
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT(memory::RingBuffer* reader, uint32_t packet,
                                                       uint32_t count) {
  // load constant into chip and to memory
  // PM4_REG(reg) ((0x4 << 16) | (GSL_HAL_SUBBLOCK_OFFSET(reg)))
  //                                     reg - 0x2000
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0x7FF;
  uint32_t type = (offset_type >> 16) & 0xFF;
  uint32_t count_registers = count - 1;
  switch (type) {
    case 0:  // ALU
      WriteALURangeFromRing(reader, index, count_registers);
      break;
    case 1:  // FETCH
      WriteFetchRangeFromRing(reader, index, count_registers);
      break;
    case 2:  // BOOL
      WriteBoolRangeFromRing(reader, index, count_registers);
      break;
    case 3:  // LOOP
      WriteLoopRangeFromRing(reader, index, count_registers);
      break;
    case 4:  // REGISTERS
      WriteREGISTERSRangeFromRing(reader, index, count_registers);
      break;
    default:
      assert_always();
      reader->AdvanceRead((count - 1) * sizeof(uint32_t));
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_CONSTANT2(memory::RingBuffer* reader, uint32_t packet,
                                                        uint32_t count) {
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0xFFFF;
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

bool CommandProcessor::ExecutePacketType3_LOAD_ALU_CONSTANT(memory::RingBuffer* reader,
                                                            uint32_t packet, uint32_t count) {
  // load constants from memory
  uint32_t address = reader->ReadAndSwap<uint32_t>();
  address &= 0x3FFFFFFF;
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0x7FF;
  uint32_t size_dwords = reader->ReadAndSwap<uint32_t>();
  size_dwords &= 0xFFF;
  uint32_t type = (offset_type >> 16) & 0xFF;
  memory_->ProvidePhysicalMemory(address, size_dwords * sizeof(uint32_t));
  uint32_t* xlat_address = memory_->TranslatePhysical<uint32_t*>(address);
  switch (type) {
    case 0:  // ALU
      WriteALURangeFromMem(index, xlat_address, size_dwords);
      break;
    case 1:  // FETCH
      WriteFetchRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 2:  // BOOL
      WriteBoolRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 3:  // LOOP
      WriteLoopRangeFromMem(index, xlat_address, size_dwords);
      break;
    case 4:  // REGISTERS
      WriteREGISTERSRangeFromMem(index, xlat_address, size_dwords);
      break;
    default:
      assert_always();
      return true;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_SET_SHADER_CONSTANTS(memory::RingBuffer* reader,
                                                               uint32_t packet, uint32_t count) {
  uint32_t offset_type = reader->ReadAndSwap<uint32_t>();
  uint32_t index = offset_type & 0xFFFF;
  WriteRegisterRangeFromRing(reader, index, count - 1);
  return true;
}

// The dwords a program's exec blocks reach: its control flow (at the start, up to the first exec's
// instructions) read from `guest_dwords` (guest byte order), of which `available` are there.
static uint32_t GetShaderProgramDwords(const uint32_t* guest_dwords, uint32_t available) {
  uint32_t cf_pair_bound = available / 3;
  uint32_t end = 0;
  for (uint32_t i = 0; i < cf_pair_bound; ++i) {
    uint32_t dwords[3];
    for (uint32_t j = 0; j < 3; ++j) dwords[j] = rex::byte_swap(guest_dwords[i * 3 + j]);
    ucode::ControlFlowInstruction cf_ab[2];
    ucode::UnpackControlFlowInstructions(dwords, cf_ab);
    for (const ucode::ControlFlowInstruction& cf : cf_ab) {
      if (!ucode::IsControlFlowOpcodeExec(cf.opcode())) continue;
      cf_pair_bound = std::min(cf_pair_bound, cf.exec.address());
      end = std::max(end, (cf.exec.address() + cf.exec.count()) * 3);
    }
  }
  return end;
}

Shader* CommandProcessor::LoadShaderInstructions(xenos::ShaderType shader_type,
                                                 uint32_t guest_address,
                                                 const uint32_t* host_address, uint32_t start,
                                                 uint32_t size_dwords) {
  const uint32_t stage = shader_type == xenos::ShaderType::kPixel ? 1 : 0;
  std::vector<uint32_t>& memory = instruction_memory_[stage];
  const uint32_t end = start + size_dwords;
  if (memory.size() < end) memory.resize(end);
  std::memcpy(memory.data() + start, host_address, size_dwords * sizeof(uint32_t));
  uint32_t& written = instruction_memory_written_[stage];
  written = std::max(written, end);
  // A whole program (nearly every load): the shader from the load's own microcode, as always.
  if (!start && GetShaderProgramDwords(host_address, size_dwords) <= size_dwords) {
    return LoadShader(shader_type, guest_address, host_address, size_dwords);
  }
  // A part of one - FM4 reloads only the start of some programs: the program as the
  // instruction memory now holds it. Without that, its exec blocks would run past the microcode.
  const uint32_t program_dwords = std::max(end, GetShaderProgramDwords(memory.data(), written));
  const bool complete = program_dwords <= written;
  if (partial_shader_loads_ < 8) {
    REXGPU_INFO("Shader load: dwords {}-{} of a {} {}-dword program{}", start, end,
                stage ? "pixel" : "vertex", program_dwords,
                complete ? ", the rest from the instruction memory"
                         : " not all loaded before (left as loaded)");
  }
  ++partial_shader_loads_;
  if (!complete) return LoadShader(shader_type, guest_address, host_address, size_dwords);
  return LoadShader(shader_type, guest_address, memory.data(), program_dwords);
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // load sequencer instruction memory (pointer-based)
  uint32_t addr_type = reader->ReadAndSwap<uint32_t>();
  auto shader_type = static_cast<xenos::ShaderType>(addr_type & 0x3);
  uint32_t addr = addr_type & ~0x3;
  uint32_t start_size = reader->ReadAndSwap<uint32_t>();
  uint32_t start = start_size >> 16;
  uint32_t size_dwords = start_size & 0xFFFF;  // dwords

  memory_->ProvidePhysicalMemory(addr, size_dwords * sizeof(uint32_t));
  auto shader = LoadShaderInstructions(shader_type, addr,
                                       memory_->TranslatePhysical<uint32_t*>(addr), start,
                                       size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      assert_unhandled_case(shader_type);
      return false;
  }
  return true;
}

bool CommandProcessor::ExecutePacketType3_IM_LOAD_IMMEDIATE(memory::RingBuffer* reader,
                                                            uint32_t packet, uint32_t count) {
  SCOPE_profile_cpu_f("gpu");

  // load sequencer instruction memory (code embedded in packet)
  uint32_t dword0 = reader->ReadAndSwap<uint32_t>();
  uint32_t dword1 = reader->ReadAndSwap<uint32_t>();
  auto shader_type = static_cast<xenos::ShaderType>(dword0);
  uint32_t start_size = dword1;
  uint32_t start = start_size >> 16;
  uint32_t size_dwords = start_size & 0xFFFF;  // dwords
  assert_true(reader->read_count() >= size_dwords * 4);
  assert_true(count - 2 >= size_dwords);
  auto shader =
      LoadShaderInstructions(shader_type, uint32_t(reader->read_ptr()),
                             reinterpret_cast<uint32_t*>(reader->read_ptr()), start, size_dwords);
  switch (shader_type) {
    case xenos::ShaderType::kVertex:
      active_vertex_shader_ = shader;
      break;
    case xenos::ShaderType::kPixel:
      active_pixel_shader_ = shader;
      break;
    default:
      assert_unhandled_case(shader_type);
      return false;
  }
  reader->AdvanceRead(size_dwords * sizeof(uint32_t));
  return true;
}

bool CommandProcessor::ExecutePacketType3_INVALIDATE_STATE(memory::RingBuffer* reader,
                                                           uint32_t packet, uint32_t count) {
  // selective invalidation of state pointers
  /*uint32_t mask =*/reader->ReadAndSwap<uint32_t>();
  // driver_->InvalidateState(mask);
  return true;
}

bool CommandProcessor::ExecutePacketType3_VIZ_QUERY(memory::RingBuffer* reader, uint32_t packet,
                                                    uint32_t count) {
  // begin/end initiator for viz query extent processing
  // https://www.google.com/patents/US20050195186
  assert_true(count == 1);

  uint32_t dword0 = reader->ReadAndSwap<uint32_t>();

  uint32_t id = dword0 & 0x3F;
  uint32_t end = dword0 & 0x100;
  if (graphics_system_->observer_count()) {
    NotifyObservers([&](system::IGpuObserver& o) { o.OnVizQuery(id, end != 0); });
  }
  if (!end) {
    // begin a new viz query @ id
    // On hardware this clears the internal state of the scan converter (which
    // is different to the register)
    WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, VIZQUERY_START);
    REXGPU_DEBUG("Begin viz query ID {:02X}", id);
  } else {
    // end the viz query
    WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, VIZQUERY_END);
    REXGPU_DEBUG("End viz query ID {:02X}", id);
    // The scan converter writes the internal result back to the register here.
    // We just fake it and say it was visible in case it is read back.
    if (id < 32) {
      register_file_->values[XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_0] |= uint32_t(1) << id;
    } else {
      register_file_->values[XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_1] |= uint32_t(1) << (id - 32);
    }
    register_line_stats::Note(id < 32 ? XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_0
                                      : XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_1,
                              1);
  }

  return true;
}

}  // namespace rex::graphics
