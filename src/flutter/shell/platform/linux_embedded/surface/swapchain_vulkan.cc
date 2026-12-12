#include "swapchain_vulkan.h"
#include "../runtime_options.h"
#include "../vulkan_trace.h"

#include <array>
#include <atomic>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace flutter {

SwapchainVulkan::~SwapchainVulkan() {
  if (swapchain_) vkDestroySwapchainKHR(context_.device(), swapchain_, nullptr);
}

bool SwapchainVulkan::Initialize(uint32_t width, uint32_t height,
                                 VkSwapchainKHR old_swapchain,
                                 bool* deferred) {
  if (deferred) *deferred = false;
  if (swapchain_ || !width || !height) return false;
  const auto physical = context_.physical_device();
  const auto surface = context_.surface();
  VkSurfaceCapabilitiesKHR caps{};
  const auto caps_result =
      vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
  if (caps_result != VK_SUCCESS) {
    if (deferred && caps_result == VK_ERROR_OUT_OF_DATE_KHR) *deferred = true;
    else std::cerr << "Query surface capabilities failed: " << caps_result << '\n';
    return false;
  }
  constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if ((caps.supportedUsageFlags & usage) != usage) {
    std::cerr << "Surface lacks color attachment or transfer destination usage\n";
    return false;
  }
  uint32_t count = 0;
  if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr) != VK_SUCCESS || !count)
    return false;
  std::vector<VkSurfaceFormatKHR> formats(count);
  if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data()) != VK_SUCCESS)
    return false;
  formats.resize(count);
  // UNORM with nonlinear sRGB presentation; the renderer supplies encoded SDR.
  // Avoid HDR and sRGB attachment conversions until the Flutter color path is audited.
  for (const auto preferred : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM}) {
    const auto it = std::find_if(formats.begin(), formats.end(), [&](const auto& f) {
      return f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
             (f.format == preferred || f.format == VK_FORMAT_UNDEFINED);
    });
    if (it != formats.end()) {
      format_ = preferred;
      break;
    }
  }
  if (format_ == VK_FORMAT_UNDEFINED) {
    std::cerr << "No supported 8-bit SDR UNORM surface format\n";
    return false;
  }
  extent_ = caps.currentExtent;
  if (extent_.width == UINT32_MAX) {
    extent_.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
    extent_.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
  }
  // A Flutter layer tree can still describe an earlier window size. Do not
  // retire the current swapchain for a frame that cannot fit the WSI extent.
  // The initial probe/runner setup retains its original clamping behavior.
  if (!extent_.width || !extent_.height ||
      (deferred && (extent_.width != width || extent_.height != height))) {
    if (deferred) *deferred = true;
    return false;
  }
  count = std::max(3u, caps.minImageCount);
  if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);
  // FIFO preserves submission order and supports presentation backpressure.
  // Explicit auto retains the previous mailbox-preferred diagnostic policy.
  const char* requested = std::getenv("SONY_VULKAN_PRESENT_MODE");
  const bool automatic = requested && std::strcmp(requested, "auto") == 0;
  const bool mailbox = requested && std::strcmp(requested, "mailbox") == 0;
  const bool fifo = !requested || std::strcmp(requested, "fifo") == 0;
  if (!automatic && !mailbox && !fifo) {
    std::cerr << "Invalid SONY_VULKAN_PRESENT_MODE (expected auto, fifo or mailbox)\n";
    return false;
  }
  VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
  const char* present_mode_name = "FIFO";
  if (!fifo) {
    uint32_t mode_count = 0;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(
            physical, surface, &mode_count, nullptr) != VK_SUCCESS ||
        !mode_count) {
      std::cerr << "Failed to query Vulkan present modes\n";
      return false;
    }
    std::vector<VkPresentModeKHR> modes(mode_count);
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(
            physical, surface, &mode_count, modes.data()) != VK_SUCCESS) {
      std::cerr << "Failed to enumerate Vulkan present modes\n";
      return false;
    }
    modes.resize(mode_count);
    if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) !=
        modes.end()) {
      present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
      present_mode_name = "MAILBOX";
    } else if (mailbox) {
      std::cerr << "Requested Vulkan mailbox present mode is unavailable\n";
      return false;
    }
  }
  VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  for (const auto candidate : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                               VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                               VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
                               VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR}) {
    if (caps.supportedCompositeAlpha & candidate) {
      alpha = candidate;
      break;
    }
  }
  VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  info.surface = surface;
  info.minImageCount = count;
  info.imageFormat = format_;
  info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  info.imageExtent = extent_;
  info.imageArrayLayers = 1;
  info.imageUsage = usage;
  info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  info.preTransform = caps.currentTransform;
  info.compositeAlpha = alpha;
  info.presentMode = present_mode;
  info.clipped = VK_TRUE;
  info.oldSwapchain = old_swapchain;
