/**
 * @file        present_hook.h
 * @brief       A host's layer over the Vulkan presenter's swapchain: low-latency markers
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <mutex>

#include <rex/ui/vulkan/api.h>

namespace rex {
namespace ui {
namespace vulkan {

class VulkanDevice;

// A host's layer over the Vulkan presenter's swapchain, for NVIDIA's low latency mode
// (VK_NV_low_latency2: the driver's sleep before each frame's work, and the frame's latency
// markers). Set before the GPU backend starts (SetVulkanPresentHook): the device is made with the
// extension where the hook asks for it, the swapchain is made with the low latency mode where the
// hook wants it now (asked again at every paint: a change makes the swapchain again), and the
// hook is told about each swapchain and sees every present. Calls come from the thread that
// reconnects or paints at the time (the UI thread or the guest output thread, never two at once).
class VulkanPresentHook {
 public:
  virtual ~VulkanPresentHook() = default;
  // Asked once, before vkCreateDevice of a GPU emulation device made with
  // vulkan_enable_all_features: VK_NV_low_latency2 and VK_KHR_present_id (with its presentId
  // feature) are enabled where the device offers both (VulkanDevice::low_latency_nv).
  virtual bool WantsLowLatencyNv() { return false; }
  // Asked once, likewise: VK_KHR_present_wait and VK_KHR_present_id (with their presentWait and
  // presentId features) are enabled where the device offers both (VulkanDevice::present_wait), and
  // every present then has an ID, so the hook can wait for presents to be shown
  // (vkWaitForPresentKHR, from a thread of its own, on the swapchain until SwapchainRetiring).
  virtual bool WantsPresentWait() { return false; }
  // Whether the swapchain should be made with VkSwapchainLatencyCreateInfoNV::latencyModeEnable
  // (only where the device has the extension). Asked at every paint.
  virtual bool LowLatencySwapchain() { return false; }
  // After a swapchain was made (`low_latency`: with the low latency mode).
  virtual void SwapchainCreated(const VulkanDevice& device, VkSwapchainKHR swapchain,
                                bool low_latency) {
    (void)device, (void)swapchain, (void)low_latency;
  }
  // The presenter stops using a swapchain: right before it is retired (a new one is made from it)
  // or destroyed. The hook's own calls on it end here.
  virtual void SwapchainRetiring(VkSwapchainKHR swapchain) { (void)swapchain; }
  // A mutex the presenter holds around its vkAcquireNextImageKHR and vkQueuePresentKHR on a low
  // latency swapchain, so that the hook's calls that need the swapchain externally synchronized
  // (vkLatencySleepNV, vkGetLatencyTimingsNV) can be made from other threads under it. Null: none.
  virtual std::mutex* SwapchainMutex() { return nullptr; }
  struct Present {
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    bool low_latency = false;  // the swapchain was made with the low latency mode
    // The present's VkPresentIdKHR (on a low latency swapchain, or any with present waits; 0 none):
    // the presenter's own count, from 1 for each swapchain.
    uint64_t present_id = 0;
    // The guest output painted: its identity (GpuSwapSource::frame_id; 0 none), and whether this
    // is its first present.
    uint64_t frame_id = 0;
    bool new_frame = false;
    bool ui_drawers = false;  // the UI drawers were drawn over it (a UI thread paint)
  };
  // Around vkQueuePresentKHR.
  virtual void BeforePresent(const Present& present) { (void)present; }
  virtual void AfterPresent(const Present& present, VkResult result) { (void)present, (void)result; }
};

// The hook (null: none). Set before the GPU backend starts.
void SetVulkanPresentHook(VulkanPresentHook* hook);
VulkanPresentHook* GetVulkanPresentHook();

}  // namespace vulkan
}  // namespace ui
}  // namespace rex
