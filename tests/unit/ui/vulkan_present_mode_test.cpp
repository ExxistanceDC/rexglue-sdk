// The Vulkan presenter's present mode (VulkanPresenter::ChoosePresentMode). With the present vsync
// setting on, MAILBOX where the surface offers it: a waiting frame is replaced, not queued behind,
// so a present never waits for the display (FIFO's full queue held the queue the guest's GPU work
// is submitted to). FIFO where it is not offered. Never a tearing mode with vsync on.

#include <vector>

#include <catch2/catch_test_macros.hpp>

#if REX_HAS_VULKAN

#include <rex/ui/vulkan/presenter.h>

using rex::ui::vulkan::VulkanPresenter;

TEST_CASE("Vulkan present mode: vsync on takes MAILBOX where offered", "[ui][vulkan]") {
  CHECK(VulkanPresenter::ChoosePresentMode(
            true, {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR,
                   VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR}) ==
        VK_PRESENT_MODE_MAILBOX_KHR);
  CHECK(VulkanPresenter::ChoosePresentMode(
            true, {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR}) ==
        VK_PRESENT_MODE_MAILBOX_KHR);
}

TEST_CASE("Vulkan present mode: vsync on falls back to FIFO, never a tearing mode",
          "[ui][vulkan]") {
  CHECK(VulkanPresenter::ChoosePresentMode(
            true, {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR,
                   VK_PRESENT_MODE_FIFO_RELAXED_KHR}) == VK_PRESENT_MODE_FIFO_KHR);
  CHECK(VulkanPresenter::ChoosePresentMode(true, {VK_PRESENT_MODE_FIFO_KHR}) ==
        VK_PRESENT_MODE_FIFO_KHR);
  // The surface's modes unknown (the query failed).
  CHECK(VulkanPresenter::ChoosePresentMode(true, {}) == VK_PRESENT_MODE_FIFO_KHR);
}

TEST_CASE("Vulkan present mode: vsync off keeps its order", "[ui][vulkan]") {
  const std::vector<VkPresentModeKHR> all = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR,
                                             VK_PRESENT_MODE_IMMEDIATE_KHR,
                                             VK_PRESENT_MODE_FIFO_RELAXED_KHR};
  CHECK(VulkanPresenter::ChoosePresentMode(false, all) == VK_PRESENT_MODE_IMMEDIATE_KHR);
  CHECK(VulkanPresenter::ChoosePresentMode(
            false, {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR,
                    VK_PRESENT_MODE_FIFO_RELAXED_KHR}) == VK_PRESENT_MODE_MAILBOX_KHR);
  CHECK(VulkanPresenter::ChoosePresentMode(
            false, {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR}) ==
        VK_PRESENT_MODE_FIFO_RELAXED_KHR);
  CHECK(VulkanPresenter::ChoosePresentMode(false, {}) == VK_PRESENT_MODE_FIFO_KHR);
}

#endif  // REX_HAS_VULKAN
