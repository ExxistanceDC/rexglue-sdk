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

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <utility>

#include <rex/math.h>
#include <rex/ui/d3d12/d3d12_provider.h>
#include <rex/ui/d3d12/d3d12_submission_tracker.h>
#include <rex/ui/presenter.h>
#include <rex/ui/surface.h>

namespace rex::ui::d3d12 {

class D3D12UIDrawContext final : public UIDrawContext {
 public:
  D3D12UIDrawContext(Presenter& presenter, uint32_t render_target_width,
                     uint32_t render_target_height, ID3D12GraphicsCommandList* command_list,
                     UINT64 submission_index_current, UINT64 submission_index_completed,
                     bool hdr10 = false, float hdr10_white_nits = 203.0f)
      : UIDrawContext(presenter, render_target_width, render_target_height),
        command_list_(command_list),
        submission_index_current_(submission_index_current),
        submission_index_completed_(submission_index_completed),
        hdr10_(hdr10),
        hdr10_white_nits_(hdr10_white_nits) {}

  ID3D12GraphicsCommandList* command_list() const { return command_list_.Get(); }
  UINT64 submission_index_current() const { return submission_index_current_; }
  UINT64 submission_index_completed() const { return submission_index_completed_; }
  // The render target is an HDR10 swap chain buffer (D3D12Presenter::kSwapChainFormatHdr10, PQ):
  // UI colours are drawn at hdr10_white_nits.
  bool hdr10() const { return hdr10_; }
  float hdr10_white_nits() const { return hdr10_white_nits_; }

 private:
  Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list_;
  UINT64 submission_index_current_;
  UINT64 submission_index_completed_;
  bool hdr10_;
  float hdr10_white_nits_;
};

// An app's layer over the presenter's swap chain - frame generation and latency markers (NVIDIA
// Streamline in FM4ever). Set before the presenter connects to a surface (SetD3D12PresentHook): it
// may create the swap chain itself (a proxy the presenter then uses as the swap chain), is told
// around the swap chain's changes, and sees every present with what was painted for it. Calls come
// from the thread that reconnects or paints at the time (the UI thread or the guest output thread,
// never two at once).
class D3D12PresentHook {
 public:
  virtual ~D3D12PresentHook() = default;
  // The swap chain for `hwnd` on `queue`: S_OK with *out set, an error, or S_FALSE - the presenter
  // creates a plain one.
  virtual HRESULT CreateSwapChainForHwnd(IDXGIFactory2* factory, ID3D12CommandQueue* queue,
                                         HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& desc,
                                         IDXGISwapChain1** out) {
    (void)factory, (void)queue, (void)hwnd, (void)desc, (void)out;
    return S_FALSE;
  }
  // Before the swap chain's buffers are resized (or change format), or the swap chain is released.
  virtual void BeforeSwapChainChange(bool released) { (void)released; }
  // After the swap chain was created or resized (its buffers and colour space set).
  virtual void AfterSwapChainChange(IDXGISwapChain3* swap_chain, uint32_t width, uint32_t height,
                                    DXGI_FORMAT format, bool hdr10) {
    (void)swap_chain, (void)width, (void)height, (void)format, (void)hdr10;
  }
  // Whether this paint should also paint the frame's HUD-less copy (when its refresher wrote one,
  // GpuSwapSource::hudless_resource) with the same effects into a texture of the back buffer's size
  // and format (Present::hudless). Asked by the refresher too (whether to keep the copy).
  virtual bool WantsHudless() { return false; }
  // The HUD-less copy's state from Present::hudless on.
  static constexpr D3D12_RESOURCE_STATES kHudlessState =
      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
  struct Present {
    IDXGISwapChain3* swap_chain = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Resource* back_buffer = nullptr;  // in D3D12_RESOURCE_STATE_PRESENT
    ID3D12Resource* hudless = nullptr;      // painted this paint (kHudlessState), else null
    uint32_t width = 0, height = 0;         // the swap chain's
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool hdr10 = false;
    // Where the guest output was painted in the back buffer: x, y, width, height (letterbox bars
    // outside it; all 0 without guest output).
    int32_t output_rect[4] = {};
    // The guest output painted: its identity (GpuSwapSource::frame_id; 0 none), and whether this is
    // its first present.
    uint64_t frame_id = 0;
    bool new_frame = false;
    bool ui_drawers = false;  // the UI drawers were drawn over it (a UI thread paint)
    // What Present is called with; the hook may change them.
    UINT sync_interval = 0;
    UINT flags = 0;
  };
  virtual void BeforePresent(Present& present) { (void)present; }
  virtual void AfterPresent(const Present& present, HRESULT result) { (void)present, (void)result; }
  // The presenter is gone (its swap chain released).
  virtual void PresenterDestroyed() {}
};
// The hook (null: none). Any thread; takes effect at the next swap chain creation and paint.
void SetD3D12PresentHook(D3D12PresentHook* hook);
D3D12PresentHook* GetD3D12PresentHook();
// The swap chain is created anew at the next paint (the hook's frame generation was turned on or
// off: NVIDIA's guide asks for a new swap chain). Any thread.
void RequestD3D12SwapChainRecreation();

class D3D12Presenter final : public Presenter {
 public:
  static constexpr DXGI_FORMAT kGuestOutputFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
  static constexpr D3D12_RESOURCE_STATES kGuestOutputInternalState =
      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

