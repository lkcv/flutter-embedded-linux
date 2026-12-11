#include "presentation_probe.h"
#include "flutter_probe.h"

#include "context_vulkan.h"
#include "swapchain_vulkan.h"
#include "xdg-shell-client-protocol.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <poll.h>

namespace {

// Probe-only window. The integrated renderer will use Sony's existing window.
struct Window {
  wl_display* display = nullptr;
  wl_registry* registry = nullptr;
  wl_compositor* compositor = nullptr;
  wl_surface* surface = nullptr;
  xdg_wm_base* shell = nullptr;
  xdg_surface* role = nullptr;
  xdg_toplevel* toplevel = nullptr;
  uint32_t width = 1100, height = 800;
  uint32_t pending_width = width, pending_height = height;
  bool configured = false, closed = false;

  ~Window() {
    if (toplevel) xdg_toplevel_destroy(toplevel);
    if (role) xdg_surface_destroy(role);
    if (surface) wl_surface_destroy(surface);
    if (shell) xdg_wm_base_destroy(shell);
    if (compositor) wl_compositor_destroy(compositor);
    if (registry) wl_registry_destroy(registry);
    if (display) wl_display_disconnect(display);
  }
  static void Global(void* data, wl_registry* registry, uint32_t name,
                     const char* interface, uint32_t version) {
    auto& w = *static_cast<Window*>(data);
    if (!w.compositor && std::strcmp(interface, wl_compositor_interface.name) == 0)
      w.compositor = static_cast<wl_compositor*>(wl_registry_bind(
          registry, name, &wl_compositor_interface, std::min(version, 4u)));
    if (!w.shell && std::strcmp(interface, xdg_wm_base_interface.name) == 0)
      w.shell = static_cast<xdg_wm_base*>(wl_registry_bind(
          registry, name, &xdg_wm_base_interface, 1));
  }
  static void GlobalRemove(void*, wl_registry*, uint32_t) {}
  static void Ping(void*, xdg_wm_base* base, uint32_t serial) {
    xdg_wm_base_pong(base, serial);
  }
  static void Configure(void* data, xdg_surface* role, uint32_t serial) {
    auto& w = *static_cast<Window*>(data);
    xdg_surface_ack_configure(role, serial);
    w.width = w.pending_width;
    w.height = w.pending_height;
    w.configured = true;
  }
  static void Resize(void* data, xdg_toplevel*, int32_t width, int32_t height, wl_array*) {
    auto& w = *static_cast<Window*>(data);
    if (width > 0) w.pending_width = static_cast<uint32_t>(width);
    if (height > 0) w.pending_height = static_cast<uint32_t>(height);
  }
  static void Close(void* data, xdg_toplevel*) {
    static_cast<Window*>(data)->closed = true;
  }
  bool Open(bool fixed_size = false) {
    display = wl_display_connect(nullptr);
    if (!display) return false;
    registry = wl_display_get_registry(display);
    static const wl_registry_listener registry_listener{Global, GlobalRemove};
    if (!registry || wl_registry_add_listener(registry, &registry_listener, this) != 0 ||
        wl_display_roundtrip(display) < 0 || !compositor || !shell) return false;
    static const xdg_wm_base_listener shell_listener{Ping};
    xdg_wm_base_add_listener(shell, &shell_listener, this);
    surface = wl_compositor_create_surface(compositor);
    if (!surface) return false;
    role = xdg_wm_base_get_xdg_surface(shell, surface);
    if (!role) return false;
    static const xdg_surface_listener surface_listener{Configure};
    xdg_surface_add_listener(role, &surface_listener, this);
    toplevel = xdg_surface_get_toplevel(role);
    if (!toplevel) return false;
    // Bound xdg-shell v1: later listener events are not emitted.
    static const xdg_toplevel_listener top_listener{Resize, Close};
    xdg_toplevel_add_listener(toplevel, &top_listener, this);
    xdg_toplevel_set_title(toplevel, "Sony Vulkan presentation probe");
    xdg_toplevel_set_app_id(toplevel, "com.lkcv.vulkan-probe");
    if (fixed_size) {
      xdg_toplevel_set_min_size(toplevel, width, height);
      xdg_toplevel_set_max_size(toplevel, width, height);
      xdg_toplevel_set_title(toplevel, "Sony Impeller Vulkan probe");
    }
    wl_surface_commit(surface);
    while (!configured && !closed) {
      if (wl_display_dispatch(display) < 0) return false;
    }
    return configured && !closed;
  }
  // Nonblocking default-queue dispatch, without a compositor roundtrip per frame.
  bool Pump() {
    while (wl_display_prepare_read(display) != 0) {
      if (wl_display_dispatch_pending(display) < 0) return false;
    }
    int flushed = wl_display_flush(display);
    if (flushed < 0 && errno != EAGAIN) {
      wl_display_cancel_read(display);
      return false;
    }
    pollfd fd{wl_display_get_fd(display), static_cast<short>(POLLIN | (flushed < 0 ? POLLOUT : 0)), 0};
    const int ready = poll(&fd, 1, 0);
    if (ready > 0 && (fd.revents & POLLIN)) {
      if (wl_display_read_events(display) < 0) return false;
    } else {
      wl_display_cancel_read(display);
      if (ready < 0 && errno != EINTR) return false;
    }
    if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
    if ((fd.revents & POLLOUT) && wl_display_flush(display) < 0 && errno != EAGAIN)
      return false;
    return wl_display_dispatch_pending(display) >= 0;
  }
};

bool Check(VkResult result, const char* operation) {
  if (result == VK_SUCCESS) return true;
  std::cerr << operation << " failed: " << result << '\n';
  return false;
}

enum class FrameResult { kPresented, kPresentedRecreate, kRetry, kRecreate, kError };

// This command-buffer producer exists only to test WSI; Flutter will supply its
// own rendering work. Two frame slots and image-indexed present semaphores.
class ClearRenderer {
 public:
  explicit ClearRenderer(flutter::ContextVulkan& context) : context_(context) {}
  ~ClearRenderer() { DrainAndDestroy(); }

