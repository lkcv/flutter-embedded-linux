#include "context_vulkan.h"
#include "../runtime_options.h"

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <utility>

namespace flutter {
namespace {

bool Check(VkResult result, const char* operation) {
  if (result == VK_SUCCESS) return true;
  std::cerr << operation << " failed: VkResult " << result << '\n';
  return false;
}

bool HasExtension(const std::vector<VkExtensionProperties>& extensions,
                  const char* name) {
  return std::any_of(extensions.begin(), extensions.end(), [&](const auto& e) {
    return std::strcmp(e.extensionName, name) == 0;
  });
}

VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT,
    VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
  std::cerr << "[Vulkan validation] " << data->pMessage << '\n';
  return VK_FALSE;
}

bool SupportsFormat(VkPhysicalDevice device, VkFormat format,
                    VkFormatFeatureFlags flags) {
  VkFormatProperties properties{};
  vkGetPhysicalDeviceFormatProperties(device, format, &properties);
  return (properties.optimalTilingFeatures & flags) == flags;
}

int DeviceScore(VkPhysicalDeviceType type) {
  switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 2;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 1;
    default: return 0;
  }
}

}  // namespace

ContextVulkan::~ContextVulkan() { Reset(); }

void ContextVulkan::Reset() {
  // Shutdown only. Never wait for the whole device in a frame loop.
  if (device_) {
    vkDeviceWaitIdle(device_);
    vkDestroyDevice(device_, nullptr);
  }
  if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
  if (debug_messenger_) {
    auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
    if (destroy) destroy(instance_, debug_messenger_, nullptr);
  }
  if (instance_) vkDestroyInstance(instance_, nullptr);
  device_ = VK_NULL_HANDLE;
  queue_ = VK_NULL_HANDLE;
  surface_ = VK_NULL_HANDLE;
  instance_ = VK_NULL_HANDLE;
  physical_device_ = VK_NULL_HANDLE;
  debug_messenger_ = VK_NULL_HANDLE;
  queue_family_ = UINT32_MAX;
}