  static constexpr DXGI_FORMAT kGuestOutputIntermediateFormat = DXGI_FORMAT_R10G10B10A2_UNORM;

  // The format used internally by Windows composition.
  static constexpr DXGI_FORMAT kSwapChainFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
  // HDR10 output (Presenter::SetGuestOutputHdr10FromRefresher): the guest output holds the PQ
  // signal in its own 10-bit format, painted onto a swap chain of this format in this colour space.
  static constexpr DXGI_FORMAT kSwapChainFormatHdr10 = DXGI_FORMAT_R10G10B10A2_UNORM;
  static constexpr DXGI_COLOR_SPACE_TYPE kSwapChainColorSpaceHdr10 =
      DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

  // The callback must use the main direct queue of the provider.
  class D3D12GuestOutputRefreshContext final : public GuestOutputRefreshContext {
   public:
    D3D12GuestOutputRefreshContext(bool& is_8bpc_out_ref, ID3D12Resource* resource,
                                   ID3D12Resource* hudless_resource = nullptr)
        : GuestOutputRefreshContext(is_8bpc_out_ref),
          resource_(resource),
          hudless_resource_(hudless_resource) {}

    // kGuestOutputFormat, supports UAV. The initial state in the callback is
    // kGuestOutputInternalState, and the callback must also transition it back
    // to kGuestOutputInternalState before finishing.
    ID3D12Resource* resource_uav_capable() const { return resource_.Get(); }
    // While the present hook wants HUD-less copies (D3D12PresentHook::WantsHudless): where the
    // refresher writes the frame's, as resource_uav_capable (then
    // SetGuestOutputFrameFromRefresher); else null.
    ID3D12Resource* hudless_resource_uav_capable() const { return hudless_resource_.Get(); }

   private:
    Microsoft::WRL::ComPtr<ID3D12Resource> resource_;
    Microsoft::WRL::ComPtr<ID3D12Resource> hudless_resource_;
  };

  static std::unique_ptr<D3D12Presenter> Create(HostGpuLossCallback host_gpu_loss_callback,
                                                const D3D12Provider& provider) {
    auto presenter =
        std::unique_ptr<D3D12Presenter>(new D3D12Presenter(host_gpu_loss_callback, provider));
    if (!presenter->InitializeSurfaceIndependent()) {
      return nullptr;
    }
    return presenter;
  }

  ~D3D12Presenter();

  const D3D12Provider& provider() const { return provider_; }

  Surface::TypeFlags GetSupportedSurfaceTypes() const override;

  bool CaptureGuestOutput(RawImage& image_out) override;

  void AwaitUISubmissionCompletionFromUIThread(UINT64 submission_index) {
    ui_submission_tracker_.AwaitSubmissionCompletion(submission_index);
  }

 protected:
  SurfacePaintConnectResult ConnectOrReconnectPaintingToSurfaceFromUIThread(
      Surface& new_surface, uint32_t new_surface_width, uint32_t new_surface_height,
      bool was_paintable, bool& is_vsync_implicit_out) override;
  void DisconnectPaintingFromSurfaceFromUIThreadImpl() override;

