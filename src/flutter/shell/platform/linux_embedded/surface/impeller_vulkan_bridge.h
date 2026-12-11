#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_IMPELLER_VULKAN_BRIDGE_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_IMPELLER_VULKAN_BRIDGE_H_

#include "swapchain_vulkan.h"
#include "flutter/shell/platform/embedder/embedder.h"

#include <array>
#include <atomic>
#include <memory>

namespace flutter {

// WSI adapter for the pinned Impeller embedder ABI.
// The engine and all of its GPU resources must shut down before this object.
// One bridge per process until the dispatch registry is generalized.
class ImpellerVulkanBridge {
 public:
  explicit ImpellerVulkanBridge(ContextVulkan& context) : context_(context) {}
  ~ImpellerVulkanBridge();
  ImpellerVulkanBridge(const ImpellerVulkanBridge&) = delete;
  ImpellerVulkanBridge& operator=(const ImpellerVulkanBridge&) = delete;
  bool Initialize(uint32_t width, uint32_t height);
  FlutterRendererConfig RendererConfig();
  FlutterVulkanImage Acquire(const FlutterFrameInfo& frame);
  bool Present(const FlutterVulkanImage& image);
  // Platform thread: publish window metrics and consume recovery requests.
  void SetWindowExtent(size_t width, size_t height);
  void SetRefreshInterval(uint64_t interval_ns) {
    refresh_interval_ns_.store(interval_ns, std::memory_order_relaxed);
  }
  bool TakeRedrawRequest(uint64_t now_nanos);
  unsigned presented() const { return presented_.load(); }
  bool failed() const { return failed_.load(); }
  VkExtent2D extent() const { return swapchain_ ? swapchain_->extent() : VkExtent2D{}; }

 private:
  FlutterVulkanImage Fail(const char* operation, VkResult result = VK_ERROR_UNKNOWN);
  struct ImageSlot {
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore finished = VK_NULL_HANDLE;
    uint64_t trace_frame = 0;
    VkQueryPool timestamps = VK_NULL_HANDLE;
    VkCommandBuffer timestamp_begin = VK_NULL_HANDLE;
    uint64_t gpu_trace_frame = 0;
  };
  bool PrepareGpuTimestamp(ImageSlot& slot);
  void ReadGpuTimestamps(ImageSlot& slot);
  void InitializeCorrelation();
  void SampleGpuCalibration(bool force = false);
  void ReadDisplayTiming(const SwapchainVulkan& swapchain);
  PFN_vkGetCalibratedTimestampsEXT get_calibrated_timestamps_ = nullptr;
  PFN_vkGetPastPresentationTimingGOOGLE get_past_presentation_timing_ = nullptr;
  uint64_t next_calibration_ns_ = 0;
  uint32_t timestamp_valid_bits_ = 0;
  bool gpu_timestamp_active_ = false;
  ContextVulkan& context_;
  bool Recreate(uint32_t width, uint32_t height, bool* deferred = nullptr);
  FlutterVulkanImage DeferFrame(const char* reason);
  void DestroySlots(const std::vector<ImageSlot>& slots);
  bool CollectRetired();
  void ObserveRenderFences(std::vector<ImageSlot>& slots);
  uint64_t trace_sequence_ = 0;
  uint64_t trace_generation_ = 0;
  struct PresentFence {
    VkFence fence;
    bool successful;
    uint64_t trace_frame = 0;
  };
  bool RecyclePresentFences(std::vector<PresentFence>& fences,
                            bool* successful_completed = nullptr);
  VkFence ObtainPresentFence();
  void WaitPresentFences(const std::vector<PresentFence>& fences);
  struct RetiredSwapchain {
    std::unique_ptr<SwapchainVulkan> swapchain;
    std::vector<ImageSlot> slots;
    std::vector<PresentFence> present_fences;
  };
  std::unique_ptr<SwapchainVulkan> swapchain_;
  // Poll GPU/presentation completion and engine view lifetime on the raster
  // thread. Without maintenance1 retain the conservative legacy path.
  std::vector<RetiredSwapchain> retired_;
  std::vector<PresentFence> pending_present_fences_;
  bool successor_present_completed_ = false;
  std::vector<VkFence> free_present_fences_;
  bool reclaim_retired_ = false;
  bool reuse_present_fences_ = true;
  bool out_of_date_ = false;
  // Acquisition semaphores are recycled only after their queue wait has
  // completed. This pool is independent of swapchain image indices.
  struct AcquireSlot {
    VkSemaphore ready = VK_NULL_HANDLE;
    VkFence consumed = VK_NULL_HANDLE;
  };
  static constexpr size_t kAcquirePoolSize = 4;
  std::array<AcquireSlot, kAcquirePoolSize> acquire_slots_{};
  size_t next_acquire_slot_ = 0;
  bool semaphore_acquire_ = false;
  VkFence acquire_fence_ = VK_NULL_HANDLE;
  VkCommandPool pool_ = VK_NULL_HANDLE;
  std::vector<ImageSlot> slots_;
  std::vector<const char*> instance_extensions_, device_extensions_;
  uint32_t active_ = UINT32_MAX;
  std::atomic<unsigned> presented_{0};
  std::atomic<bool> failed_{false};
  // A single atomic snapshot avoids mixing width and height from two events.
  // UINT64_MAX means no Wayland resize metrics have been received yet.
  std::atomic<uint64_t> window_extent_{UINT64_MAX};
  std::atomic<bool> redraw_requested_{false};
  // Latest platform-thread output period; no cross-thread frame identity.
  std::atomic<uint64_t> refresh_interval_ns_{kDefaultPresentRefreshNs};
  bool fixed_present_timeout_ = false;
  // Only accessed on the platform thread.
  uint64_t next_redraw_nanos_ = 0;
};

}  // namespace flutter
#endif
