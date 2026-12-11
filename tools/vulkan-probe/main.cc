#include "context_vulkan.h"
#include "presentation_probe.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <iostream>
#include <string>

namespace {

// No xdg_toplevel or buffer is committed: this surface is used only for
// querying WSI support. Nothing is displayed or rendered in this probe.
struct WaylandConnection {
  wl_display* display = nullptr;
  wl_registry* registry = nullptr;
  wl_compositor* compositor = nullptr;
  wl_surface* surface = nullptr;

  ~WaylandConnection() {
    if (surface) wl_surface_destroy(surface);
    if (compositor) wl_compositor_destroy(compositor);
    if (registry) wl_registry_destroy(registry);
    if (display) wl_display_disconnect(display);
  }

  static void Global(void* data, wl_registry* registry, uint32_t name,
                     const char* interface, uint32_t version) {
    auto* self = static_cast<WaylandConnection*>(data);
    if (!self->compositor && std::strcmp(interface, wl_compositor_interface.name) == 0) {
      self->compositor = static_cast<wl_compositor*>(
          wl_registry_bind(registry, name, &wl_compositor_interface,
                           std::min(version, 4u)));
    }
  }
  static void GlobalRemove(void*, wl_registry*, uint32_t) {}

  bool Connect() {
    display = wl_display_connect(nullptr);
    if (!display) return false;
    registry = wl_display_get_registry(display);
    if (!registry) return false;
    static const wl_registry_listener listener{Global, GlobalRemove};
    if (wl_registry_add_listener(registry, &listener, this) != 0 ||
        wl_display_roundtrip(display) < 0 || !compositor) return false;
    surface = wl_compositor_create_surface(compositor);
    return surface && wl_display_roundtrip(display) >= 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  bool validation = false;
  std::string gpu;
  bool swapchain = false;
  std::string engine, bundle;
  unsigned frames = 600;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--validation") {
      validation = true;
    } else if (arg.rfind("--engine=", 0) == 0) {
      engine = arg.substr(9);
    } else if (arg.rfind("--bundle=", 0) == 0) {
      bundle = arg.substr(9);
    } else if (arg == "--swapchain") {
      swapchain = true;
    } else if (arg.rfind("--frames=", 0) == 0) {
      try {
        size_t parsed = 0;
        const auto value = arg.substr(9);
        const auto count = std::stoul(value, &parsed);
        if (parsed != value.size() || count == 0 || count > 1000000) return 2;
        frames = static_cast<unsigned>(count);
      } catch (const std::exception&) {
        return 2;
      }
    } else if (arg.rfind("--gpu=", 0) == 0) {
      gpu = arg.substr(6);
    } else {
      std::cerr << "Usage: elinux-vulkan-probe [--validation] [--gpu=NAME] [--swapchain] [--frames=N] [--engine=PATH --bundle=DIR]\n";
      return 2;
    }
  }
  if (!engine.empty() || !bundle.empty()) {
    if (engine.empty() || bundle.empty() || swapchain) return 2;
    return RunFlutterPresentationProbe(gpu, validation, frames, engine, bundle);
  }
  if (swapchain) return RunPresentationProbe(gpu, validation, frames);
  WaylandConnection wayland;
  if (!wayland.Connect()) {
    std::cerr << "Cannot connect to Wayland. Run on the graphical host, not in the build container.\n";
    return 1;
  }
  flutter::ContextVulkan context;
  if (!context.Initialize(wayland.display, wayland.surface, gpu, validation)) return 1;

  VkSurfaceCapabilitiesKHR caps{};
  const auto physical = context.physical_device();
  const auto surface = context.surface();
  if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps) != VK_SUCCESS) return 1;
  std::cout << "Surface image count: " << caps.minImageCount << "..";
  if (caps.maxImageCount) std::cout << caps.maxImageCount;
  else std::cout << "unbounded";
  std::cout << "\nSurface usage flags: 0x" << std::hex << caps.supportedUsageFlags
            << std::dec << '\n';
  uint32_t count = 0;
  if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr) != VK_SUCCESS) return 1;
  std::vector<VkSurfaceFormatKHR> formats(count);
  if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data()) != VK_SUCCESS) return 1;
  formats.resize(count);
  for (const auto& f : formats) {
    std::cout << "Surface format: " << f.format << ", color space: " << f.colorSpace << '\n';
  }
  count = 0;
  if (vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, nullptr) != VK_SUCCESS) return 1;
  std::vector<VkPresentModeKHR> modes(count);
  if (vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes.data()) != VK_SUCCESS) return 1;
  modes.resize(count);
  for (auto mode : modes) std::cout << "Present mode: " << mode << '\n';
  for (const char* extension : context.device_extensions())
    std::cout << "Enabled device extension: " << extension << '\n';
  std::cout << "Vulkan Wayland device probe: PASS (no swapchain or Flutter engine initialized)\n";
  return 0;
}