  bool Create(uint32_t width, uint32_t height) {
    DrainAndDestroy();
    swapchain_ = std::make_unique<flutter::SwapchainVulkan>(context_);
    if (!swapchain_->Initialize(width, height)) return false;
    const auto device = context_.device();
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = context_.queue_family();
    if (!Check(vkCreateCommandPool(device, &pool, nullptr, &pool_), "Create command pool")) return false;
    VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocation.commandPool = pool_;
    allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation.commandBufferCount = static_cast<uint32_t>(frames_.size());
    std::array<VkCommandBuffer, 2> commands{};
    if (!Check(vkAllocateCommandBuffers(device, &allocation, commands.data()), "Allocate commands")) return false;
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (size_t i = 0; i < frames_.size(); ++i) {
      auto& frame = frames_[i];
      frame.command = commands[i];
      if (!Check(vkCreateSemaphore(device, &semaphore, nullptr, &frame.acquired), "Create acquire semaphore") ||
          !Check(vkCreateFence(device, &fence, nullptr, &frame.fence), "Create frame fence")) return false;
    }
    finished_.resize(swapchain_->images().size(), VK_NULL_HANDLE);
    for (auto& handle : finished_) {
      if (!Check(vkCreateSemaphore(device, &semaphore, nullptr, &handle), "Create present semaphore")) return false;
    }
    slot_ = 0;
    return true;
  }

