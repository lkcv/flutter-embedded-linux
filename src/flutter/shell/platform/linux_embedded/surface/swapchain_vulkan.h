#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_SWAPCHAIN_VULKAN_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_SWAPCHAIN_VULKAN_H_

#include "context_vulkan.h"
#include "present_budget.h"

#include <array>

namespace flutter {

// Owns the WSI images (through VkSwapchainKHR), but not submission resources.
// The caller must drain outstanding rendering/presentation before destruction.
class SwapchainVulkan {
 public:
  explicit SwapchainVulkan(ContextVulkan& context) : context_(context) {}
  ~SwapchainVulkan();
  SwapchainVulkan(const SwapchainVulkan&) = delete;
  SwapchainVulkan& operator=(const SwapchainVulkan&) = delete;

  bool Initialize(uint32_t width, uint32_t height,
                  VkSwapchainKHR old_swapchain = VK_NULL_HANDLE,
                  bool* deferred = nullptr);
  VkSwapchainKHR handle() const { return swapchain_; }
  VkExtent2D extent() const { return extent_; }
  VkFormat format() const { return format_; }
  const std::vector<VkImage>& images() const { return images_; }
  void ReadPresentTiming() const;
  bool HasPendingPresentBudget() const;
  VkResult WaitForPresentBudget(uint64_t frame, uint64_t timeout_ns);
  void NotePresentAccepted(uint64_t id);
#if defined(VK_KHR_present_id2)
  void AppendPresentId(VkPresentInfoKHR& present, uint64_t trace_frame,
                       uint64_t& present_id, VkPresentId2KHR& id);
#endif
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
  // Caller owns these pNext structs until vkQueuePresentKHR returns.
  void AppendPresentTiming(VkPresentInfoKHR& present, uint64_t frame,
                           VkPresentTimingInfoEXT& timing,
                           VkPresentTimingsInfoEXT& timings);
#endif

 private:
  ContextVulkan& context_;
  VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
  VkExtent2D extent_{};
  VkFormat format_ = VK_FORMAT_UNDEFINED;
  std::vector<VkImage> images_;
#if defined(VK_KHR_present_id2)
  uint64_t present_sequence_ = 0;
#endif
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  PFN_vkWaitForPresent2KHR wait_for_present_ = nullptr;
  PresentBudget present_budget_;
#endif
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
  static constexpr uint32_t kTimingQueueSize = 64;
  PFN_vkSetSwapchainPresentTimingQueueSizeEXT set_timing_queue_ = nullptr;
  PFN_vkGetPastPresentationTimingEXT get_past_timing_ = nullptr;
  PFN_vkGetSwapchainTimeDomainPropertiesEXT get_time_domains_ = nullptr;
  PFN_vkGetSwapchainTimingPropertiesEXT get_timing_properties_ = nullptr;
  VkPresentStageFlagsEXT timing_stages_ = 0;
  mutable uint32_t pending_timing_ = 0;
  mutable bool timing_domain_ready_ = false;
  mutable uint64_t timing_domain_id_ = 0;
  mutable uint64_t time_domains_counter_ = 0;
  mutable uint64_t timing_properties_counter_ = UINT64_MAX;
  mutable bool timing_properties_ready_ = false;
  mutable bool timing_failed_ = false;
  // Calibration and pending-report bookkeeping are local to this generation.
  uint64_t timing_generation_ = 0;
  PFN_vkGetCalibratedTimestampsKHR calibrate_present_ = nullptr;
  mutable VkTimeDomainKHR timing_domain_ = VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
  mutable uint64_t last_calibration_ns_ = 0;
  mutable uint64_t last_refresh_ns_ = 0;
  mutable std::array<uint64_t, kTimingQueueSize> pending_ids_{};
  void InitializePresentCalibration();
  void CalibratePresentStages(uint64_t now) const;
  void RefreshTimingDomain() const;
#endif
};

}  // namespace flutter
#endif