#if defined(VK_KHR_present_id2) && \
    (defined(VK_EXT_present_timing) || defined(VK_KHR_present_wait2))
  if (context_.present_id2()) {
    auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
        vkGetInstanceProcAddr(context_.instance(), "vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
    VkPhysicalDeviceSurfaceInfo2KHR surface_info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
    surface_info.surface = surface;
    VkSurfaceCapabilitiesPresentId2KHR id_caps{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR};
    VkSurfaceCapabilities2KHR caps2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR};
    caps2.pNext = &id_caps;
#if defined(VK_KHR_present_wait2)
    VkSurfaceCapabilitiesPresentWait2KHR wait_caps{
        VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR};
    if (context_.present_wait2()) id_caps.pNext = &wait_caps;
#endif
#if defined(VK_EXT_present_timing)
    const auto& extensions = context_.device_extensions();
    const bool timing_enabled = std::any_of(extensions.begin(), extensions.end(),
        [](const char* name) { return std::strcmp(name, VK_EXT_PRESENT_TIMING_EXTENSION_NAME) == 0; });
    VkPresentTimingSurfaceCapabilitiesEXT timing_caps{VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT};
    if (timing_enabled) {
      timing_caps.pNext = caps2.pNext;
      caps2.pNext = &timing_caps;
    }
#endif
    const bool queried = query && query(physical, &surface_info, &caps2) == VK_SUCCESS;
#if defined(VK_EXT_present_timing)
    if (timing_enabled && queried && id_caps.presentId2Supported && timing_caps.presentTimingSupported) {
      set_timing_queue_ = reinterpret_cast<PFN_vkSetSwapchainPresentTimingQueueSizeEXT>(
          vkGetDeviceProcAddr(context_.device(), "vkSetSwapchainPresentTimingQueueSizeEXT"));
      get_past_timing_ = reinterpret_cast<PFN_vkGetPastPresentationTimingEXT>(
          vkGetDeviceProcAddr(context_.device(), "vkGetPastPresentationTimingEXT"));
      get_time_domains_ = reinterpret_cast<PFN_vkGetSwapchainTimeDomainPropertiesEXT>(
          vkGetDeviceProcAddr(context_.device(), "vkGetSwapchainTimeDomainPropertiesEXT"));
      get_timing_properties_ = reinterpret_cast<PFN_vkGetSwapchainTimingPropertiesEXT>(
          vkGetDeviceProcAddr(context_.device(), "vkGetSwapchainTimingPropertiesEXT"));
      if (set_timing_queue_ && get_past_timing_ && get_time_domains_) {
        timing_stages_ = timing_caps.presentStageQueries & 0xfu;
        if (timing_stages_) info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT |
                                           VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
      }
    }
    if (timing_enabled) {
      std::cout << "Vulkan EXT present timing surface: id2=" << id_caps.presentId2Supported
                << ", timing=" << timing_caps.presentTimingSupported
                << ", stages=" << timing_stages_ << ", absolute="
                << timing_caps.presentAtAbsoluteTimeSupported << ", relative="
                << timing_caps.presentAtRelativeTimeSupported << '\n';
    }
#endif
#if defined(VK_KHR_present_wait2)
    const bool budget_mode = present_mode == VK_PRESENT_MODE_FIFO_KHR;
    if (context_.present_wait2() && queried && id_caps.presentId2Supported &&
        wait_caps.presentWait2Supported && budget_mode) {
      wait_for_present_ = reinterpret_cast<PFN_vkWaitForPresent2KHR>(
          vkGetDeviceProcAddr(context_.device(), "vkWaitForPresent2KHR"));
      if (wait_for_present_) info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR |
                                           VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
    }
#endif
  }
#endif
  const VkResult result = vkCreateSwapchainKHR(context_.device(), &info, nullptr, &swapchain_);
  if (result != VK_SUCCESS) {
    std::cerr << "Create swapchain failed: " << result << '\n';
    return false;
  }
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
  if (timing_stages_) {
    const auto queue_result = set_timing_queue_(context_.device(), swapchain_, kTimingQueueSize);
    if (queue_result != VK_SUCCESS) timing_stages_ = 0;
    if (timing_stages_) InitializePresentCalibration();
    std::cout << "Vulkan EXT present timing queue: " << queue_result
              << ", capacity=" << kTimingQueueSize << '\n';
    vulkan_trace::Record("ext_timing_caps", 0, timing_stages_, kTimingQueueSize,
                         static_cast<uint64_t>(present_mode), queue_result);
  }
