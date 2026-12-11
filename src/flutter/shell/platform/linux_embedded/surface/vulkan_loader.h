// Optional Vulkan loader for the dual-renderer Wayland runner.
// Keep loader trampolines alive until every engine and GPU object is gone.
#ifndef FLUTTER_ELINUX_VULKAN_LOADER_H_
#define FLUTTER_ELINUX_VULKAN_LOADER_H_

#include <dlfcn.h>
#include <iostream>
#include <vulkan/vulkan.h>

namespace flutter {

#define SONY_VULKAN_ENTRY_POINTS(X) \
  X(vkAcquireNextImageKHR) \
  X(vkAllocateCommandBuffers) \
  X(vkBeginCommandBuffer) \
  X(vkCmdCopyBufferToImage) \
  X(vkCmdPipelineBarrier) \
  X(vkCmdResetQueryPool) \
  X(vkCmdWriteTimestamp) \
  X(vkCreateCommandPool) \
  X(vkCreateDevice) \
  X(vkCreateFence) \
  X(vkCreateImage) \
  X(vkCreateImageView) \
  X(vkCreateInstance) \
  X(vkCreateQueryPool) \
  X(vkCreateSemaphore) \
  X(vkCreateSwapchainKHR) \
  X(vkCreateWaylandSurfaceKHR) \
  X(vkDestroyCommandPool) \
  X(vkDestroyDevice) \
  X(vkDestroyFence) \
  X(vkDestroyImageView) \
  X(vkDestroyInstance) \
  X(vkDestroyQueryPool) \
  X(vkDestroySemaphore) \
  X(vkDestroySurfaceKHR) \
  X(vkDestroySwapchainKHR) \
  X(vkDeviceWaitIdle) \
  X(vkEndCommandBuffer) \
  X(vkEnumerateDeviceExtensionProperties) \
  X(vkEnumerateInstanceExtensionProperties) \
  X(vkEnumerateInstanceLayerProperties) \
  X(vkEnumerateInstanceVersion) \
  X(vkEnumeratePhysicalDevices) \
  X(vkFreeCommandBuffers) \
  X(vkGetDeviceProcAddr) \
  X(vkGetDeviceQueue) \
  X(vkGetFenceStatus) \
  X(vkGetInstanceProcAddr) \
  X(vkGetPhysicalDeviceFeatures2) \
  X(vkGetPhysicalDeviceFormatProperties) \
  X(vkGetPhysicalDeviceProperties) \
  X(vkGetPhysicalDeviceQueueFamilyProperties) \
  X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
  X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
  X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
  X(vkGetPhysicalDeviceSurfaceSupportKHR) \
  X(vkGetQueryPoolResults) \
  X(vkGetSwapchainImagesKHR) \
  X(vkQueueBindSparse) \
  X(vkQueuePresentKHR) \
  X(vkQueueSubmit) \
  X(vkQueueSubmit2) \
  X(vkQueueWaitIdle) \
  X(vkResetCommandBuffer) \
  X(vkResetFences) \
  X(vkWaitForFences) \
  X(vkWaitSemaphores)

// These namespace-local pointers shadow the global loader declarations in
// the existing Vulkan implementation without changing the rendering code.
#define SONY_DECLARE_VK(name) inline PFN_##name name = nullptr;
SONY_VULKAN_ENTRY_POINTS(SONY_DECLARE_VK)
#undef SONY_DECLARE_VK

inline bool LoadVulkanLoader() {
  static const bool loaded = [] {
    void* library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
      std::cerr << "Vulkan loader unavailable: " << dlerror() << '\n';
      return false;
    }
    bool valid = true;
#define SONY_LOAD_VK(name) \
    name = reinterpret_cast<PFN_##name>(dlsym(library, #name)); \
    if (!name) { \
      std::cerr << "Missing Vulkan loader symbol: " #name "\n"; \
      valid = false; \
    }
    SONY_VULKAN_ENTRY_POINTS(SONY_LOAD_VK)
#undef SONY_LOAD_VK
    if (!valid) {
#define SONY_CLEAR_VK(name) name = nullptr;
      SONY_VULKAN_ENTRY_POINTS(SONY_CLEAR_VK)
#undef SONY_CLEAR_VK
      dlclose(library);
    }
    // Retain a successful dlopen reference for the process lifetime.
    return valid;
  }();
  return loaded;
}

#undef SONY_VULKAN_ENTRY_POINTS
}  // namespace flutter
#endif