  FrameResult Draw(float seconds) {
    const auto device = context_.device();
    auto& frame = frames_[slot_];
    // Bounded waits keep the Wayland event loop responsive if obscured.
    constexpr uint64_t timeout = 16000000;
    VkResult result = vkWaitForFences(device, 1, &frame.fence, VK_TRUE, timeout);
    if (result == VK_TIMEOUT) return FrameResult::kRetry;
    if (!Check(result, "Wait frame fence")) return FrameResult::kError;
    uint32_t index = 0;
    result = vkAcquireNextImageKHR(device, swapchain_->handle(), timeout, frame.acquired,
                                   VK_NULL_HANDLE, &index);
    if (result == VK_TIMEOUT || result == VK_NOT_READY) return FrameResult::kRetry;
    if (result == VK_ERROR_OUT_OF_DATE_KHR) return FrameResult::kRecreate;
    const bool suboptimal = result == VK_SUBOPTIMAL_KHR;
    if (!suboptimal && !Check(result, "Acquire image")) return FrameResult::kError;

    // Every frame overwrites the full image, so old contents may be discarded.
    // The acquire semaphore orders this transition after presentation releases it.
    const VkImage image = swapchain_->images()[index];
    if (!Check(vkResetCommandBuffer(frame.command, 0), "Reset command buffer")) return FrameResult::kError;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!Check(vkBeginCommandBuffer(frame.command, &begin), "Begin command buffer")) return FrameResult::kError;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(frame.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    VkClearColorValue color{};
    for (int i = 0; i < 3; ++i)
      color.float32[i] = 0.5f + 0.4f * std::sin(seconds * 2.0f + i * 2.0943951f);
    color.float32[3] = 1.0f;
    vkCmdClearColorImage(frame.command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         &color, 1, &barrier.subresourceRange);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    vkCmdPipelineBarrier(frame.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    if (!Check(vkEndCommandBuffer(frame.command), "End command buffer") ||
        !Check(vkResetFences(device, 1, &frame.fence), "Reset frame fence")) return FrameResult::kError;

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &frame.acquired;
    submit.pWaitDstStageMask = &wait_stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &frame.command;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &finished_[index];
    const auto handle = swapchain_->handle();
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &finished_[index];
    present.swapchainCount = 1;
    present.pSwapchains = &handle;
    present.pImageIndices = &index;
    {
      std::lock_guard<std::mutex> lock(context_.queue_mutex());
      if (!Check(vkQueueSubmit(context_.queue(), 1, &submit, frame.fence), "Submit clear")) return FrameResult::kError;
      result = vkQueuePresentKHR(context_.queue(), &present);
    }
    slot_ = (slot_ + 1) % frames_.size();
    if (result == VK_ERROR_OUT_OF_DATE_KHR) return FrameResult::kRecreate;
    if (result == VK_SUBOPTIMAL_KHR || (result == VK_SUCCESS && suboptimal)) return FrameResult::kPresentedRecreate;
    return Check(result, "Present image") ? FrameResult::kPresented : FrameResult::kError;
  }

 private:
  void DrainAndDestroy() {
    if (!swapchain_) return;
    const auto device = context_.device();
    // Only on teardown/recreation, never in the normal frame loop.
    {
      std::lock_guard<std::mutex> lock(context_.queue_mutex());
      vkQueueWaitIdle(context_.queue());
    }
    for (auto& frame : frames_) {
      if (frame.acquired) vkDestroySemaphore(device, frame.acquired, nullptr);
      if (frame.fence) vkDestroyFence(device, frame.fence, nullptr);
      frame = {};
    }
    for (auto handle : finished_) if (handle) vkDestroySemaphore(device, handle, nullptr);
    finished_.clear();
    if (pool_) vkDestroyCommandPool(device, pool_, nullptr);
    pool_ = VK_NULL_HANDLE;
    swapchain_.reset();
  }
  struct Frame {
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
  };
  flutter::ContextVulkan& context_;
  std::unique_ptr<flutter::SwapchainVulkan> swapchain_;
  VkCommandPool pool_ = VK_NULL_HANDLE;
  std::array<Frame, 2> frames_{};
  std::vector<VkSemaphore> finished_;
  size_t slot_ = 0;
};

}  // namespace

int RunPresentationProbe(const std::string& gpu, bool validation, unsigned frames) {
  Window window;
  if (!window.Open()) {
    std::cerr << "Cannot configure xdg-shell window\n";
    return 1;
  }
  flutter::ContextVulkan context;
  if (!context.Initialize(window.display, window.surface, gpu, validation)) return 1;
  unsigned presented = 0;
  unsigned recreations = 0;
  {
    ClearRenderer renderer(context);
    uint32_t width = window.width, height = window.height;
    if (!renderer.Create(width, height)) return 1;
    bool recreate = false;
    const auto start = std::chrono::steady_clock::now();
    while (presented < frames && !window.closed) {
      if (!window.Pump()) return 1;
      if (window.closed) break;
      if (recreate || width != window.width || height != window.height) {
        width = window.width;
        height = window.height;
        if (!renderer.Create(width, height)) return 1;
        ++recreations;
        recreate = false;
      }
      const float elapsed = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
      const auto result = renderer.Draw(elapsed);
      if (result == FrameResult::kError) return 1;
      if (result == FrameResult::kPresented || result == FrameResult::kPresentedRecreate) ++presented;
      recreate = result == FrameResult::kRecreate || result == FrameResult::kPresentedRecreate;
    }
  }
  std::cout << "Presented " << presented << " / " << frames << " frames; "
            << recreations << " swapchain recreations\n";
  if (presented != frames) {
    std::cout << "Vulkan Wayland presentation probe: STOPPED (window closed early)\n";
    return 1;
  }
  std::cout << "Vulkan Wayland presentation probe: PASS (no Flutter engine initialized)\n";
  return 0;
}

int RunFlutterPresentationProbe(const std::string& gpu, bool validation, unsigned frames,
                               const std::string& engine, const std::string& bundle) {
  Window window;
  if (!window.Open(true)) return 1;
  flutter::ContextVulkan context;
  if (!context.Initialize(window.display, window.surface, gpu, validation, true)) return 1;
  return RunFlutterProbe(context, window.width, window.height, frames, engine, bundle,
      [&] { return window.Pump() && !window.closed; });
}