#endif
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  if (context_.present_wait2()) {
    if (RendererVerbose()) {
      std::cout << "Vulkan present budget surface: "
                << (wait_for_present_ ? "2 (soft limit)" : "unavailable (ordinary presentation)") << '\n';
    }
    vulkan_trace::Record("present_budget_caps", 0, wait_for_present_ ? 2 : 0,
                         extent_.width, extent_.height);
  }
#endif
  if (vkGetSwapchainImagesKHR(context_.device(), swapchain_, &count, nullptr) != VK_SUCCESS || !count)
    return false;
  images_.resize(count);
  if (vkGetSwapchainImagesKHR(context_.device(), swapchain_, &count, images_.data()) != VK_SUCCESS)
    return false;
  images_.resize(count);
  if (RendererVerbose()) {
    std::cout << "Swapchain: " << extent_.width << 'x' << extent_.height << ", "
              << images_.size() << " images, format " << format_ << ", "
              << present_mode_name << '\n';
  }
  return true;
}

#if defined(VK_KHR_present_id2)
void SwapchainVulkan::AppendPresentId(VkPresentInfoKHR& present, uint64_t trace_frame,
                                     uint64_t& present_id, VkPresentId2KHR& id) {
  bool needed = false;
#if defined(VK_KHR_present_wait2)
  needed = wait_for_present_ != nullptr;
#endif
#if defined(VK_EXT_present_timing)
  needed = needed || timing_stages_ != 0;
#endif
  if (!needed) return;
  // Trace enablement is fixed for the process. Preserve the diagnostic frame
  // namespace when tracing; otherwise allocate IDs locally to the swapchain.
  present_id = trace_frame ? trace_frame : ++present_sequence_;
  id.swapchainCount = 1;
  id.pPresentIds = &present_id;
  id.pNext = present.pNext;
  present.pNext = &id;
}
#endif

bool SwapchainVulkan::HasPendingPresentBudget() const {
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  return wait_for_present_ && present_budget_.WaitId() != 0;
#else
  return false;
#endif
}

VkResult SwapchainVulkan::WaitForPresentBudget(uint64_t frame,
                                             uint64_t timeout_ns) {
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  if (wait_for_present_) {
    const auto id = present_budget_.WaitId();
    if (id) {
      VkPresentWait2InfoKHR info{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR};
      info.presentId = id;
      // Bound the requested wait. On timeout the bridge continues through
      // normal acquisition, so this is deliberately not a strict queue cap.
      info.timeout = timeout_ns;
      const bool tracing = vulkan_trace::Enabled();
      const auto before = tracing ? vulkan_trace::Now() : 0;
      const auto result = wait_for_present_(context_.device(), swapchain_, &info);
      if (tracing) {
        vulkan_trace::Record("present_budget_wait", frame, id, before,
                             vulkan_trace::Now(), static_cast<int64_t>(result));
      }
      if (result == VK_SUCCESS) present_budget_.Completed(id);
      return result;
    }
  }
#else
  (void)frame;
  (void)timeout_ns;
#endif
  return VK_SUCCESS;
}

void SwapchainVulkan::NotePresentAccepted(uint64_t id) {
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  if (wait_for_present_ && id) present_budget_.Accepted(id);
#else
  (void)id;
#endif
}