  bool RefreshGuestOutputImpl(uint32_t mailbox_index, uint32_t frontbuffer_width,
                              uint32_t frontbuffer_height,
                              std::function<bool(GuestOutputRefreshContext& context)> refresher,
                              bool& is_8bpc_out) override;

  PaintResult PaintAndPresentImpl(bool execute_ui_drawers) override;

 private:
  struct GuestOutputPaintRectangleConstants {
    union {
      struct {
        float x;
        float y;
      };
      float offset[2];
    };
    union {
      struct {
        float width;
        float height;
      };
      float size[2];
    };
  };

  enum class GuestOutputPaintRootParameter : UINT {
    kSource,
    kRectangle,
    kEffectConstants,

    kCount,
  };

  enum GuestOutputPaintRootSignatureIndex : size_t {
    kGuestOutputPaintRootSignatureIndexBilinear,
#if defined(REX_HAS_FIDELITYFX_SDK)
    kGuestOutputPaintRootSignatureIndexCasSharpen,
    kGuestOutputPaintRootSignatureIndexCasResample,
    kGuestOutputPaintRootSignatureIndexFsrEasu,
    kGuestOutputPaintRootSignatureIndexFsrRcas,
#endif

    kGuestOutputPaintRootSignatureCount,
  };

  static constexpr GuestOutputPaintRootSignatureIndex GetGuestOutputPaintRootSignatureIndex(
      GuestOutputPaintEffect effect) {
    switch (effect) {
      case GuestOutputPaintEffect::kBilinear:
      case GuestOutputPaintEffect::kBilinearDither:
        return kGuestOutputPaintRootSignatureIndexBilinear;
#if defined(REX_HAS_FIDELITYFX_SDK)
      case GuestOutputPaintEffect::kCasSharpen:
      case GuestOutputPaintEffect::kCasSharpenDither:
        return kGuestOutputPaintRootSignatureIndexCasSharpen;
      case GuestOutputPaintEffect::kCasResample:
      case GuestOutputPaintEffect::kCasResampleDither:
        return kGuestOutputPaintRootSignatureIndexCasResample;
      case GuestOutputPaintEffect::kFsrEasu:
        return kGuestOutputPaintRootSignatureIndexFsrEasu;
      case GuestOutputPaintEffect::kFsrRcas:
      case GuestOutputPaintEffect::kFsrRcasDither:
        return kGuestOutputPaintRootSignatureIndexFsrRcas;
#endif
      default:
        assert_unhandled_case(effect);
        return kGuestOutputPaintRootSignatureCount;
    }
  }

  struct PaintContext {
    explicit PaintContext() = default;
    PaintContext(const PaintContext& paint_context) = delete;
    PaintContext& operator=(const PaintContext& paint_context) = delete;

    static constexpr uint32_t kSwapChainBufferCount = 3;

    enum RTVIndex : UINT {
      // Swap chain buffers - updated when creating the swap chain
      // (connection-specific).
      kRTVIndexSwapChainBuffer0,

      // The present hook's HUD-less copy (hudless_texture; made with it).
      kRTVIndexHudless = kRTVIndexSwapChainBuffer0 + kSwapChainBufferCount,

      // Intermediate textures - the last usage is
      // guest_output_intermediate_texture_paint_last_usage_.
      kRTVIndexGuestOutputIntermediate0,

      kRTVCount = kRTVIndexGuestOutputIntermediate0 + kGuestOutputMailboxSize - 1,
    };

    enum ViewIndex : UINT {
      // Guest output textures - indices are the same as in
      // guest_output_resource_paint_refs, and the last usage is tied to them.
      kViewIndexGuestOutput0Srv,

      // Intermediate textures - the last usage is
      // guest_output_intermediate_texture_paint_last_usage_.
      kViewIndexGuestOutputIntermediate0Srv = kViewIndexGuestOutput0Srv + kGuestOutputMailboxSize,