bool ContextVulkan::Initialize(wl_display* display, wl_surface* surface,
                               const std::string& gpu_filter, bool validation,
                               bool request_present_fences) {
  if (instance_ || !display || !surface) return false;
  uint32_t loader_version = 0;
  if (!Check(vkEnumerateInstanceVersion(&loader_version), "Vulkan loader version") ||
      loader_version < VK_API_VERSION_1_3) {
    std::cerr << "Vulkan 1.3 loader required\n";
    return false;
  }
  uint32_t count = 0;
  if (!Check(vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr),
             "Enumerate instance extensions")) return false;
  std::vector<VkExtensionProperties> instance_exts(count);
  if (!Check(vkEnumerateInstanceExtensionProperties(nullptr, &count, instance_exts.data()),
             "Read instance extensions")) return false;
  instance_exts.resize(count);
  instance_extensions_ = {VK_KHR_SURFACE_EXTENSION_NAME,
                          VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
  if (validation) instance_extensions_.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
  // Preserve the runner/probe distinction independently of the fence override.
  const bool default_budget = request_present_fences;
  // Only the Impeller bridge supplies presentation fences. The original
  // standalone clear probe intentionally continues using basic WSI.
  const char* fence_override = std::getenv("SONY_VULKAN_PRESENT_FENCES");
  if (fence_override && std::strcmp(fence_override, "0") == 0)
    request_present_fences = false;
  bool khr_maintenance = false, ext_maintenance = false;
  if (request_present_fences && HasExtension(instance_exts,
      VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
    khr_maintenance = HasExtension(instance_exts, "VK_KHR_surface_maintenance1");
    ext_maintenance = HasExtension(instance_exts, "VK_EXT_surface_maintenance1");
    if (khr_maintenance || ext_maintenance)
      instance_extensions_.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    if (khr_maintenance) instance_extensions_.push_back("VK_KHR_surface_maintenance1");
    if (ext_maintenance) instance_extensions_.push_back("VK_EXT_surface_maintenance1");
  }
  const char* timing_request = std::getenv("SONY_VULKAN_PRESENT_TIMING");
  const char* timing_correlation = std::getenv("SONY_VULKAN_CORRELATION");
  const char* timing_trace = std::getenv("SONY_VULKAN_TRACE");
  const bool request_correlation = timing_correlation &&
      std::strcmp(timing_correlation, "1") == 0 && timing_trace && *timing_trace;
  const bool request_timing = request_correlation && timing_request &&
      std::strcmp(timing_request, "1") == 0;
  const char* budget = std::getenv("SONY_VULKAN_PRESENT_BUDGET");
  const bool request_budget = budget ? std::strcmp(budget, "2") == 0
                                     : default_budget;
  if ((request_timing || request_budget) && HasExtension(instance_exts,
      VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
    // Compare strings rather than pointer identity (maintenance may already
    // have enabled the same instance extension).
    const auto already = std::any_of(instance_extensions_.begin(), instance_extensions_.end(),
        [](const char* name) { return std::strcmp(name, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0; });
    if (!already) instance_extensions_.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
  }
  for (const char* name : instance_extensions_) {
    if (!HasExtension(instance_exts, name)) {
      std::cerr << "Missing instance extension: " << name << '\n';
      return false;
    }
  }
  const char* layer = "VK_LAYER_KHRONOS_validation";
  if (validation) {
    count = 0;
    if (!Check(vkEnumerateInstanceLayerProperties(&count, nullptr), "Enumerate layers")) return false;
    std::vector<VkLayerProperties> layers(count);
    if (!Check(vkEnumerateInstanceLayerProperties(&count, layers.data()), "Read layers")) return false;
    layers.resize(count);
    if (std::none_of(layers.begin(), layers.end(), [&](const auto& l) {
          return std::strcmp(l.layerName, layer) == 0;
        })) {
      std::cerr << "Validation requested but VK_LAYER_KHRONOS_validation is unavailable\n";
      return false;
    }
  }
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "Flutter eLinux Wayland";
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  create.pApplicationInfo = &app;
  create.enabledExtensionCount = static_cast<uint32_t>(instance_extensions_.size());
  create.ppEnabledExtensionNames = instance_extensions_.data();
  create.enabledLayerCount = validation ? 1 : 0;
  create.ppEnabledLayerNames = validation ? &layer : nullptr;
  VkDebugUtilsMessengerCreateInfoEXT debug{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
  if (validation) {
    debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    debug.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    debug.pfnUserCallback = DebugCallback;
    create.pNext = &debug;
  }
  if (!Check(vkCreateInstance(&create, nullptr, &instance_), "Create instance")) return false;
  if (validation) {
    auto make = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
    if (!make || !Check(make(instance_, &debug, nullptr, &debug_messenger_),
                        "Create debug messenger")) return false;
  }
  VkWaylandSurfaceCreateInfoKHR surface_info{VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR};
  surface_info.display = display;
  surface_info.surface = surface;
  if (!Check(vkCreateWaylandSurfaceKHR(instance_, &surface_info, nullptr, &surface_),
             "Create Wayland Vulkan surface")) return false;

  count = 0;
  if (!Check(vkEnumeratePhysicalDevices(instance_, &count, nullptr), "Enumerate GPUs") || !count) return false;
  std::vector<VkPhysicalDevice> devices(count);
  if (!Check(vkEnumeratePhysicalDevices(instance_, &count, devices.data()), "Read GPUs")) return false;
  devices.resize(count);
  int best_score = -1;
  const char* maintenance_extension = nullptr;
  std::vector<VkExtensionProperties> selected_extensions;
  for (auto candidate : devices) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(candidate, &props);
    if (RendererVerbose()) {
      std::cout << "GPU: " << props.deviceName << " (Vulkan "
                << VK_VERSION_MAJOR(props.apiVersion) << '.'
                << VK_VERSION_MINOR(props.apiVersion) << '.'
                << VK_VERSION_PATCH(props.apiVersion) << ")\n";
    }
    if (props.apiVersion < VK_API_VERSION_1_3 ||
        props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
        (!gpu_filter.empty() && std::string(props.deviceName).find(gpu_filter) == std::string::npos)) continue;
    uint32_t n = 0;
    if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &n, nullptr) != VK_SUCCESS) continue;
    std::vector<VkExtensionProperties> exts(n);
    if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &n, exts.data()) != VK_SUCCESS) continue;
    exts.resize(n);
    if (!HasExtension(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
    if (!SupportsFormat(candidate, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
        (!SupportsFormat(candidate, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
         !SupportsFormat(candidate, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))) continue;
    n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, families.data());
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
      VkBool32 present = VK_FALSE;
      const auto required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
      if (families[i].queueCount && (families[i].queueFlags & required) == required &&
          vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface_, &present) == VK_SUCCESS && present) {
        family = i;
        break;
      }
    }
    if (family == UINT32_MAX) continue;
    uint32_t formats = 0, modes = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(candidate, surface_, &formats, nullptr) != VK_SUCCESS || !formats ||
        vkGetPhysicalDeviceSurfacePresentModesKHR(candidate, surface_, &modes, nullptr) != VK_SUCCESS || !modes) continue;
    const int score = DeviceScore(props.deviceType);
    if (score <= best_score) continue;
    best_score = score;
    physical_device_ = candidate;
    properties_ = props;
    queue_family_ = family;
    device_extensions_ = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    maintenance_extension = nullptr;
    if (khr_maintenance && HasExtension(exts, "VK_KHR_swapchain_maintenance1"))
      maintenance_extension = "VK_KHR_swapchain_maintenance1";
    else if (ext_maintenance && HasExtension(exts, "VK_EXT_swapchain_maintenance1"))
      maintenance_extension = "VK_EXT_swapchain_maintenance1";
    if (HasExtension(exts, VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME))
      device_extensions_.push_back(VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
    if (HasExtension(exts, "VK_KHR_portability_subset"))
      device_extensions_.push_back("VK_KHR_portability_subset");
    selected_extensions = std::move(exts);
  }
  if (!physical_device_) {
    std::cerr << "No suitable hardware Vulkan 1.3 device with a shared graphics/compute/present queue\n";
    return false;
  }

  // Clock calibration and legacy display timing are diagnostic-only. The
  // newer present timing path below separately negotiates its features.
  if (request_correlation) {
    const auto has = [&](const char* name) {
      return HasExtension(selected_extensions, name);
    };
    if (has("VK_KHR_calibrated_timestamps"))
      device_extensions_.push_back("VK_KHR_calibrated_timestamps");
    else if (has("VK_EXT_calibrated_timestamps"))
      device_extensions_.push_back("VK_EXT_calibrated_timestamps");
    if (has(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME))
      device_extensions_.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    for (const char* name : {"VK_KHR_calibrated_timestamps",
                             "VK_EXT_calibrated_timestamps",
                             "VK_GOOGLE_display_timing",
                             "VK_EXT_present_timing",
                             "VK_KHR_present_id2", "VK_KHR_present_wait2",
                             "VK_KHR_present_id", "VK_KHR_present_wait"}) {
      std::cout << "Vulkan timing capability: " << name << " = "
                << (has(name) ? "advertised" : "unavailable") << '\n';
    }
  }

  VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  VkPhysicalDeviceVulkan11Features supported11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  VkPhysicalDeviceVulkan12Features supported12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceVulkan13Features supported13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  supported.pNext = &supported11;
  supported11.pNext = &supported12;
  supported12.pNext = &supported13;
  VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT supported_maintenance{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
  if (maintenance_extension) supported13.pNext = &supported_maintenance;
#if defined(VK_KHR_present_id2) && \
    (defined(VK_EXT_present_timing) || defined(VK_KHR_present_wait2))
  const bool id_candidate =
      HasExtension(instance_exts, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&
      HasExtension(selected_extensions, VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
  VkPhysicalDevicePresentId2FeaturesKHR supported_id2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
  bool need_id = false;
#if defined(VK_EXT_present_timing)
  const bool timing_candidate = request_timing && id_candidate &&
      HasExtension(selected_extensions, "VK_KHR_calibrated_timestamps") &&
      HasExtension(selected_extensions, VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
  VkPhysicalDevicePresentTimingFeaturesEXT supported_timing{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT};
  need_id = timing_candidate;
#endif
#if defined(VK_KHR_present_wait2)
  const bool wait_candidate = request_budget && id_candidate &&
      HasExtension(selected_extensions, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
  VkPhysicalDevicePresentWait2FeaturesKHR supported_wait{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR};
  need_id = need_id || wait_candidate;
#endif
  if (need_id) {
    supported_id2.pNext = supported13.pNext;
    supported13.pNext = &supported_id2;
  }
#if defined(VK_EXT_present_timing)
  if (timing_candidate) {
    supported_timing.pNext = supported13.pNext;
    supported13.pNext = &supported_timing;
  }
#endif
#if defined(VK_KHR_present_wait2)
  if (wait_candidate) {
    supported_wait.pNext = supported13.pNext;
    supported13.pNext = &supported_wait;
  }
#endif
#endif
  vkGetPhysicalDeviceFeatures2(physical_device_, &supported);

  // Match the optional features used by Flutter 3.50.0 Impeller on Linux.
  // Don't advertise optional device extensions that need feature structs we
  // have not enabled. Additional plugin requirements will be negotiated before
  // device creation in a later patch.
  enabled_features_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  auto& f = enabled_features_.features;
  f.fillModeNonSolid = supported.features.fillModeNonSolid;
  f.samplerAnisotropy = supported.features.samplerAnisotropy;
  f.textureCompressionETC2 = supported.features.textureCompressionETC2;
  f.textureCompressionASTC_LDR = supported.features.textureCompressionASTC_LDR;
  f.textureCompressionBC = supported.features.textureCompressionBC;
  features11_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  features11_.uniformAndStorageBuffer16BitAccess = supported11.uniformAndStorageBuffer16BitAccess;
  features11_.samplerYcbcrConversion = supported11.samplerYcbcrConversion;
  features12_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  features12_.timelineSemaphore = supported12.timelineSemaphore;
  features13_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  features13_.synchronization2 = supported13.synchronization2;
  enabled_features_.pNext = &features11_;
  features11_.pNext = &features12_;
  features12_.pNext = &features13_;
  if (maintenance_extension && supported_maintenance.swapchainMaintenance1) {
    maintenance1_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    maintenance1_.swapchainMaintenance1 = VK_TRUE;
    features13_.pNext = &maintenance1_;
    device_extensions_.push_back(maintenance_extension);
  }
#if defined(VK_KHR_present_id2) && \
    (defined(VK_EXT_present_timing) || defined(VK_KHR_present_wait2))
  bool enable_id = false;
#if defined(VK_EXT_present_timing)
  const bool enable_timing = timing_candidate && supported_id2.presentId2 &&
      supported_timing.presentTiming;
  enable_id = enable_timing;
#endif
#if defined(VK_KHR_present_wait2)
  const bool enable_wait = wait_candidate && supported_id2.presentId2 &&
      supported_wait.presentWait2;
  enable_id = enable_id || enable_wait;
#endif
  if (enable_id) {
    present_id2_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
    present_id2_.presentId2 = VK_TRUE;
    present_id2_.pNext = features13_.pNext;
    features13_.pNext = &present_id2_;
    device_extensions_.push_back(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
  }
#endif
#if defined(VK_EXT_present_timing) && defined(VK_KHR_present_id2)
  if (enable_timing) {
    present_timing_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT};
    present_timing_.presentTiming = VK_TRUE;
    // Presentation timing is observational only. Neither absolute nor
    // relative targets are enabled; ordinary FIFO owns presentation order.
    present_timing_.pNext = features13_.pNext;
    features13_.pNext = &present_timing_;
    device_extensions_.push_back(VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
  }
  if (request_timing) {
    std::cout << "Vulkan EXT present timing device: "
              << (present_timing_.presentTiming ? "enabled" : "unavailable")
              << "; absolute=" << supported_timing.presentAtAbsoluteTime
              << ", relative=" << supported_timing.presentAtRelativeTime
              << ", absolute_enabled=0\n";
  }
#else
  if (request_timing) std::cout << "Vulkan EXT present timing: headers unavailable\n";
#endif
#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
  if (enable_wait) {
    present_wait2_ = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR};
    present_wait2_.presentWait2 = VK_TRUE;
    present_wait2_.pNext = features13_.pNext;
    features13_.pNext = &present_wait2_;
    device_extensions_.push_back(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
  }
  if (request_budget) {
    if (RendererVerbose()) {
      std::cout << "Vulkan present budget device: "
                << (present_wait2_.presentWait2 ? "enabled" : "unavailable (ordinary FIFO)") << '\n';
    }
  }
#else
  if (request_budget && RendererVerbose())
    std::cout << "Vulkan present budget: headers unavailable\n";
#endif
  const float priority = 1.0f;
  VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  queue_info.queueFamilyIndex = queue_family_;
  queue_info.queueCount = 1;
  queue_info.pQueuePriorities = &priority;
  VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  device_info.pNext = &enabled_features_;
  device_info.queueCreateInfoCount = 1;
  device_info.pQueueCreateInfos = &queue_info;
  device_info.enabledExtensionCount = static_cast<uint32_t>(device_extensions_.size());
  device_info.ppEnabledExtensionNames = device_extensions_.data();
  if (!Check(vkCreateDevice(physical_device_, &device_info, nullptr, &device_), "Create logical device")) return false;
  vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
  if (RendererVerbose()) {
    std::cout << "Selected GPU: " << properties_.deviceName << '\n'
              << "Graphics/compute/present family: " << queue_family_ << '\n'
              << "Timeline semaphores: " << features12_.timelineSemaphore << '\n'
              << "Synchronization2: " << features13_.synchronization2 << '\n'
              << "16-bit uniform/storage: " << features11_.uniformAndStorageBuffer16BitAccess << '\n'
              << "Sampler anisotropy: " << f.samplerAnisotropy << '\n';
  }
  if (request_present_fences) {
    if (RendererVerbose()) {
      std::cout << "Vulkan present fences: "
                << (present_fences() ? maintenance_extension : "unavailable (legacy retirement)")
                << '\n';
    }
  }
  return queue_ != VK_NULL_HANDLE;
}

}  // namespace flutter