// Timing state is per swapchain generation. Calls are made by the existing
// raster-thread collection path, or after the engine has stopped.
void SwapchainVulkan::ReadPresentTiming() const {
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
  if (!timing_stages_ || timing_failed_) return;
  if (pending_timing_) {
    // No partial reports and no waits. Reserve enough space for all four
    // defined stages, regardless of the surface's current capabilities.
    constexpr uint32_t kBatch = 16;
    std::array<VkPastPresentationTimingEXT, kBatch> results{};
    std::array<std::array<VkPresentStageTimeEXT, 4>, kBatch> stages{};
    for (uint32_t i = 0; i < kBatch; ++i) {
      results[i].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
      results[i].presentStageCount = stages[i].size();
      results[i].pPresentStages = stages[i].data();
    }
    VkPastPresentationTimingInfoEXT query{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT};
    query.swapchain = swapchain_;
    query.flags = VK_PAST_PRESENTATION_TIMING_ALLOW_OUT_OF_ORDER_RESULTS_BIT_EXT;
    VkPastPresentationTimingPropertiesEXT properties{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT};
    properties.presentationTimingCount = results.size();
    properties.pPresentationTimings = results.data();
    const auto before = vulkan_trace::Now();
    const auto result = get_past_timing_(context_.device(), &query, &properties);
    vulkan_trace::Record("ext_timing_query", 0, before, vulkan_trace::Now(),
                         properties.presentationTimingCount, result);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE && result != VK_NOT_READY) {
      timing_failed_ = true;
      return;
    }
    if (result == VK_SUCCESS || result == VK_INCOMPLETE) {
      for (uint32_t i = 0; i < properties.presentationTimingCount; ++i) {
        const auto& report = results[i];
        vulkan_trace::Record("ext_timing_report", report.presentId, report.reportComplete,
                             report.presentStageCount, report.timeDomain, report.timeDomainId);
        for (uint32_t j = 0; j < report.presentStageCount; ++j) {
          const auto& stage = report.pPresentStages[j];
          vulkan_trace::Record("ext_timing_stage", report.presentId, stage.stage,
                               stage.time, report.timeDomain, report.timeDomainId);
        }
        if (report.reportComplete) {
          auto slot = std::find(pending_ids_.begin(), pending_ids_.end(), report.presentId);
          if (report.presentId && slot != pending_ids_.end()) {
            *slot = 0;
            --pending_timing_;
          } else {
            vulkan_trace::Record("ext_timing_unmatched", report.presentId,
                                 timing_generation_, pending_timing_);
          }
        }
        vulkan_trace::Record("ext_timing_completed", report.presentId,
                             timing_generation_, properties.timeDomainsCounter,
                             pending_timing_, report.reportComplete);
      }
      if (properties.timeDomainsCounter != time_domains_counter_) {
        timing_domain_ready_ = false;
      }
      if (properties.timingPropertiesCounter != timing_properties_counter_) {
        timing_properties_ready_ = false;
      }
    }
  }
  if (!timing_domain_ready_) RefreshTimingDomain();
  const uint64_t now = vulkan_trace::Now();
  CalibratePresentStages(now);
  // A counter change triggers immediate refresh; periodically query as well
  // to detect late initialization and output changes during active rendering.
  constexpr uint64_t kRefreshPeriodNs = 250000000;
  if (get_timing_properties_ && (!timing_properties_ready_ ||
      now - last_refresh_ns_ >= kRefreshPeriodNs)) {
    last_refresh_ns_ = now;
    VkSwapchainTimingPropertiesEXT properties{VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT};
    uint64_t counter = 0;
    if (get_timing_properties_(context_.device(), swapchain_, &properties, &counter) == VK_SUCCESS) {
      timing_properties_counter_ = counter;
      timing_properties_ready_ = true;
      vulkan_trace::Record("ext_timing_refresh", 0, properties.refreshDuration,
                           properties.refreshInterval, counter);
      vulkan_trace::Record("ext_refresh_generation", timing_generation_,
                           properties.refreshDuration, properties.refreshInterval, counter);
    }
  }
#endif
}

#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
void SwapchainVulkan::InitializePresentCalibration() {
  static std::atomic<uint64_t> next_generation{0};
  timing_generation_ = ++next_generation;
  vulkan_trace::Record("ext_timing_generation", timing_generation_, extent_.width, extent_.height);
  // The EXT timing path already requires KHR calibrated timestamps. A host
  // monotonic domain is optional; check it before issuing a calibration.
  auto domains = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR>(
      vkGetInstanceProcAddr(context_.instance(), "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR"));
  auto calibrate = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(
      vkGetDeviceProcAddr(context_.device(), "vkGetCalibratedTimestampsKHR"));
  uint32_t count = 0;
  if (domains && calibrate && domains(context_.physical_device(), &count, nullptr) == VK_SUCCESS && count) {
    std::vector<VkTimeDomainKHR> supported(count);
    if (domains(context_.physical_device(), &count, supported.data()) == VK_SUCCESS &&
        std::find(supported.begin(), supported.begin() + count,
                  VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) != supported.begin() + count) {
      calibrate_present_ = calibrate;
    }
  }
  vulkan_trace::Record("ext_calibration_caps", timing_generation_, calibrate_present_ != nullptr);
}