      // The HUD-less guest output (the present hook's), one per command allocator: the paint
      // that last used one has completed when its allocator is reused.
      kViewIndexHudless0Srv =
          kViewIndexGuestOutputIntermediate0Srv + kMaxGuestOutputPaintEffects - 1,

      kViewCount = kViewIndexHudless0Srv + kSwapChainBufferCount,
    };

    void AwaitSwapChainUsageCompletion() {
      // Presentation engine usage.
      present_submission_tracker.AwaitAllSubmissionsCompletion();
      // Paint (render target) usage. While the presentation fence is signaled
      // on the same queue, and presentation happens after painting, awaiting
      // anyway for safety just to make less assumptions in the architecture.
      paint_submission_tracker.AwaitAllSubmissionsCompletion();
    }

    void DestroySwapChain();

    // Connection-independent.

    // Signaled before presenting.
    D3D12SubmissionTracker paint_submission_tracker;
    // Signaled after presenting.
    D3D12SubmissionTracker present_submission_tracker;

    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kSwapChainBufferCount>
        command_allocators;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list;

    // Descriptor heaps for views of the current resources related to the guest
    // output and to painting, updated either during painting or during
    // connection lifetime management if outdated after awaiting usage
    // completion.
    // RTV heap.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap;
    // Shader-visible CBV/SRV/UAV heap.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> view_heap;

    // Refreshed and cleaned up during guest output painting. The first is the
    // paint submission index in which the guest output texture (and its
    // descriptors) was last used, the second is the reference to the texture,
    // which may be null. The indices are not mailbox indices here, rather, if
    // the reference is not in this array yet, the most outdated reference, if
    // needed, is replaced with the new one, awaiting the completion of the last
    // paint usage.
    std::array<std::pair<UINT64, Microsoft::WRL::ComPtr<ID3D12Resource>>, kGuestOutputMailboxSize>
        guest_output_resource_paint_refs;

    // Current intermediate textures for guest output painting, refreshed when
    // painting guest output. While not in use, they are in
    // D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE.
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kMaxGuestOutputPaintEffects - 1>
        guest_output_intermediate_textures;
    UINT64 guest_output_intermediate_texture_last_usage = 0;

    // The present hook's HUD-less copy: the guest outputs it is painted from, by mailbox index (and
    // the paint submission that last read each), and the texture painted (the swap chain's size and
    // format; in D3D12PresentHook::kHudlessState while not painted).
    std::array<std::pair<UINT64, Microsoft::WRL::ComPtr<ID3D12Resource>>, kGuestOutputMailboxSize>
        hudless_source_refs;
    Microsoft::WRL::ComPtr<ID3D12Resource> hudless_texture;
    // The guest output image last presented (D3D12PresentHook::Present::new_frame).
    uint64_t last_presented_frame_id = 0;
    uint32_t last_presented_mailbox = UINT32_MAX;

    // Connection-specific.

    uint32_t swap_chain_width = 0;
    uint32_t swap_chain_height = 0;
    bool swap_chain_allows_tearing = false;
    // kSwapChainFormatHdr10 in kSwapChainColorSpaceHdr10, else kSwapChainFormat (sRGB).
    bool swap_chain_hdr10 = false;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swap_chain;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kSwapChainBufferCount> swap_chain_buffers;
  };

  explicit D3D12Presenter(HostGpuLossCallback host_gpu_loss_callback, const D3D12Provider& provider)
      : Presenter(host_gpu_loss_callback), provider_(provider) {}

  bool dxgi_supports_tearing() const { return dxgi_supports_tearing_; }

  bool InitializeSurfaceIndependent();

#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
  bool EnsureTemporalUpscalerContext(uint32_t render_width, uint32_t render_height,
                                     uint32_t output_width, uint32_t output_height);
  bool DispatchTemporalUpscaler(ID3D12GraphicsCommandList* command_list,
                                ID3D12Resource* input_resource, uint32_t input_width,
                                uint32_t input_height, ID3D12Resource* output_resource,
                                uint32_t output_width, uint32_t output_height,
                                const GuestOutputPaintConfig& config);
  void DestroyTemporalUpscalerContext();
#endif

  const D3D12Provider& provider_;

  // Whether DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING is supported by DXGI (depends in
  // particular on the Windows 10 version and hardware support), primarily for
  // variable refresh rate support.
  bool dxgi_supports_tearing_ = false;

