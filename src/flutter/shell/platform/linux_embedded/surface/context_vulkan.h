#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_CONTEXT_VULKAN_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_CONTEXT_VULKAN_H_

#include <wayland-client.h>
#include <vulkan/vulkan.h>
#ifdef SONY_OPTIONAL_VULKAN_LOADER
#include "vulkan_loader.h"
#endif
#include <mutex>
#include <string>
#include <vector>

namespace flutter {

// Owns a Vulkan instance, Wayland surface and logical device. The Wayland
// display and surface are borrowed and must outlive this context. Destroy all
// swapchains, Flutter engine resources and plugin resources before this context.
class ContextVulkan {
 public:
  ContextVulkan() = default;
  ~ContextVulkan();
  ContextVulkan(const ContextVulkan&) = delete;
  ContextVulkan& operator=(const ContextVulkan&) = delete;

  // A single graphics/compute/present queue is deliberate: the Flutter Vulkan
  // embedder uses its supplied queue for graphics, compute and transfer.
  // gpu_filter is an optional case-sensitive substring of the device name.
  bool Initialize(wl_display* display, wl_surface* surface,
                  const std::string& gpu_filter, bool validation,
                  bool request_present_fences = false);

  VkInstance instance() const { return instance_; }
  VkSurfaceKHR surface() const { return surface_; }
  VkPhysicalDevice physical_device() const { return physical_device_; }
  VkDevice device() const { return device_; }
  VkQueue queue() const { return queue_; }
  uint32_t queue_family() const { return queue_family_; }
  const VkPhysicalDeviceProperties& properties() const { return properties_; }
  const std::vector<const char*>& instance_extensions() const {
    return instance_extensions_;
  }
  const std::vector<const char*>& device_extensions() const {
    return device_extensions_;
  }
  const VkPhysicalDeviceFeatures2& enabled_features() const {
    return enabled_features_;
  }
  std::mutex& queue_mutex() { return queue_mutex_; }
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  bool present_wait2() const { return present_wait2_.presentWait2 == VK_TRUE; }
#endif
#if defined(VK_KHR_present_id2)
  bool present_id2() const { return present_id2_.presentId2 == VK_TRUE; }
#endif
  bool present_fences() const { return maintenance1_.swapchainMaintenance1 == VK_TRUE; }

 private:
  void Reset();
  VkInstance instance_ = VK_NULL_HANDLE;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  uint32_t queue_family_ = UINT32_MAX;
  VkPhysicalDeviceProperties properties_{};
  VkDebugUtilsMessengerEXT debug_messenger_ = VK_NULL_HANDLE;
  std::vector<const char*> instance_extensions_;
  std::vector<const char*> device_extensions_;
  VkPhysicalDeviceFeatures2 enabled_features_{};
  VkPhysicalDeviceVulkan11Features features11_{};
  VkPhysicalDeviceVulkan12Features features12_{};
  VkPhysicalDeviceVulkan13Features features13_{};
  VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance1_{};
#if defined(VK_KHR_present_id2)
  VkPhysicalDevicePresentId2FeaturesKHR present_id2_{};
#endif
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
  VkPhysicalDevicePresentTimingFeaturesEXT present_timing_{};
#endif
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  VkPhysicalDevicePresentWait2FeaturesKHR present_wait2_{};
#endif
  std::mutex queue_mutex_;
};

}  // namespace flutter
#endif