void SwapchainVulkan::CalibratePresentStages(uint64_t now) const {
  if (!calibrate_present_ || !timing_domain_ready_) return;
  constexpr uint64_t kCalibrationPeriodNs = 250000000;
  if (last_calibration_ns_ && now - last_calibration_ns_ < kCalibrationPeriodNs) return;
  last_calibration_ns_ = now;
  vulkan_trace::Record("ext_calibration_scope", timing_generation_, timing_domain_,
                       timing_domain_id_, time_domains_counter_);
  // Host monotonic is already in trace units. For opaque clocks Vulkan
  // specifies nanoseconds, not device ticks; do not apply timestampPeriod.
  if (timing_domain_ == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) return;
  if (timing_domain_ != VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT &&
      timing_domain_ != VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT) return;
  const bool stage_local = timing_domain_ == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT;
  for (uint32_t bit = 1; bit <= 8; bit <<= 1) {
    if (!(timing_stages_ & bit)) continue;
    const auto stage = stage_local ? bit : 0u;
    VkSwapchainCalibratedTimestampInfoEXT scope{
        VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT};
    scope.swapchain = swapchain_;
    scope.presentStage = stage;
    scope.timeDomainId = timing_domain_id_;
    VkCalibratedTimestampInfoKHR infos[2] = {
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR},
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}};
    infos[0].pNext = &scope;
    infos[0].timeDomain = timing_domain_;
    infos[1].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
    uint64_t stamps[2] = {}, deviation = 0;
    const auto before = vulkan_trace::Now();
    const auto result = calibrate_present_(context_.device(), 2, infos, stamps, &deviation);
    const auto after = vulkan_trace::Now();
    vulkan_trace::Record("ext_calibration_query", timing_generation_, stage,
                         before, after, result);
    // Record valid samples with the reported error, even if the deviation
    // is large. The offline analyzer can reject them without guessing.
    if (result == VK_SUCCESS && stamps[0] && stamps[1] && deviation) {
      vulkan_trace::Record("ext_stage_calibration", timing_generation_, stage,
                           stamps[0], stamps[1], deviation);
    } else {
      vulkan_trace::Record("ext_calibration_missing", timing_generation_, stage,
                           stamps[0], stamps[1], result);
    }
    if (!stage_local) break;
  }
}

void SwapchainVulkan::RefreshTimingDomain() const {
  VkSwapchainTimeDomainPropertiesEXT properties{VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT};
  uint64_t counter = 0;
  if (get_time_domains_(context_.device(), swapchain_, &properties, &counter) != VK_SUCCESS ||
      !properties.timeDomainCount) return;
  std::vector<VkTimeDomainKHR> domains(properties.timeDomainCount);
  std::vector<uint64_t> ids(properties.timeDomainCount);
  properties.pTimeDomains = domains.data();
  properties.pTimeDomainIds = ids.data();
  if (get_time_domains_(context_.device(), swapchain_, &properties, &counter) != VK_SUCCESS ||
      !properties.timeDomainCount) return;
  // Prefer the exact Linux trace clock, not MONOTONIC_RAW. If unavailable,
  // preserve the opaque domain with every report; never assume its epoch.
  uint32_t chosen = 0;
  for (uint32_t i = 0; i < properties.timeDomainCount; ++i) {
    vulkan_trace::Record("ext_timing_domain", 0, domains[i], ids[i], counter);
    if (domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) chosen = i;
    else if (domains[i] == VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT &&
             domains[chosen] != VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) chosen = i;
  }
  timing_domain_ = domains[chosen];
  timing_domain_id_ = ids[chosen];
  last_calibration_ns_ = 0;
  time_domains_counter_ = counter;
  timing_domain_ready_ = true;
  vulkan_trace::Record("ext_timing_domain_selected", 0, domains[chosen], timing_domain_id_, counter);
}

void SwapchainVulkan::AppendPresentTiming(VkPresentInfoKHR& present, uint64_t frame,
    VkPresentTimingInfoEXT& timing, VkPresentTimingsInfoEXT& timings) {
  if (!timing_stages_ || !frame) return;
  if (timing_failed_ || !timing_domain_ready_ || pending_timing_ >= kTimingQueueSize - 1) {
    vulkan_trace::Record("ext_timing_skipped", frame, pending_timing_,
                         timing_domain_ready_, timing_failed_);
    return;
  }
  timing.presentStageQueries = timing_stages_;
  timing.timeDomainId = timing_domain_id_;
  timings.swapchainCount = 1;
  timings.pTimingInfos = &timing;
  timings.pNext = present.pNext;
  present.pNext = &timings;
  // Conservatively reserve before calling vkQueuePresentKHR. A failed or
  // unreported present can reduce diagnostic capacity, never block rendering.
  auto slot = std::find(pending_ids_.begin(), pending_ids_.end(), 0u);
  // The bounded count above guarantees a free slot. Do not allocate per frame.
  *slot = frame;
  ++pending_timing_;
  vulkan_trace::Record("ext_timing_requested", frame, timing_stages_, timing_domain_id_, pending_timing_);
  vulkan_trace::Record("ext_timing_request_scope", frame, timing_generation_,
                       timing_domain_id_, time_domains_counter_, pending_timing_);
}
#endif

}  // namespace flutter