  // Static objects for guest output presentation, used only when painting the
  // main target (can be destroyed only after awaiting main target usage
  // completion).
  std::array<Microsoft::WRL::ComPtr<ID3D12RootSignature>, kGuestOutputPaintRootSignatureCount>
      guest_output_paint_root_signatures_;
  std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, size_t(GuestOutputPaintEffect::kCount)>
      guest_output_paint_intermediate_pipelines_;
  std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, size_t(GuestOutputPaintEffect::kCount)>
      guest_output_paint_final_pipelines_;
  // The same writing to an HDR10 swap chain (kSwapChainFormatHdr10).
  std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, size_t(GuestOutputPaintEffect::kCount)>
      guest_output_paint_final_pipelines_hdr10_;
  // The swap chain in the colour space of `hdr10` (false if it cannot present in it).
  bool SetSwapChainColorSpace(bool hdr10);
  // A swap chain refused the HDR10 colour space (the display is SDR after all): HDR10 guest
  // output is painted onto an SDR swap chain for a few seconds before it is tried again. Any
  // thread.
  std::atomic<int64_t> hdr10_failed_at_{0};  // steady_clock ticks, 0: never
  void NoteHdr10Failure() {
    hdr10_failed_at_.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                           std::memory_order_relaxed);
  }
  bool Hdr10RecentlyFailed() const {
    const int64_t at = hdr10_failed_at_.load(std::memory_order_relaxed);
    return at && std::chrono::steady_clock::now().time_since_epoch() -
                         std::chrono::steady_clock::duration(at) <
                     std::chrono::seconds(5);
  }

  // The first is the refresher submission tracker fence value at which the
  // guest output texture was last refreshed, the second is the reference to the
  // texture, which may be null. The indices are the mailbox indices.
  std::array<std::pair<UINT64, Microsoft::WRL::ComPtr<ID3D12Resource>>, kGuestOutputMailboxSize>
      guest_output_resources_;
  // Their HUD-less copies (the present hook's, D3D12PresentHook::WantsHudless), made with them;
  // refreshed with them, under the same submission tracker.
  std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kGuestOutputMailboxSize>
      guest_output_hudless_resources_;

  // Where a paint's final effect goes (PaintAndPresentImpl): the back buffer, or the present
  // hook's HUD-less copy - its state between paints, and the paint's progress on it.
  struct FinalTarget {
    ID3D12Resource* resource;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_RESOURCE_STATES idle_state;
    bool acquired = false;
    bool bound = false;
    bool clear_needed = true;
  };
  // RequestD3D12SwapChainRecreation seen by a paint: the reconnection makes a new swap chain.
  bool swap_chain_recreation_pending_ = false;
  // The guest output resources are protected by two submission trackers - the
  // refresher ones (for writing to them via the guest_output_resources_
  // references) and the paint one (for presenting it via the
  // paint_context_.guest_output_resource_paint_refs references taken from
  // guest_output_resources_).
  D3D12SubmissionTracker guest_output_resource_refresher_submission_tracker_;

  // UI submission tracker with the submission index that can be given to UI
  // drawers (accessible from the UI thread only, at any time).
  D3D12SubmissionTracker ui_submission_tracker_;

  // Accessible only by painting and by surface connection lifetime management
  // (ConnectOrReconnectPaintingToSurfaceFromUIThread,
  // DisconnectPaintingFromSurfaceFromUIThreadImpl) by the thread doing it, as
  // well as by presenter initialization and shutdown.
  PaintContext paint_context_;

#if defined(REX_HAS_FIDELITYFX_RUNTIME) && REX_HAS_FIDELITYFX_RUNTIME
  void* temporal_upscaler_context_ = nullptr;
  uint32_t temporal_upscaler_max_render_width_ = 0;
  uint32_t temporal_upscaler_max_render_height_ = 0;
  uint32_t temporal_upscaler_max_output_width_ = 0;
  uint32_t temporal_upscaler_max_output_height_ = 0;
  bool temporal_upscaler_provider_logged_ = false;
#endif
};

}  // namespace rex::ui::d3d12
