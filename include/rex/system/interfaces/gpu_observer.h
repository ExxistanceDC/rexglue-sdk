/**
 * @file        system/interfaces/gpu_observer.h
 * @brief       Read-only view of the command stream a GPU plugin executes
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>

namespace rex::system {

// Which constants and fetch slots a shader reads, from the SDK's microcode analysis.
struct GpuShaderUsage {
  // Bit i: float constant i of the shader's bank (vertex shaders: register 0x4000 + 4i, pixel
  // shaders: 0x4400 + 4i). All set when the shader indexes constants at run time.
  uint64_t float_constants[4] = {};
  bool float_dynamic_addressing = false;
  uint32_t bool_constants[8] = {};  // bit i: bool constant i
  uint32_t loop_constants = 0;      // bit i: loop constant i
  uint32_t vertex_fetch[3] = {};    // bit i: vertex fetch constant i (2 dwords at 0x4800 + 2i)
  uint32_t texture_fetch = 0;       // bit i: texture fetch constant i (6 dwords at 0x4800 + 6i)
};

// A range of guest physical memory a draw reads - or, for a resolve, writes.
struct GpuMemoryRange {
  enum class Kind : uint8_t {
    kIndexBuffer,
    kVertexBuffer,        // slot: vertex fetch constant 0-95
    kTextureBase,         // slot: texture fetch constant 0-31; the base level
    kTextureMips,         // slot: texture fetch constant 0-31; levels 1 and smaller
    kResolveDestination,  // written: where a resolve (EDRAM copy) stores its result
  };
  Kind kind = Kind::kIndexBuffer;
  uint8_t slot = 0;
  uint32_t address = 0;  // guest physical
  uint32_t length = 0;   // bytes
};

// What the command processor is about to execute for one draw packet (DRAW_INDX / DRAW_INDX_2).
// Resolves are draws too: RB_MODECONTROL.edram_mode selects copy. Pointers are valid only for the
// duration of the call.
struct GpuDrawInfo {
  // The whole register file (host-endian), as the backend sees it for this draw.
  const uint32_t* registers = nullptr;
  uint32_t register_count = 0;
  // No register was written since the previous draw the observers saw, except this draw's own
  // VGT_DRAW_INITIATOR, VGT_DMA_BASE and VGT_DMA_SIZE: the register file holds the previous draw's
  // values but those. False whenever in doubt (the first draw; any register write in between, even
  // of the same value, by a packet or by the CPU).
  bool registers_unchanged = false;

  uint32_t primitive_type = 0;  // xenos::PrimitiveType
  uint32_t index_count = 0;     // VGT_DRAW_INITIATOR.num_indices
  uint32_t source_select = 0;   // xenos::SourceSelect: 0 DMA (indexed), 1 immediate, 2 auto
  bool major_mode_explicit = false;

  // Indexed draws only.
  uint32_t index_base = 0;          // guest physical address
  uint32_t index_length_bytes = 0;  // bytes of the index buffer the draw may read
  uint32_t index_format = 0;        // xenos::IndexFormat: 0 = 16-bit, 1 = 32-bit
  uint32_t index_endianness = 0;    // xenos::Endian

  // Shaders bound for the draw (microcode as the SDK's Shader keeps it: host byte order); null if
  // none is bound.
  const uint32_t* vertex_shader_ucode = nullptr;
  uint32_t vertex_shader_dwords = 0;
  uint64_t vertex_shader_hash = 0;  // hash of the microcode, as the backends key shaders
  GpuShaderUsage vertex_shader_usage;
  const uint32_t* pixel_shader_ucode = nullptr;
  uint32_t pixel_shader_dwords = 0;
  uint64_t pixel_shader_hash = 0;
  GpuShaderUsage pixel_shader_usage;

  // Guest memory the draw reads through the index buffer and the fetch constants its shaders
  // use (vertex buffers, texture levels as the texture cache would load them), and for a resolve
  // the range it writes. Ranges may overlap; empty ranges are left out.
  const GpuMemoryRange* memory_ranges = nullptr;
  uint32_t memory_range_count = 0;
  bool is_resolve = false;  // RB_MODECONTROL selects an EDRAM copy

  // Viz queries (PM4_VIZ_QUERY, see IGpuObserver::OnVizQuery). The first dword of PM4_DRAW_INDX:
  // bits 0-5 a query ID, bit 8 set when the draw renders only if that query found something
  // visible (0 for PM4_DRAW_INDX_2). The backends ignore the condition and render the draw.
  uint32_t viz_query_condition = 0;
  // PA_SC_VIZ_QUERY enables a query and kills the draw's pixels after the hierarchical Z test:
  // the draw only feeds the query. The backends do not execute it.
  bool viz_query_test = false;

  // The register file's lines (16 registers each: line n holds registers 16n to 16n + 15) written
  // since the previous draw the observers saw - by a packet, by the command processor itself or by
  // the CPU - one bit a line (line n: bit n % 64 of word n / 64), written_register_line_count lines.
  // A bit means written, not changed. Set only while an observer asked for them
  // (IGpuObserver::WantsWrittenRegisterLines), else null; writes are noted from the time the first
  // such observer was added. A CPU write landing during the draw may be noted with the next one.
  const uint64_t* written_register_lines = nullptr;
  uint32_t written_register_line_count = 0;
};

// A frame being presented (VdSwap). Pointers are valid only for the duration of the call.
struct GpuSwapInfo {
  uint32_t frontbuffer_address = 0;  // guest physical, from the swap packet
  uint32_t width = 0, height = 0;
  // The register file at the swap. Texture fetch constant 0 (registers 0x4800-0x4805) describes
  // the frontbuffer texture the backends present.
  const uint32_t* registers = nullptr;
  uint32_t register_count = 0;
  // Guest memory of that texture's base level, as the texture cache would load it.
  GpuMemoryRange frontbuffer_texture;
  // The gamma ramps the guest set (the backends apply one when presenting): 128 PWL entries of
  // red, green, blue reg::DC_LUT_PWL_DATA (base in bits 0-15, delta in 16-31; for 2_10_10_10
  // frontbuffers), and the 256-entry reg::DC_LUT_30_COLOR table (for 8_8_8_8 ones). Null when the
  // backend does not say.
  const uint32_t* gamma_ramp_pwl = nullptr;
  const uint32_t* gamma_ramp_table = nullptr;
};

// A frame an observer rendered itself, for the backend to present instead of its own frontbuffer.
// The observer renders on the backend's device and queue (IGraphicsSystem::provider()), and has
// submitted the work producing the texture before returning it.
struct GpuSwapSource {
  // D3D12: an ID3D12Resource* 2D texture (mip 0 is read) in a state compute shaders can read
  // (NON_PIXEL_SHADER_RESOURCE included).
  // Vulkan: the VkImage of a 2D texture, with `vulkan_view` a sampled view of its mip 0 (the
  // view's format and component mapping are the frame's; srv_format and srv_mapping are not
  // used) and `vulkan_layout` the VkImageLayout it is in and stays in. The backend makes the
  // observer's earlier writes to it visible itself (a barrier from all commands before it).
  void* resource = nullptr;
  uint32_t srv_format = 0;   // DXGI_FORMAT of the view
  uint32_t srv_mapping = 0;  // D3D12 Shader4ComponentMapping of the view
  uint32_t width = 0, height = 0;
  // xenos::TextureFormat of the guest frontbuffer: which gamma ramp the backend applies.
  uint32_t guest_format = 0;
  // The shape the frame is shown at (only the ratio matters), e.g. wider than the guest video
  // mode for an anamorphic ultrawide frame; 0 = the guest video mode's.
  uint32_t display_width = 0, display_height = 0;
  // HDR10 output: `resource` holds the final signal for an
  // HDR10 display - BT.2020 primaries, SMPTE ST 2084 (PQ) encoded, red in the lowest bits of
  // DXGI_FORMAT_R10G10B10A2_UNORM (srv_mapping is not applied) - in the state
  // NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE, and are copied as they are (no gamma ramp)
  // onto a swap chain in that format and colour space. false: SDR, the guest's frontbuffer through
  // its gamma ramp.
  bool hdr10 = false;
  // Frame generation (an app's present hook, rex::ui::d3d12::SetD3D12PresentHook): the same frame
  // without its HUD and menus - `resource`'s size, state and (hdr10) encoding, with a view format
  // and mapping of its own - or null. The backend refreshes it beside the frame (the same gamma
  // ramp), and the presenter paints it with the same effects when the hook asks for it.
  void* hudless_resource = nullptr;
  uint32_t hudless_srv_format = 0;
  uint32_t hudless_srv_mapping = 0;
  // The app's identity of the frame, which the present hook is given with its presents (0: none).
  uint64_t frame_id = 0;
  // Vulkan: `resource`'s view and layout (above), and its size in texels (Vulkan has no query;
  // D3D12 reads the resource's): `width` x `height` scaled to it at a resolution scale.
  uint64_t vulkan_view = 0;
  uint32_t vulkan_layout = 0;
  uint32_t vulkan_width = 0, vulkan_height = 0;
};

// Receives, in command-stream order, what a GPU plugin's command processor executes: for tools and
// for renderers that record a frame while another backend draws it (A/B comparison). Every call
// comes from the command processor thread and must not block it for long. An observer must stay
// alive until the graphics system is destroyed.
class IGpuObserver {
 public:
  virtual ~IGpuObserver() = default;

  // An indirect buffer starts / finishes executing. depth 1 = called from the primary ring buffer,
  // 2 = called from a depth-1 buffer, and so on.
  virtual void OnIndirectBufferBegin(uint32_t guest_physical_address, uint32_t dwords,
                                     uint32_t depth) {
    (void)guest_physical_address;
    (void)dwords;
    (void)depth;
  }
  virtual void OnIndirectBufferEnd(uint32_t depth) { (void)depth; }

  // A draw packet that passed predication, before the backend executes it.
  virtual void OnDraw(const GpuDrawInfo& draw) { (void)draw; }

  // Asked after OnDraw for every draw (resolves included): true when the observer rendered it
  // itself and made its guest-visible results available (a resolve's output in guest memory, as
  // readback_resolve would), so the backend skips it. For a native renderer presenting its own
  // frames; it answers the same for a whole frame, and false again once it can no longer render.
  virtual bool RendersDraws() { return false; }

  // PM4_VIZ_QUERY: begin or end viz query `id` (0-63). Between them, draws with PA_SC_VIZ_QUERY
  // enabled count towards it. The backends answer every query "visible".
  virtual void OnVizQuery(uint32_t id, bool end) {
    (void)id;
    (void)end;
  }

  // PM4_EVENT_WRITE_ZPD (D3D occlusion queries): the GPU writes its running sample counters
  // (xenos::xe_gpu_depth_sample_counts) to `sample_counts_address` once the work before the event
  // is done; D3D subtracts a query's begin counters from its end counters. `end`: D3D marked the
  // structure (0xFFFFFEED) as a query's end, and polls it until the counters replace the marks.
  // Returning true claims the event: the observer writes the counters (later, when it has
  // measured them) and the backend writes nothing - the backends' own answer is a fixed count.
  virtual bool OnOcclusionQuery(uint32_t sample_counts_address, bool end) {
    (void)sample_counts_address;
    (void)end;
    return false;
  }

  // The guest presented a frame (VdSwap).
  virtual void OnSwap(const GpuSwapInfo& swap) { (void)swap; }

  // Asked by backends that support it right after OnSwap, when presenting: an observer that fills
  // `source` and returns true supplies the frame shown (the first one does). The backend still
  // applies the guest's gamma ramp and its presentation settings.
  virtual bool GetSwapSource(GpuSwapSource& source) {
    (void)source;
    return false;
  }

  // The command processor is about to wait: `reason` kWaitRegMem - a WAIT_REG_MEM whose value is
  // not there yet (it sleeps until the guest writes it, e.g. a stream's wait for the vblank);
  // kRingEmpty - it has executed everything the guest has written so far. An observer that records
  // GPU work may hand what it holds to the GPU here, so that the GPU works while this thread waits
  // (the Xbox 360's GPU has executed every packet before a wait when it reaches it). Called on the
  // command processor's thread, once per wait, before it sleeps.
  enum class WaitReason : uint32_t { kWaitRegMem = 0, kRingEmpty = 1 };
  virtual void OnCommandProcessorWait(WaitReason reason) { (void)reason; }

  // Asked once, when the observer is added: whether its draws need
  // GpuDrawInfo::written_register_lines. The command processor then notes every register write
  // (a few instructions a write) for as long as it runs.
  virtual bool WantsWrittenRegisterLines() { return false; }
};

}  // namespace rex::system
