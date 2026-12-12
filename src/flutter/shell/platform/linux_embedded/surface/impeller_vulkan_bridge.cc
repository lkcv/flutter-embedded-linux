#include "impeller_vulkan_bridge.h"
#include "../runtime_options.h"
#include "../vulkan_trace.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <unordered_map>

namespace flutter {
namespace {
// Impeller obtains Vulkan functions through both proc-address entrypoints.
// Its queue submissions must share the same lock as our WSI submissions.
// The bridge supports one device/queue. The context stays
// alive until the engine and all its threads have shut down.
ContextVulkan* active_context = nullptr;

// Impeller's wrapped swapchain texture owns a VkImageView, not the VkImage.
// Fence completion alone does not prove its asynchronous cleanup has run.
// Track only registered WSI images, not arbitrary engine allocations.
std::mutex image_views_mutex;
// WSI can reuse VkImage handles across oldSwapchain generations. Keep one
// registration per generation and a conservative shared view count per handle.
struct TrackedImage {
  size_t generations = 0;
  size_t views = 0;
};
std::unordered_map<VkImage, TrackedImage> tracked_images;
std::unordered_map<VkImageView, VkImage> tracked_views;

void TrackImages(const std::vector<VkImage>& images, bool timing) {
  std::lock_guard<std::mutex> lock(image_views_mutex);
  for (auto image : images) {
    auto& entry = tracked_images[image];
    ++entry.generations;
    if (timing && entry.generations > 1) {
      std::cerr << "[vk-image-reuse] image=" << image
                << " generations=" << entry.generations
                << " views=" << entry.views << '\n';
    }
  }
}

bool HasTrackedImageView(VkImage image) {
  std::lock_guard<std::mutex> lock(image_views_mutex);
  const auto it = tracked_images.find(image);
  return it != tracked_images.end() && it->second.views != 0;
}

bool ReleaseImagesIfUnused(const std::vector<VkImage>& images) {
  std::lock_guard<std::mutex> lock(image_views_mutex);
  // Check the entire generation before changing any registration. For an
  // overlapping handle, even a successor's view conservatively delays release.
  for (auto image : images) {
    const auto it = tracked_images.find(image);
    if (it == tracked_images.end() || it->second.views != 0) return false;
  }
  for (auto image : images) {
    const auto it = tracked_images.find(image);
    if (--it->second.generations == 0) tracked_images.erase(it);
  }
  return true;
}

VKAPI_ATTR VkResult VKAPI_CALL TrackCreateImageView(VkDevice device,
    const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator,
    VkImageView* view) {
  std::unique_lock<std::mutex> lock(image_views_mutex);
  const auto it = tracked_images.find(info->image);
  if (it == tracked_images.end()) {
    lock.unlock();
    return vkCreateImageView(device, info, allocator, view);
  }
  const auto result = vkCreateImageView(device, info, allocator, view);
  if (result == VK_SUCCESS) {
    tracked_views.emplace(*view, info->image);
    ++it->second.views;
  }
  return result;
}

VKAPI_ATTR void VKAPI_CALL TrackDestroyImageView(VkDevice device,
    VkImageView view, const VkAllocationCallbacks* allocator) {
  // Keep the lock through destruction of a tracked view. Otherwise a new
  // view could reuse its handle before we remove the old registry entry.
  std::unique_lock<std::mutex> lock(image_views_mutex);
  const auto it = tracked_views.find(view);
  if (it == tracked_views.end()) {
    lock.unlock();
    vkDestroyImageView(device, view, allocator);
    return;
  }
  vkDestroyImageView(device, view, allocator);
  const auto image = tracked_images.find(it->second);
  if (image != tracked_images.end()) --image->second.views;
  tracked_views.erase(it);
}
using Clock = std::chrono::steady_clock;
namespace trace = vulkan_trace;
// Only the raster thread has a nonzero ID during an acquired frame. Work
// submitted by other Impeller threads is deliberately left unassociated.
thread_local uint64_t trace_frame = 0;

// Opt-in diagnostics only. Times are CPU wall-clock durations, not GPU timers.
int TimingMode() {
  static const int mode = [] {
    const char* value = std::getenv("SONY_VULKAN_TIMING");
    if (!value || !std::strcmp(value, "0")) return 0;
    return !std::strcmp(value, "all") ? 2 : 1;
  }();
  return mode;
}

double Milliseconds(Clock::duration duration) {
  return std::chrono::duration<double, std::milli>(duration).count();
}

double Since(Clock::time_point start) {
  return Milliseconds(Clock::now() - start);
}

double Timestamp() {
  static const auto origin = Clock::now();
  return Since(origin);
}

void LogCall(const char* name, double lock_ms, double call_ms, VkResult result) {
  if (lock_ms >= 1.0 || call_ms >= 1.0 || result != VK_SUCCESS) {
    std::fprintf(stderr, "[vk-call] t=%.3f %s lock=%.3f call=%.3f result=%d\n",
                 Timestamp(), name, lock_ms, call_ms, static_cast<int>(result));
  }
}

template <typename Call>
VkResult TimedQueueCall(const char* name, Call call) {
  const bool tracing = trace::Enabled();
  if (!TimingMode() && !tracing) {
    std::lock_guard<std::mutex> lock(active_context->queue_mutex());
    return call();
  }
  const auto trace_start = tracing ? trace::Now() : 0;
  const auto start = Clock::now();
  double lock_ms, call_ms;
  VkResult result;
  {
    std::lock_guard<std::mutex> lock(active_context->queue_mutex());
    const auto acquired = Clock::now();
    lock_ms = Milliseconds(acquired - start);
    result = call();
    call_ms = Since(acquired);
  }
  // Never format or write logs while holding the shared queue mutex.
  if (tracing) trace::Record(name, trace_frame, trace_start,
      static_cast<uint64_t>(lock_ms * 1000000),
      static_cast<uint64_t>(call_ms * 1000000), static_cast<int64_t>(result));
  if (TimingMode()) LogCall(name, lock_ms, call_ms, result);
  return result;
}

VKAPI_ATTR VkResult VKAPI_CALL TimedWaitForFences(VkDevice device,
    uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout) {
  if (!TimingMode() && !trace::Enabled()) return vkWaitForFences(device, count, fences, all, timeout);
  const auto trace_start = trace::Enabled() ? trace::Now() : 0;
  const auto start = Clock::now();
  const auto result = vkWaitForFences(device, count, fences, all, timeout);
  if (trace::Enabled()) trace::Record("engine.vkWaitForFences", trace_frame, trace_start,
      0, 0, static_cast<int64_t>(result));
  if (TimingMode()) LogCall("engine.vkWaitForFences", 0, Since(start), result);
  return result;
}

VKAPI_ATTR VkResult VKAPI_CALL TimedWaitSemaphores(VkDevice device,
    const VkSemaphoreWaitInfo* info, uint64_t timeout) {
  if (!TimingMode() && !trace::Enabled()) return vkWaitSemaphores(device, info, timeout);
  const auto trace_start = trace::Enabled() ? trace::Now() : 0;
  const auto start = Clock::now();
  const auto result = vkWaitSemaphores(device, info, timeout);
  if (trace::Enabled()) trace::Record("engine.vkWaitSemaphores", trace_frame, trace_start,
      0, 0, static_cast<int64_t>(result));
  if (TimingMode()) LogCall("engine.vkWaitSemaphores", 0, Since(start), result);
  return result;
}

// Acquire and Present run on the raster thread. Keep their timing together.
struct FrameTiming {
  Clock::time_point start, acquired, present_start, previous_present;
  double acquire_call = 0, acquire_fence = 0, acquire_submit = 0;
  const char* acquire_mode = "fence";
};
thread_local FrameTiming frame_timing;

VKAPI_ATTR VkResult VKAPI_CALL LockedSubmit(VkQueue q, uint32_t n,
    const VkSubmitInfo* info, VkFence fence) {
  return TimedQueueCall("engine.vkQueueSubmit", [&] { return vkQueueSubmit(q, n, info, fence); });
}
VKAPI_ATTR VkResult VKAPI_CALL LockedSubmit2(VkQueue q, uint32_t n,
    const VkSubmitInfo2* info, VkFence fence) {
  return TimedQueueCall("engine.vkQueueSubmit2", [&] { return vkQueueSubmit2(q, n, info, fence); });
}
VKAPI_ATTR VkResult VKAPI_CALL LockedQueueIdle(VkQueue q) {
  return TimedQueueCall("engine.vkQueueWaitIdle", [&] { return vkQueueWaitIdle(q); });
}
VKAPI_ATTR VkResult VKAPI_CALL LockedDeviceIdle(VkDevice device) {
  return TimedQueueCall("engine.vkDeviceWaitIdle", [&] { return vkDeviceWaitIdle(device); });
}
VKAPI_ATTR VkResult VKAPI_CALL LockedPresent(VkQueue q, const VkPresentInfoKHR* info) {
  return TimedQueueCall("engine.vkQueuePresentKHR", [&] { return vkQueuePresentKHR(q, info); });
}
VKAPI_ATTR VkResult VKAPI_CALL LockedBindSparse(VkQueue q, uint32_t n,
    const VkBindSparseInfo* info, VkFence fence) {
  return TimedQueueCall("engine.vkQueueBindSparse", [&] { return vkQueueBindSparse(q, n, info, fence); });
}
VKAPI_ATTR VkResult VKAPI_CALL TraceCreateImage(VkDevice device,
    const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator,
    VkImage* image) {
  const auto start = trace::Now();
  const auto result = vkCreateImage(device, info, allocator, image);
  trace::Record("engine.create_image", trace_frame, start,
      (static_cast<uint64_t>(info->extent.width) << 32) | info->extent.height,
      info->usage, static_cast<int64_t>(result));
  return result;
}
VKAPI_ATTR void VKAPI_CALL TraceCopyBufferToImage(VkCommandBuffer command,
    VkBuffer buffer, VkImage image, VkImageLayout layout, uint32_t count,
    const VkBufferImageCopy* regions) {
  vkCmdCopyBufferToImage(command, buffer, image, layout, count, regions);
  trace::Record("engine.record_image_copy", trace_frame, count);
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProc(VkInstance, const char*);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProc(VkDevice, const char*);
PFN_vkVoidFunction Wrap(const char* name, PFN_vkVoidFunction real) {
  if (!real) return nullptr;
#define WRAP(symbol, replacement) if (std::strcmp(name, #symbol) == 0) return reinterpret_cast<PFN_vkVoidFunction>(replacement)
  WRAP(vkGetInstanceProcAddr, GetInstanceProc);
  WRAP(vkGetDeviceProcAddr, GetDeviceProc);
  WRAP(vkQueueSubmit, LockedSubmit);
  WRAP(vkQueueSubmit2, LockedSubmit2);
  WRAP(vkQueueSubmit2KHR, LockedSubmit2);
  WRAP(vkQueueWaitIdle, LockedQueueIdle);
  WRAP(vkDeviceWaitIdle, LockedDeviceIdle);
  WRAP(vkQueuePresentKHR, LockedPresent);
  WRAP(vkQueueBindSparse, LockedBindSparse);
  if (active_context && active_context->present_fences()) {
    WRAP(vkCreateImageView, TrackCreateImageView);
    WRAP(vkDestroyImageView, TrackDestroyImageView);
  }
  if (trace::Enabled()) {
    WRAP(vkCreateImage, TraceCreateImage);
    WRAP(vkCmdCopyBufferToImage, TraceCopyBufferToImage);
  }
  if (TimingMode() || trace::Enabled()) {
    WRAP(vkWaitForFences, TimedWaitForFences);
    WRAP(vkWaitSemaphores, TimedWaitSemaphores);
  }
#undef WRAP
  return real;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProc(VkInstance instance, const char* name) {
  return Wrap(name, vkGetInstanceProcAddr(instance, name));
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProc(VkDevice device, const char* name) {
  return Wrap(name, vkGetDeviceProcAddr(device, name));
}
}  // namespace

bool ImpellerVulkanBridge::Initialize(uint32_t width, uint32_t height) {
  if (active_context) return false;
  active_context = &context_;
  const char* timeout = std::getenv("SONY_VULKAN_PRESENT_TIMEOUT");
  fixed_present_timeout_ = timeout && std::strcmp(timeout, "fixed") == 0;
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  if (context_.present_wait2()) {
    if (RendererVerbose()) {
      std::cout << "Vulkan present timeout: "
                << (fixed_present_timeout_ ? "fixed 8 ms (control)"
                                           : "refresh-relative (96% of refresh interval)")
                << '\n';
    }
  }
#endif
  instance_extensions_ = context_.instance_extensions();
  device_extensions_ = context_.device_extensions();
  const auto device = context_.device();
  const char* reclaim = std::getenv("SONY_VULKAN_RECLAIM");
  reclaim_retired_ = context_.present_fences() &&
      !(reclaim && std::strcmp(reclaim, "0") == 0);
  const char* reuse = std::getenv("SONY_VULKAN_PRESENT_FENCE_REUSE");
  reuse_present_fences_ = !(reuse && std::strcmp(reuse, "0") == 0);
  if (RendererVerbose()) {
    std::cerr << "Vulkan swapchain reclamation: "
              << (reclaim_retired_ ? "enabled" : "deferred until shutdown")
              << "; present fence reuse: "
              << (reuse_present_fences_ ? "enabled" : "disabled") << '\n';
  }
  VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool.queueFamilyIndex = context_.queue_family();
  if (vkCreateCommandPool(device, &pool, nullptr, &pool_) != VK_SUCCESS) return false;
  VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkCreateFence(device, &fence, nullptr, &acquire_fence_) != VK_SUCCESS) return false;
  // Queue-side acquisition is the default; retain CPU-fence acquisition
  // for diagnostics and as the fallback when the semaphore pool is busy.
  const char* mode = std::getenv("SONY_VULKAN_ACQUIRE");
  if (!mode || std::strcmp(mode, "semaphore") == 0) {
    semaphore_acquire_ = true;
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (auto& slot : acquire_slots_) {
      if (vkCreateSemaphore(device, &semaphore, nullptr, &slot.ready) != VK_SUCCESS ||
          vkCreateFence(device, &fence, nullptr, &slot.consumed) != VK_SUCCESS)
        return false;
    }
  } else if (mode && std::strcmp(mode, "fence") != 0) {
    std::cerr << "Unknown SONY_VULKAN_ACQUIRE mode: " << mode << '\n';
    return false;
  }
  if (RendererVerbose()) {
    std::cout << "Vulkan acquisition: "
              << (semaphore_acquire_ ? "semaphore (queue wait)" : "fence (CPU wait)")
              << '\n';
  }
  // Diagnostic only: reuse the semaphore-acquisition batch, rather than
  // adding an extra submission or wait to the frame. The CPU-fence fallback
  // will be explicitly marked as unsampled.
  const char* gpu_timing = std::getenv("SONY_VULKAN_GPU_TIMING");
  if (trace::Enabled() && gpu_timing && std::strcmp(gpu_timing, "1") == 0) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(context_.physical_device(),
                                             &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(context_.physical_device(),
                                             &count, families.data());
    if (context_.queue_family() < count && semaphore_acquire_ &&
        context_.properties().limits.timestampPeriod > 0) {
      timestamp_valid_bits_ = families[context_.queue_family()].timestampValidBits;
    }
    if (timestamp_valid_bits_ > 64) timestamp_valid_bits_ = 0;
    std::cerr << "Vulkan GPU timestamps: "
              << (timestamp_valid_bits_ ? "enabled" : "unavailable")
              << " (valid bits=" << timestamp_valid_bits_ << ")\n";
    if (timestamp_valid_bits_) {
      // timestampPeriod is nanoseconds/tick; store picoseconds/tick for CSV.
      trace::Record("gpu_clock", 0, timestamp_valid_bits_,
          static_cast<uint64_t>(std::llround(
              context_.properties().limits.timestampPeriod * 1000.0)));
    }
  }
  InitializeCorrelation();
  SampleGpuCalibration(true);
  return Recreate(width, height);
}

bool ImpellerVulkanBridge::Recreate(uint32_t width, uint32_t height,
                                    bool* deferred) {
  if (deferred) *deferred = false;
  if (active_ != UINT32_MAX) return false;
  // Cap simultaneous unreclaimed generations, not total resizes. On a
  // legacy driver these generations remain retained until shutdown.
  constexpr size_t kMaxPendingRetiredSwapchains = 8;
  if (retired_.size() >= kMaxPendingRetiredSwapchains) {
    std::cerr << "Vulkan pending swapchain retirement limit reached; "
              << (reclaim_retired_ ? "resources still in use" : "reclamation disabled")
              << '\n';
    return false;
  }
  auto next = std::make_unique<SwapchainVulkan>(context_);
  // A pre-creation extent mismatch can be retried. An actual failed
  // vkCreateSwapchainKHR is not retried with oldSwapchain: the spec retires
  // that handle even on failure. Keep such failures fatal until a separate
  // full surface recovery path can safely drain all retired resources.
  if (!next->Initialize(width, height,
                        swapchain_ ? swapchain_->handle() : VK_NULL_HANDLE,
                        deferred))
    return false;
  if (swapchain_ && next->format() != swapchain_->format()) return false;
  if (swapchain_) {
    retired_.push_back({std::move(swapchain_), std::move(slots_),
                        std::move(pending_present_fences_)});
    pending_present_fences_.clear();
    if (TimingMode()) std::cerr << "[vk-retire] pending=" << retired_.size()
        << " fences=" << retired_.back().present_fences.size()
        << " old_extent=" << retired_.back().swapchain->extent().width << 'x'
        << retired_.back().swapchain->extent().height << '\n';
  }
  swapchain_ = std::move(next);
  if (trace::Enabled()) trace::Record("swapchain", trace_frame, ++trace_generation_,
      extent().width, extent().height, swapchain_->images().size());
  successor_present_completed_ = false;
  if (context_.present_fences()) TrackImages(swapchain_->images(), TimingMode() != 0);
  slots_.clear();
  const auto device = context_.device();
  VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  slots_.resize(swapchain_->images().size());
  for (auto& slot : slots_) {
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = pool_;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &alloc, &slot.command) != VK_SUCCESS ||
        vkCreateFence(device, &fence, nullptr, &slot.fence) != VK_SUCCESS ||
        vkCreateSemaphore(device, &semaphore, nullptr, &slot.finished) != VK_SUCCESS) return false;
    if (timestamp_valid_bits_) {
      VkQueryPoolCreateInfo queries{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
      queries.queryCount = 2;
      if (vkCreateQueryPool(device, &queries, nullptr, &slot.timestamps) != VK_SUCCESS ||
          vkAllocateCommandBuffers(device, &alloc, &slot.timestamp_begin) != VK_SUCCESS) {
        // Leave rendering usable if optional query resources cannot be allocated.
        if (slot.timestamps) vkDestroyQueryPool(device, slot.timestamps, nullptr);
        slot.timestamps = VK_NULL_HANDLE;
        slot.timestamp_begin = VK_NULL_HANDLE;
        trace::Record("gpu_query_alloc_failed", 0, trace_generation_);
      }
    }
  }
  out_of_date_ = false;
  return true;
}

// Presentation fences are separate from the rendering/transition fences.
// Recycle completed fences without blocking, independent of image indices.
bool ImpellerVulkanBridge::RecyclePresentFences(
    std::vector<PresentFence>& fences, bool* successful_completed) {
  for (auto it = fences.begin(); it != fences.end();) {
    const auto status = vkGetFenceStatus(context_.device(), it->fence);
    if (status == VK_NOT_READY) { ++it; continue; }
    if (status != VK_SUCCESS) {
      Fail("Poll presentation fence", status);
      return false;
    }
    if (it->trace_frame) trace::Record("present_fence_observed", it->trace_frame, it->successful);
    if (successful_completed && it->successful) *successful_completed = true;
    if (reuse_present_fences_) {
      const auto result = vkResetFences(context_.device(), 1, &it->fence);
      if (result != VK_SUCCESS) {
        Fail("Reset completed presentation fence", result);
        return false;
      }
      free_present_fences_.push_back(it->fence);
    } else {
      vkDestroyFence(context_.device(), it->fence, nullptr);
    }
    it = fences.erase(it);
  }
  return true;
}

VkFence ImpellerVulkanBridge::ObtainPresentFence() {
  if (!free_present_fences_.empty()) {
    auto fence = free_present_fences_.back();
    free_present_fences_.pop_back();
    return fence;
  }
  VkFence fence = VK_NULL_HANDLE;
  VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkCreateFence(context_.device(), &info, nullptr, &fence) != VK_SUCCESS)
    return VK_NULL_HANDLE;
  return fence;
}

// Resolve only extensions actually enabled on the logical device. KHR and
// EXT calibrated timestamp types have the same ABI (the EXT names are aliases
// in current headers). Use the spelling of the enabled extension for procs.
void ImpellerVulkanBridge::InitializeCorrelation() {
  const char* enabled = std::getenv("SONY_VULKAN_CORRELATION");
  if (!trace::Enabled() || !enabled || std::strcmp(enabled, "1") != 0) return;
  const auto has = [&](const char* name) {
    return std::any_of(device_extensions_.begin(), device_extensions_.end(),
        [&](const char* extension) { return std::strcmp(extension, name) == 0; });
  };
  const bool khr = has("VK_KHR_calibrated_timestamps");
  if (timestamp_valid_bits_ && (khr || has("VK_EXT_calibrated_timestamps"))) {
    auto get_domains = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT>(
        vkGetInstanceProcAddr(context_.instance(), khr ?
            "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR" :
            "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT"));
    auto get_timestamps = reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(
        vkGetDeviceProcAddr(context_.device(), khr ?
            "vkGetCalibratedTimestampsKHR" : "vkGetCalibratedTimestampsEXT"));
    uint32_t count = 0;
    if (get_domains && get_timestamps &&
        get_domains(context_.physical_device(), &count, nullptr) == VK_SUCCESS && count) {
      std::vector<VkTimeDomainEXT> domains(count);
      if (get_domains(context_.physical_device(), &count, domains.data()) == VK_SUCCESS) {
        domains.resize(count);
        const auto has_domain = [&](VkTimeDomainEXT domain) {
          return std::find(domains.begin(), domains.end(), domain) != domains.end();
        };
        // RAW is not the clock used by the existing Flutter/Wayland trace.
        // Do not silently substitute it for CLOCK_MONOTONIC.
        if (has_domain(VK_TIME_DOMAIN_DEVICE_EXT) &&
            has_domain(VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT)) {
          get_calibrated_timestamps_ = get_timestamps;
        }
      }
    }
  }
  if (has(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
    get_past_presentation_timing_ = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
        vkGetDeviceProcAddr(context_.device(), "vkGetPastPresentationTimingGOOGLE"));
  }
  std::cout << "Vulkan GPU clock calibration: "
            << (get_calibrated_timestamps_ ? "CLOCK_MONOTONIC" : "unavailable") << '\n'
            << "Vulkan per-present timing: "
            << (get_past_presentation_timing_ ? "GOOGLE_display_timing" : "unavailable") << '\n';
  trace::Record("correlation_caps", 0, get_calibrated_timestamps_ != nullptr,
                get_past_presentation_timing_ != nullptr, timestamp_valid_bits_);
}

void ImpellerVulkanBridge::SampleGpuCalibration(bool force) {
  if (!get_calibrated_timestamps_) return;
  const uint64_t before = trace::Now();
  if (!force && before < next_calibration_ns_) return;
  // Periodically correlate clocks, not once per frame. Preserve the raw
  // device ticks and maximum deviation for offline conversion and wraparound.
  constexpr uint64_t kCalibrationIntervalNs = 250000000;
  VkCalibratedTimestampInfoEXT domains[2] = {};
  domains[0].sType = domains[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT;
  domains[0].timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
  domains[1].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT;
  uint64_t values[2] = {}, deviation = 0;
  const auto result = get_calibrated_timestamps_(context_.device(), 2,
                                               domains, values, &deviation);
  const uint64_t after = trace::Now();
  next_calibration_ns_ = after + kCalibrationIntervalNs;
  if (result == VK_SUCCESS) {
    trace::Record("gpu_calibration", 0, values[0], values[1], deviation, after - before);
  } else {
    trace::Record("gpu_calibration_error", 0, before, after, 0,
                  static_cast<int64_t>(result));
  }
}

void ImpellerVulkanBridge::ReadDisplayTiming(const SwapchainVulkan& swapchain) {
  swapchain.ReadPresentTiming();
  if (!get_past_presentation_timing_) return;
  // Bounded asynchronous history reads, on the same host thread that owns
  // the swapchain (or after engine shutdown). No present wait or target time.
  std::array<VkPastPresentationTimingGOOGLE, 64> timings{};
  uint32_t count = static_cast<uint32_t>(timings.size());
  const uint64_t before = trace::Now();
  const auto result = get_past_presentation_timing_(context_.device(),
      swapchain.handle(), &count, timings.data());
  const uint64_t after = trace::Now();
  if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
    trace::Record("display_timing_error", 0, before, after, 0,
                  static_cast<int64_t>(result));
    return;
  }
  trace::Record("display_timing_query", 0, before, after, count,
                static_cast<int64_t>(result));
  for (uint32_t i = 0; i < count; ++i) {
    const auto& timing = timings[i];
    trace::Record("display_timing", timing.presentID, timing.actualPresentTime,
                  timing.earliestPresentTime, timing.presentMargin,
                  timing.desiredPresentTime);
  }
}

// Both query indices and the begin command buffer are owned by this image
// slot. Reuse is permitted only after its previous transition fence signals.
// Read queries without WAIT_BIT; never stall the raster thread for profiling.
void ImpellerVulkanBridge::ReadGpuTimestamps(ImageSlot& slot) {
  if (!slot.gpu_trace_frame) return;
  uint64_t values[2]{};
  const auto result = vkGetQueryPoolResults(context_.device(), slot.timestamps,
      0, 2, sizeof(values), values, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
  if (result == VK_SUCCESS) {
    const uint64_t mask = timestamp_valid_bits_ == 64 ? UINT64_MAX :
        ((uint64_t{1} << timestamp_valid_bits_) - 1);
    const uint64_t begin = values[0] & mask;
    const uint64_t end = values[1] & mask;
    trace::Record("gpu_span", slot.gpu_trace_frame, begin, end,
                  (end - begin) & mask);
  } else {
    trace::Record("gpu_query_unavailable", slot.gpu_trace_frame, 0, 0, 0,
                  static_cast<int64_t>(result));
  }
  slot.gpu_trace_frame = 0;
}

bool ImpellerVulkanBridge::PrepareGpuTimestamp(ImageSlot& slot) {
  if (!slot.timestamps || !slot.timestamp_begin) {
    trace::Record("gpu_sample_skipped", trace_frame, 1);
    return false;
  }
  const auto status = vkGetFenceStatus(context_.device(), slot.fence);
  if (status != VK_SUCCESS) {
    trace::Record("gpu_sample_skipped", trace_frame, 2, 0, 0,
                  static_cast<int64_t>(status));
    return false;
  }
  ReadGpuTimestamps(slot);
  auto result = vkResetCommandBuffer(slot.timestamp_begin, 0);
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (result == VK_SUCCESS)
    result = vkBeginCommandBuffer(slot.timestamp_begin, &begin);
  if (result == VK_SUCCESS) {
    vkCmdResetQueryPool(slot.timestamp_begin, slot.timestamps, 0, 2);
    vkCmdWriteTimestamp(slot.timestamp_begin, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        slot.timestamps, 0);
    result = vkEndCommandBuffer(slot.timestamp_begin);
  }
  if (result != VK_SUCCESS) {
    trace::Record("gpu_sample_skipped", trace_frame, 3, 0, 0,
                  static_cast<int64_t>(result));
    return false;
  }
  return true;
}

void ImpellerVulkanBridge::ObserveRenderFences(std::vector<ImageSlot>& slots) {
  if (!trace::Enabled()) return;
  for (auto& slot : slots) {
    if (slot.trace_frame && vkGetFenceStatus(context_.device(), slot.fence) == VK_SUCCESS) {
      trace::Record("render_fence_observed", slot.trace_frame);
      ReadGpuTimestamps(slot);
      slot.trace_frame = 0;
    }
  }
}

bool ImpellerVulkanBridge::CollectRetired() {
  if (trace::Enabled()) {
    if (swapchain_) ReadDisplayTiming(*swapchain_);
    ObserveRenderFences(slots_);
    for (auto& old : retired_) {
      ReadDisplayTiming(*old.swapchain);
      ObserveRenderFences(old.slots);
    }
  }
  if (!context_.present_fences()) return true;
  const bool was_completed = successor_present_completed_;
  if (!RecyclePresentFences(pending_present_fences_,
                            &successor_present_completed_)) return false;
  if (TimingMode() && !was_completed && successor_present_completed_ &&
      !retired_.empty())
    std::cerr << "[vk-successor-ready] extent=" << extent().width << 'x'
              << extent().height << " pending=" << retired_.size() << '\n';
  for (auto it = retired_.begin(); it != retired_.end();) {
    if (!RecyclePresentFences(it->present_fences)) return false;
    // Conservative WSI handover: do not destroy an old generation until
    // a successful presentation on the current generation has completed
    // its presentation fence. Retain the existing per-generation checks.
    if (!reclaim_retired_ || !successor_present_completed_ ||
        !it->present_fences.empty()) { ++it; continue; }
    bool rendered = true;
    for (const auto& slot : it->slots) {
      const auto status = vkGetFenceStatus(context_.device(), slot.fence);
      if (status == VK_NOT_READY) rendered = false;
      else if (status != VK_SUCCESS) {
        Fail("Poll retired render fence", status);
        return false;
      }
    }
    // Old images are never returned to Impeller after retirement. Its
    // outstanding view destructors may still be running on worker threads.
    if (!rendered || !ReleaseImagesIfUnused(it->swapchain->images())) {
      ++it;
      continue;
    }
    if (TimingMode()) std::cerr << "[vk-reclaim-begin] extent="
        << it->swapchain->extent().width << 'x' << it->swapchain->extent().height
        << " pending=" << retired_.size() << '\n';
    if (trace::Enabled()) {
      ReadDisplayTiming(*it->swapchain);
      ObserveRenderFences(it->slots);
    }
    DestroySlots(it->slots);
    it = retired_.erase(it);
    if (TimingMode()) std::cerr << "[vk-reclaim] pending=" << retired_.size() << '\n';
  }
  return true;
}

void ImpellerVulkanBridge::WaitPresentFences(
    const std::vector<PresentFence>& fences) {
  for (const auto& entry : fences) {
    const auto fence = entry.fence;
    const auto result = vkWaitForFences(context_.device(), 1, &fence, VK_TRUE, UINT64_MAX);
    if (result != VK_SUCCESS) std::cerr << "Wait shutdown present fence: " << result << '\n';
    if (result == VK_SUCCESS && entry.trace_frame)
      trace::Record("present_fence_observed", entry.trace_frame, entry.successful);
    vkDestroyFence(context_.device(), fence, nullptr);
  }
}

ImpellerVulkanBridge::~ImpellerVulkanBridge() {
  const auto device = context_.device();
  if (active_context == &context_) {
    {
      std::lock_guard<std::mutex> lock(context_.queue_mutex());
      vkQueueWaitIdle(context_.queue());
    }
    ObserveRenderFences(slots_);
    for (auto& old : retired_) ObserveRenderFences(old.slots);
    active_context = nullptr;
  }
  // Queue idle does not guarantee presentation completion. The engine has
  // stopped; now explicitly drain the presentation fences before destruction.
  WaitPresentFences(pending_present_fences_);
  for (const auto& old : retired_) WaitPresentFences(old.present_fences);
  // Best-effort final history drain. Missing feedback is not a discard.
  if (swapchain_) ReadDisplayTiming(*swapchain_);
  for (const auto& old : retired_) ReadDisplayTiming(*old.swapchain);
  SampleGpuCalibration(true);
  for (auto fence : free_present_fences_) vkDestroyFence(device, fence, nullptr);
  DestroySlots(slots_);
  for (const auto& old : retired_) DestroySlots(old.slots);
  if (context_.present_fences()) {
    std::lock_guard<std::mutex> lock(image_views_mutex);
    if (!tracked_views.empty()) std::cerr << "Vulkan: image views remain after engine shutdown\n";
    tracked_views.clear();
    tracked_images.clear();
  }
  for (const auto& slot : acquire_slots_) {
    if (slot.ready) vkDestroySemaphore(device, slot.ready, nullptr);
    if (slot.consumed) vkDestroyFence(device, slot.consumed, nullptr);
  }
  if (acquire_fence_) vkDestroyFence(device, acquire_fence_, nullptr);
  if (pool_) vkDestroyCommandPool(device, pool_, nullptr);
}

void ImpellerVulkanBridge::DestroySlots(const std::vector<ImageSlot>& slots) {
  const auto device = context_.device();
  for (const auto& slot : slots) {
    if (slot.timestamp_begin)
      vkFreeCommandBuffers(device, pool_, 1, &slot.timestamp_begin);
    if (slot.timestamps) vkDestroyQueryPool(device, slot.timestamps, nullptr);
    if (slot.command) vkFreeCommandBuffers(device, pool_, 1, &slot.command);
    if (slot.finished) vkDestroySemaphore(device, slot.finished, nullptr);
    if (slot.fence) vkDestroyFence(device, slot.fence, nullptr);
  }
}

FlutterRendererConfig ImpellerVulkanBridge::RendererConfig() {
  FlutterRendererConfig config{};
  config.type = kVulkan;
  auto& vk = config.vulkan;
  vk.struct_size = sizeof(vk);
  vk.version = VK_API_VERSION_1_3;
  vk.instance = context_.instance();
  vk.physical_device = context_.physical_device();
  vk.device = context_.device();
  vk.queue_family_index = context_.queue_family();
  vk.queue = context_.queue();
  vk.enabled_instance_extension_count = instance_extensions_.size();
  vk.enabled_instance_extensions = instance_extensions_.data();
  vk.enabled_device_extension_count = device_extensions_.size();
  vk.enabled_device_extensions = device_extensions_.data();
  vk.get_instance_proc_address_callback = [](void*, FlutterVulkanInstanceHandle instance, const char* name) -> void* {
    return reinterpret_cast<void*>(GetInstanceProc(static_cast<VkInstance>(instance), name));
  };
  // The runner (or standalone probe) supplies the image callbacks and user data.
  return config;
}

FlutterVulkanImage ImpellerVulkanBridge::Fail(const char* operation, VkResult result) {
  trace::Record("fatal", trace_frame, static_cast<int64_t>(result));
  trace_frame = 0;
  if (!failed_.exchange(true)) std::cerr << "[vk-fatal] " << operation
      << " failed: " << result << " extent=" << extent().width << 'x'
      << extent().height << " active=" << active_
      << " retired=" << retired_.size()
      << " pending_present_fences=" << pending_present_fences_.size() << '\n';
  return FlutterVulkanImage{sizeof(FlutterVulkanImage), 0, 0};
}

void ImpellerVulkanBridge::SetWindowExtent(size_t width, size_t height) {
  if (!width || !height || width > UINT32_MAX || height > UINT32_MAX) {
    window_extent_.store(0);
    return;
  }
  window_extent_.store((static_cast<uint64_t>(width) << 32) | height);
}

bool ImpellerVulkanBridge::TakeRedrawRequest(uint64_t now_nanos) {
  // Failed acquisition is not automatically retried by the pinned rasterizer.
  // Request a fresh frame on the platform thread, at most once per 16 ms,
  // and never while the surface is explicitly zero-sized or fatally invalid.
  if (failed() || window_extent_.load() == 0 ||
      now_nanos < next_redraw_nanos_ || !redraw_requested_.exchange(false))
    return false;
  next_redraw_nanos_ = now_nanos + 16000000;
  return true;
}

FlutterVulkanImage ImpellerVulkanBridge::DeferFrame(const char* reason) {
  trace::Record("defer", trace_frame);
  trace_frame = 0;
  if (TimingMode()) std::cerr << "[vk-defer] " << reason << '\n';
  redraw_requested_.store(true);
  return FlutterVulkanImage{sizeof(FlutterVulkanImage), 0, 0};
}

FlutterVulkanImage ImpellerVulkanBridge::Acquire(const FlutterFrameInfo& frame) {
  const bool timing = TimingMode() != 0;
  if (timing) frame_timing.start = Clock::now();
  if (trace::Enabled()) {
    trace_frame = ++trace_sequence_;
    trace::Record("acquire_begin", trace_frame, frame.size.width, frame.size.height);
  }
  if (failed()) { trace_frame = 0; return FlutterVulkanImage{sizeof(FlutterVulkanImage), 0, 0}; }
  if (active_ != UINT32_MAX) return Fail("Previous Flutter image was not presented");
  SampleGpuCalibration();
  if (!CollectRetired()) return Fail("Collect retired Vulkan swapchains");
  const auto width = frame.size.width;
  const auto height = frame.size.height;
  if (!width || !height || width > UINT32_MAX || height > UINT32_MAX) {
    trace::Record("empty_frame", trace_frame);
    trace_frame = 0;
    return FlutterVulkanImage{sizeof(FlutterVulkanImage), 0, 0};
  }
  const auto requested = window_extent_.load();
  const auto frame_extent = (static_cast<uint64_t>(width) << 32) | height;
  if (requested != UINT64_MAX && requested != frame_extent)
    return DeferFrame(requested == 0 ? "zero-sized window" : "stale Flutter frame extent");
  if (out_of_date_ || width != extent().width || height != extent().height) {
    if (TimingMode()) std::cerr << "[vk-recreate] requested=" << width << 'x'
        << height << " old=" << extent().width << 'x' << extent().height
        << " out_of_date=" << out_of_date_ << '\n';
    bool deferred = false;
    if (!Recreate(static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                  &deferred)) {
      if (deferred) return DeferFrame("surface extent not ready");
      return Fail("Recreate Flutter swapchain");
    }
    if (width != extent().width || height != extent().height)
      return Fail("Flutter frame extent does not match WSI extent");
  }
  const auto device = context_.device();
  // Throttle before acquiring an image, never while holding the queue mutex
  // or while owning an acquired image. The current swapchain is not retired.
  VkResult budget_result = VK_SUCCESS;
  if (swapchain_->HasPendingPresentBudget()) {
    const uint64_t interval = refresh_interval_ns_.load(std::memory_order_relaxed);
    const uint64_t timeout_ns = fixed_present_timeout_
                                    ? kFixedPresentWaitNs
                                    : PresentWaitTimeout(interval);
    // Keep the retired preparation-time field zero for trace compatibility.
    trace::Record("present_budget_timeout", trace_frame, interval, 0,
                  timeout_ns, fixed_present_timeout_ ? 1 : 0);
    budget_result = swapchain_->WaitForPresentBudget(trace_frame, timeout_ns);
  }
  if (budget_result == VK_ERROR_OUT_OF_DATE_KHR) {
    out_of_date_ = true;
    return DeferFrame("present budget out of date");
  }
  if (budget_result != VK_SUCCESS && budget_result != VK_SUBOPTIMAL_KHR &&
      budget_result != VK_TIMEOUT)
    return Fail("Wait for present budget", budget_result);
  // Timeout is fail-open: let normal WSI acquisition handle backpressure.
  // Do not drop a frame merely because the optional budget wait expired.
  // Do not recycle an acquisition semaphore until its previous wait has
  // completed. Scan a bounded pool without blocking; if the GPU is behind,
  // fall back to the existing CPU-fence path rather than waiting for a slot.
  AcquireSlot* acquire_slot = nullptr;
  if (semaphore_acquire_) {
    for (size_t i = 0; i < acquire_slots_.size(); ++i) {
      const size_t candidate = (next_acquire_slot_ + i) % acquire_slots_.size();
      auto& slot = acquire_slots_[candidate];
      const auto status = vkGetFenceStatus(device, slot.consumed);
      if (status == VK_SUCCESS) {
        acquire_slot = &slot;
        next_acquire_slot_ = (candidate + 1) % acquire_slots_.size();
        break;
      }
      if (status != VK_NOT_READY) return Fail("Check acquire wait fence", status);
    }
  }
  if (timing) {
    frame_timing.acquire_fence = 0;
    frame_timing.acquire_submit = 0;
    frame_timing.acquire_mode = acquire_slot ? "semaphore" :
        (semaphore_acquire_ ? "pool-fallback" : "fence");
  }
  uint32_t index = UINT32_MAX;
  const auto acquire_start = timing ? Clock::now() : Clock::time_point{};
  // Do not hold the raster thread for a full second when a window is hidden.
  constexpr uint64_t kAcquireTimeoutNanos = 50000000;
  const auto trace_acquire_start = trace::Enabled() ? trace::Now() : 0;
  auto result = vkAcquireNextImageKHR(device, swapchain_->handle(), kAcquireTimeoutNanos,
      acquire_slot ? acquire_slot->ready : VK_NULL_HANDLE,
      acquire_slot ? VK_NULL_HANDLE : acquire_fence_, &index);
  if (trace::Enabled()) trace::Record("acquire_wsi", trace_frame, trace_acquire_start,
      index, trace_generation_, static_cast<int64_t>(result));
  if (timing) frame_timing.acquire_call = Since(acquire_start);
  if (timing && result != VK_SUCCESS)
    std::cerr << "[vk-wsi] acquire result=" << result << " extent="
              << extent().width << 'x' << extent().height << '\n';
  if (result == VK_ERROR_OUT_OF_DATE_KHR) {
    out_of_date_ = true;
    return DeferFrame("acquire out of date");
  }
  if (result == VK_TIMEOUT || result == VK_NOT_READY)
    return DeferFrame("no swapchain image available");
  if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return Fail("Acquire Flutter image", result);
  if (index >= slots_.size()) return Fail("Invalid acquired image index");
  active_ = index;
  gpu_timestamp_active_ = false;
  if (timestamp_valid_bits_) {
    if (acquire_slot) gpu_timestamp_active_ = PrepareGpuTimestamp(slots_[index]);
    else trace::Record("gpu_sample_skipped", trace_frame, 4);
  }
  if (acquire_slot) {
    // The embedder ABI cannot attach a semaphore to Impeller's submissions.
    // Submit an acquisition batch before returning the VkImage. Its ALL_COMMANDS
    // dependency covers subsequent submissions on the same queue, including
    // Impeller's layout transitions. Do not narrow this to color output: the
    // engine may use the image for transfer operations as well.
    const auto submit_start = timing ? Clock::now() : Clock::time_point{};
    result = vkResetFences(device, 1, &acquire_slot->consumed);
    if (result != VK_SUCCESS) return Fail("Reset acquire wait fence", result);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo wait{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    wait.waitSemaphoreCount = 1;
    wait.pWaitSemaphores = &acquire_slot->ready;
    wait.pWaitDstStageMask = &stage;
    if (gpu_timestamp_active_) {
      wait.commandBufferCount = 1;
      wait.pCommandBuffers = &slots_[index].timestamp_begin;
    }
    {
      std::lock_guard<std::mutex> lock(context_.queue_mutex());
      result = vkQueueSubmit(context_.queue(), 1, &wait, acquire_slot->consumed);
    }
    if (timing) frame_timing.acquire_submit = Since(submit_start);
    if (result != VK_SUCCESS) return Fail("Submit acquire semaphore wait", result);
    if (gpu_timestamp_active_) trace::Record("gpu_begin_submitted", trace_frame);
  } else {
    const auto fence_start = timing ? Clock::now() : Clock::time_point{};
    result = vkWaitForFences(device, 1, &acquire_fence_, VK_TRUE, UINT64_MAX);
    if (timing) frame_timing.acquire_fence = Since(fence_start);
    if (result != VK_SUCCESS) return Fail("Wait acquire fence", result);
    result = vkResetFences(device, 1, &acquire_fence_);
    if (result != VK_SUCCESS) return Fail("Reset acquire fence", result);
  }
  if (timing) frame_timing.acquired = Clock::now();
  trace::Record("acquire_end", trace_frame, trace_generation_, active_);
  return FlutterVulkanImage{sizeof(FlutterVulkanImage),
      reinterpret_cast<uint64_t>(swapchain_->images()[active_]), static_cast<uint32_t>(swapchain_->format())};
}

bool ImpellerVulkanBridge::Present(const FlutterVulkanImage& image) {
  const int timing = TimingMode();
  if (timing) frame_timing.present_start = Clock::now();
  trace::Record("present_begin", trace_frame, trace_generation_, active_);
  if (failed() || active_ == UINT32_MAX ||
      image.image != reinterpret_cast<uint64_t>(swapchain_->images()[active_]) ||
      image.format != static_cast<uint32_t>(swapchain_->format())) {
    Fail("Unexpected Flutter present image");
    return false;
  }
  const auto device = context_.device();
  // The pinned engine retains its wrapped texture through this callback.
  // Fail closed if its dispatch path did not hit our image-view tracker.
  if (context_.present_fences() && !HasTrackedImageView(swapchain_->images()[active_])) {
    Fail("Impeller swapchain image view was not tracked");
    return false;
  }
  auto& slot = slots_[active_];
  auto check = [&](VkResult result, const char* op) {
    if (result == VK_SUCCESS) return true;
    Fail(op, result);
    return false;
  };
  const auto fence_start = timing ? Clock::now() : Clock::time_point{};
  if (!check(vkWaitForFences(device, 1, &slot.fence, VK_TRUE, UINT64_MAX), "Wait present fence")) return false;
  if (slot.trace_frame) {
    trace::Record("render_fence_observed", slot.trace_frame);
    ReadGpuTimestamps(slot);
    slot.trace_frame = 0;
  }
  const double present_fence_ms = timing ? Since(fence_start) : 0;
  if (!check(vkResetCommandBuffer(slot.command, 0), "Reset present command")) return false;
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (!check(vkBeginCommandBuffer(slot.command, &begin), "Begin present command")) return false;
  // The pinned GPUSurfaceVulkanImpeller ends in COLOR_ATTACHMENT_OPTIMAL.
  // Impeller's work and this barrier are ordered on the same VkQueue.
  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = swapchain_->images()[active_];
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
  if (gpu_timestamp_active_) {
    vkCmdWriteTimestamp(slot.command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                        slot.timestamps, 1);
  }
  if (!check(vkEndCommandBuffer(slot.command), "End present command") ||
      !check(vkResetFences(device, 1, &slot.fence), "Reset present fence")) return false;
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &slot.command;
  submit.signalSemaphoreCount = 1;
  submit.pSignalSemaphores = &slot.finished;
  const auto handle = swapchain_->handle();
  VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  present.waitSemaphoreCount = 1;
  present.pWaitSemaphores = &slot.finished;
  present.swapchainCount = 1;
  present.pSwapchains = &handle;
  present.pImageIndices = &active_;
  VkFence presentation_fence = VK_NULL_HANDLE;
  VkSwapchainPresentFenceInfoEXT present_fence_info{
      VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
  if (context_.present_fences()) {
    presentation_fence = ObtainPresentFence();
    if (!presentation_fence) { Fail("Allocate presentation fence"); return false; }
    present_fence_info.swapchainCount = 1;
    present_fence_info.pFences = &presentation_fence;
    present.pNext = &present_fence_info;
  }
  // Use the existing trace frame ID, not the image index (which is reused).
  // A zero desired time leaves the existing mailbox scheduling unchanged.
  VkPresentTimeGOOGLE present_time{};
  VkPresentTimesInfoGOOGLE present_times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE};
  if (get_past_presentation_timing_ && trace_frame && trace_frame <= UINT32_MAX) {
    present_time.presentID = static_cast<uint32_t>(trace_frame);
    present_time.desiredPresentTime = 0;
    present_times.swapchainCount = 1;
    present_times.pTimes = &present_time;
    present_times.pNext = present.pNext;
    present.pNext = &present_times;
  }
  uint64_t present_id = 0;
#if defined(VK_KHR_present_id2)
  // Caller-owned storage remains alive until vkQueuePresentKHR returns.
  VkPresentId2KHR ext_id{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR};
  swapchain_->AppendPresentId(present, trace_frame, present_id, ext_id);
#endif
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
  VkPresentTimingInfoEXT ext_timing{VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT};
  VkPresentTimingsInfoEXT ext_timings{VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT};
  swapchain_->AppendPresentTiming(present, present_id, ext_timing, ext_timings);
#endif
  VkResult result;
  double queue_lock_ms = 0, submit_ms = 0, present_ms = 0;
  uint64_t trace_submit_start = 0, trace_submit_end = 0, trace_present_end = 0;
  const auto queue_start = timing ? Clock::now() : Clock::time_point{};
  {
    std::lock_guard<std::mutex> lock(context_.queue_mutex());
    const auto submit_start = timing ? Clock::now() : Clock::time_point{};
    if (timing) queue_lock_ms = Milliseconds(submit_start - queue_start);
    if (trace::Enabled()) trace_submit_start = trace::Now();
    if (!check(vkQueueSubmit(context_.queue(), 1, &submit, slot.fence), "Submit present barrier")) {
      if (presentation_fence) free_present_fences_.push_back(presentation_fence);
      return false;
    }
    if (trace::Enabled()) trace_submit_end = trace::Now();
    const auto present_start = timing ? Clock::now() : Clock::time_point{};
    if (timing) submit_ms = Milliseconds(present_start - submit_start);
    result = vkQueuePresentKHR(context_.queue(), &present);
    if (timing) present_ms = Since(present_start);
    if (trace::Enabled()) trace_present_end = trace::Now();
  }
  if (trace::Enabled()) {
    slot.trace_frame = trace_frame;
    if (gpu_timestamp_active_) slot.gpu_trace_frame = trace_frame;
    trace::Record("present_submit", trace_frame, trace_submit_start, trace_submit_end,
        trace_present_end, static_cast<int64_t>(result));
  }
  if (presentation_fence) {
    // OUT_OF_DATE and SURFACE_LOST still enqueue the presentation wait.
    // Allocation errors leave the fence untouched; DEVICE_LOST is fatal.
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR ||
        result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR) {
      pending_present_fences_.push_back({presentation_fence,
          result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR, trace_frame});
    } else {
      free_present_fences_.push_back(presentation_fence);
    }
  }
  if (timing && result != VK_SUCCESS)
    std::cerr << "[vk-wsi] present result=" << result << " extent="
              << extent().width << 'x' << extent().height
              << " pending_present_fences=" << pending_present_fences_.size() << '\n';
  active_ = UINT32_MAX;
  if (result == VK_ERROR_OUT_OF_DATE_KHR) {
    out_of_date_ = true;
    DeferFrame("present out of date");
    return false;
  }
  if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
    Fail("Present Flutter image", result);
    return false;
  }
  swapchain_->NotePresentAccepted(present_id);
  redraw_requested_.store(false);
  const unsigned number = ++presented_;
  trace::Record("present_accepted", trace_frame, number);
  trace_frame = 0;
  if (timing) {
    const auto end = Clock::now();
    const auto& t = frame_timing;
    const double acquire_ms = Milliseconds(t.acquired - t.start);
    const double engine_ms = Milliseconds(t.present_start - t.acquired);
    const double total_ms = Milliseconds(end - t.start);
    const double interval_ms = t.previous_present == Clock::time_point{} ? 0 :
        Milliseconds(end - t.previous_present);
    frame_timing.previous_present = end;
    if (timing == 2 || total_ms >= 8.0 || interval_ms >= 12.0 ||
        t.acquire_call >= 2.0 || t.acquire_fence >= 2.0 ||
        t.acquire_submit >= 2.0 || !std::strcmp(t.acquire_mode, "pool-fallback") ||
        present_fence_ms >= 2.0 || queue_lock_ms >= 2.0 ||
        submit_ms >= 2.0 || present_ms >= 2.0) {
      std::fprintf(stderr,
          "[vk-frame] t=%.3f mono_ns=%llu frame=%u extent=%ux%u interval=%.3f total=%.3f "
          "acquire=%.3f acquire_call=%.3f acquire_fence=%.3f acquire_submit=%.3f acquire_mode=%s engine=%.3f "
          "present_fence=%.3f barrier_cpu=%.3f queue_lock=%.3f submit=%.3f present=%.3f\n",
          Timestamp(), static_cast<unsigned long long>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(end.time_since_epoch()).count()),
          number, extent().width, extent().height, interval_ms,
          total_ms, acquire_ms, t.acquire_call, t.acquire_fence, t.acquire_submit, t.acquire_mode, engine_ms,
          present_fence_ms, Milliseconds(queue_start - t.present_start) - present_fence_ms,
          queue_lock_ms, submit_ms, present_ms);
    }
  }
  return true;
}

}  // namespace flutter
