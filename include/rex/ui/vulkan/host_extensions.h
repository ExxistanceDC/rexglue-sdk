/**
 * @file        host_extensions.h
 * @brief       Extensions a host asks for on the instance and the device the Vulkan backend makes
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace rex {
namespace ui {
namespace vulkan {

// Extensions a host's own renderer that shares the GPU emulation device needs on the VkInstance and
// the VkDevice this backend makes, beyond what the backend enables for itself. Some must be enabled
// when the instance or the device is created: a vendor library's, for example (NVIDIA NGX, for DLSS
// on Vulkan, names its own through NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements and
// NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements, to be called before the instance and the
// device exist).
//
// Set by the host before the GPU backend starts. `instance` is asked once, right before
// vkCreateInstance; `device` right before vkCreateDevice of a GPU emulation device made with
// vulkan_enable_all_features. Either may be null. A name the implementation (or the physical device)
// does not offer is skipped; one the backend enables anyway is enabled once.
struct HostExtensions {
  std::vector<std::string> (*instance)() = nullptr;
  std::vector<std::string> (*device)(VkInstance instance, VkPhysicalDevice physical_device) = nullptr;
};

void SetHostExtensions(const HostExtensions& extensions);
const HostExtensions& GetHostExtensions();

}  // namespace vulkan
}  // namespace ui
}  // namespace rex
