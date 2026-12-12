// Copyright 2023 Sony Corporation. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/shell/platform/linux_embedded/window/elinux_window_wayland.h"

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <codecvt>
#include <cstdio>
#include <cstdlib>
#include <locale>
#include <unordered_map>

#include "flutter/shell/platform/linux_embedded/logger.h"
#include "flutter/shell/platform/linux_embedded/runtime_options.h"
#include "flutter/shell/platform/linux_embedded/surface/context_egl.h"
#ifdef USE_VULKAN
#include "flutter/shell/platform/linux_embedded/vulkan_trace.h"
#endif

namespace flutter {

namespace {
constexpr char kZwpTextInputManagerV1[] = "zwp_text_input_manager_v1";
constexpr char kZwpTextInputManagerV3[] = "zwp_text_input_manager_v3";
constexpr char kZxdgDecorationManagerV1[] = "zxdg_decoration_manager_v1";

constexpr char kWlCursorThemeBottomLeftCorner[] = "bottom_left_corner";
constexpr char kWlCursorThemeBottomRightCorner[] = "bottom_right_corner";
constexpr char kWlCursorThemeBottomSide[] = "bottom_side";
constexpr char kWlCursorThemeGrabbing[] = "grabbing";
constexpr char kWlCursorThemeLeftPtr[] = "left_ptr";
constexpr char kWlCursorThemeLeftSide[] = "left_side";
constexpr char kWlCursorThemeRightSide[] = "right_side";
constexpr char kWlCursorThemeTopLeftCorner[] = "top_left_corner";
constexpr char kWlCursorThemeTopRightCorner[] = "top_right_corner";
constexpr char kWlCursorThemeTopSide[] = "top_side";
constexpr char kWlCursorThemeXterm[] = "xterm";
constexpr char kWlCursorThemeHand1[] = "hand1";
constexpr char kWlCursorThemeWatch[] = "watch";
constexpr char kCursorNameNone[] = "none";

constexpr char kClipboardMimeTypeText[] = "text/plain";
#ifdef USE_VULKAN
bool PresentationTimingEnabled() {
  if (!VulkanRendererSelected()) return false;
  static const bool enabled = [] {
    const char* value = std::getenv("SONY_VULKAN_PRESENT_TIMING");
    return value && std::string(value) == "1";
  }();
  return enabled;
}
#endif
}  // namespace

const wl_registry_listener ELinuxWindowWayland::kWlRegistryListener = {
    .global =
        [](void* data,
           wl_registry* wl_registry,
           uint32_t name,
           const char* interface,
           uint32_t version) {
          ELINUX_LOG(TRACE) << "wl_registry_listener.global";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          self->WlRegistryHandler(wl_registry, name, interface, version);
        },
    .global_remove =
        [](void* data, wl_registry* wl_registry, uint32_t name) {
          ELINUX_LOG(TRACE) << "wl_registry_listener.global_remove";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          self->WlUnRegistryHandler(wl_registry, name);
        },
};

const xdg_wm_base_listener ELinuxWindowWayland::kXdgWmBaseListener = {
    .ping =
        [](void* data, xdg_wm_base* xdg_wm_base, uint32_t serial) {
          ELINUX_LOG(TRACE) << "xdg_wm_base_listener.ping";
          xdg_wm_base_pong(xdg_wm_base, serial);
        },
};

const xdg_surface_listener ELinuxWindowWayland::kXdgSurfaceListener = {
    .configure =
        [](void* data, xdg_surface* xdg_surface, uint32_t serial) {
          ELINUX_LOG(TRACE) << "xdg_surface_listener.configure";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          constexpr int32_t x = 0;
          int32_t y = 0;
          auto width = self->view_properties_.width;
          auto height = self->view_properties_.height;

          if (self->window_decorations_) {
            // Shift the window position to the bottom to show decoration
            // even when the window is displayed in the upper left corner
            // of the screen
            y = -self->window_decorations_->Height();
            if (!self->maximised_) {
              height -= y;
            }

            // clip
            if (self->display_max_height_ > 0) {
              height = std::min(height, self->display_max_height_);
            }
          }
          xdg_surface_set_window_geometry(xdg_surface, x, y, width, height);

          xdg_surface_ack_configure(xdg_surface, serial);
          if (self->wait_for_configure_) {
            self->wait_for_configure_ = false;
          }
          self->request_redraw_ = true;
        },
};

const xdg_toplevel_listener ELinuxWindowWayland::kXdgToplevelListener = {
    .configure =
        [](void* data,
           xdg_toplevel* xdg_toplevel,
           int32_t width,
           int32_t height,
           wl_array* states) {
          ELINUX_LOG(TRACE)
              << "xdg_toplevel_listener.configure: " << width << ", " << height;

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          self->activated_ = false;
          const auto* active_states = static_cast<const uint32_t*>(states->data);
          for (size_t i = 0; i < states->size / sizeof(uint32_t); ++i) {
            if (active_states[i] == XDG_TOPLEVEL_STATE_ACTIVATED) {
              self->activated_ = true;
              break;
            }
          }
          if (self->current_rotation_ == 90 || self->current_rotation_ == 270) {
            std::swap(width, height);
          }

          int32_t next_width_dip = width;
          int32_t next_height_dip = height;
          if (self->restore_window_required_) {
            self->restore_window_required_ = false;
            next_width_dip = self->restore_window_width_;
            next_height_dip = self->restore_window_height_;
          }

          if (!next_width_dip || !next_height_dip ||
              (self->view_properties_.width == next_width_dip &&
               self->view_properties_.height == next_height_dip)) {
            return;
          }

          ELINUX_LOG(TRACE) << "request redraw: " << next_width_dip << ", "
                            << next_height_dip;
          self->view_properties_.width = next_width_dip;
          self->view_properties_.height = next_height_dip;
          self->request_redraw_ = true;
        },
    .close =
        [](void* data, xdg_toplevel* xdg_toplevel) {
          ELINUX_LOG(TRACE) << "xdg_toplevel_listener.close";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          self->running_ = false;
        }};

const wl_surface_listener ELinuxWindowWayland::kWlSurfaceListener = {
    .enter =
        [](void* data, wl_surface* wl_surface, wl_output* output) {
          ELINUX_LOG(TRACE) << "wl_surface_listener.enter";

          // The compositor can send a null output: crbug.com/1332540
          if (!output) {
            ELINUX_LOG(ERROR) << "cannot enter a NULL output";
            return;
          }

          const uint32_t output_id =
              wl_proxy_get_id(reinterpret_cast<wl_proxy*>(output));
          ELINUX_LOG(TRACE) << "window entered output " << output_id;
          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);

          self->entered_outputs_.insert(output_id);
          self->UpdateWindowScale();
        },
    .leave =
        [](void* data, wl_surface* wl_surface, wl_output* output) {
          ELINUX_LOG(TRACE) << "wl_surface_listener.leave";

          // The compositor can send a null output: crbug.com/1332540
          if (!output) {
            ELINUX_LOG(ERROR) << "cannot leave a NULL output";
            return;
          }

          const uint32_t output_id =
              wl_proxy_get_id(reinterpret_cast<wl_proxy*>(output));
          ELINUX_LOG(TRACE) << "window left output " << output_id;
          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);

          self->entered_outputs_.erase(output_id);
          self->UpdateWindowScale();
        }};

const wp_presentation_listener ELinuxWindowWayland::kWpPresentationListener = {
    .clock_id =
        [](void* data, wp_presentation* wp_presentation, uint32_t clk_id) {
          ELINUX_LOG(TRACE) << "wp_presentation_listener.clock_id";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          self->wp_presentation_clk_id_ = clk_id;
          ELINUX_LOG(TRACE) << "clk_id = " << clk_id;
        },
};

const wp_presentation_feedback_listener
    ELinuxWindowWayland::kWpPresentationFeedbackListener = {
        .sync_output =
            [](void* data,
               struct wp_presentation_feedback* wp_presentation_feedback,
               wl_output* output) {
              ELINUX_LOG(TRACE)
                  << "wp_presentation_feedback_listener.sync_output";
            },
        .presented =
            [](void* data,
               struct wp_presentation_feedback* wp_presentation_feedback,
               uint32_t tv_sec_hi,
               uint32_t tv_sec_lo,
               uint32_t tv_nsec,
               uint32_t refresh,
               uint32_t seq_hi,
               uint32_t seq_lo,
               uint32_t flags) {
              ELINUX_LOG(TRACE)
                  << "wp_presentation_feedback_listener.presented";

              auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
#ifdef USE_VULKAN
              if (vulkan_trace::Enabled()) {
                const uint64_t ns = (((static_cast<uint64_t>(tv_sec_hi) << 32) |
                                       tv_sec_lo) * 1000000000ULL) + tv_nsec;
                // This feedback is sampled, not tied to a particular VkPresent.
                vulkan_trace::Record("wayland_present_sample", 0, ns,
                    self->wp_presentation_clk_id_, refresh, flags);
              }
              if (PresentationTimingEnabled()) {
                const uint64_t ns = (((static_cast<uint64_t>(tv_sec_hi) << 32) |
                                       tv_sec_lo) * 1000000000ULL) + tv_nsec;
                const uint64_t seq = (static_cast<uint64_t>(seq_hi) << 32) | seq_lo;
                std::fprintf(stderr,
                    "[vk-feedback] presented clock=%u time_ns=%llu seq=%llu refresh_ns=%u flags=0x%x\n",
                    self->wp_presentation_clk_id_, static_cast<unsigned long long>(ns),
                    static_cast<unsigned long long>(seq), refresh, flags);
              }
#endif
              // Flutter uses the monotonic clock on Linux. Do not mix epochs.
              if (self->wp_presentation_clk_id_ == CLOCK_MONOTONIC) {
                const uint64_t presented_nanos =
                    (((static_cast<uint64_t>(tv_sec_hi) << 32) + tv_sec_lo) *
                     1000000000) + tv_nsec;
                if (presented_nanos > self->last_frame_time_nanos_) {
                  self->last_frame_time_nanos_ = presented_nanos;
                }
              }
              // Zero is valid protocol feedback (unknown refresh interval).
              // Preserve the last known output refresh rate in that case.
              if (refresh != 0) {
                const double rate = std::round(1000000000000.0 / refresh);
                if (rate > 0 && rate <= INT32_MAX) {
                  self->frame_rate_ = static_cast<int32_t>(rate);
                }
              }

              if (self->window_decorations_) {
                self->window_decorations_->Draw();
              }

              wp_presentation_feedback_destroy(wp_presentation_feedback);
              wp_presentation_feedback_add_listener(
                  ::wp_presentation_feedback(self->wp_presentation_,
                                             self->native_window_->Surface()),
                  &kWpPresentationFeedbackListener, data);
            },
        .discarded =
            [](void* data,
               struct wp_presentation_feedback* wp_presentation_feedback) {
              ELINUX_LOG(TRACE)
                  << "wp_presentation_feedback_listener.discarded";

              auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
#ifdef USE_VULKAN
              vulkan_trace::Record("wayland_discard_sample");
              if (PresentationTimingEnabled()) {
                timespec now{};
                if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
                  const auto ns = static_cast<unsigned long long>(now.tv_sec) *
                                  1000000000ULL + now.tv_nsec;
                  std::fprintf(stderr, "[vk-feedback] discarded received_mono_ns=%llu\n", ns);
                }
              }
#endif
              if (self->window_decorations_) {
                self->window_decorations_->Draw();
              }

              wp_presentation_feedback_destroy(wp_presentation_feedback);
              wp_presentation_feedback_add_listener(
                  ::wp_presentation_feedback(self->wp_presentation_,
                                             self->native_window_->Surface()),
                  &kWpPresentationFeedbackListener, data);
            },
};

const wl_callback_listener ELinuxWindowWayland::kWlSurfaceFrameListener = {
    .done =
        [](void* data, wl_callback* wl_callback, uint32_t time) {
          ELINUX_LOG(TRACE) << "wl_callback_listener.done";

          // The presentation-time is an extended protocol and isn't supported
          // by all compositors. This path is for when it wasn't supported.
          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->wp_presentation_clk_id_ != UINT32_MAX) {
            wl_callback_destroy(wl_callback);
            return;
          }

          if (self->window_decorations_) {
            self->window_decorations_->Draw();
          }

          // wl_surface.frame timestamps have an unspecified clock epoch and
          // are only 32 bits wide. Use the engine's monotonic timer fallback.
          self->last_frame_time_nanos_ = 0;

          auto callback = wl_surface_frame(self->native_window_->Surface());
          wl_callback_destroy(wl_callback);
          wl_callback_add_listener(callback, &kWlSurfaceFrameListener, data);
        },
};

const wl_seat_listener ELinuxWindowWayland::kWlSeatListener = {
    .capabilities = [](void* data, wl_seat* seat, uint32_t caps) -> void {
      ELINUX_LOG(TRACE) << "wl_seat_listener.capabilities";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      auto seat_iter = self->seat_inputs_map_.find(seat);
      if (seat_iter == self->seat_inputs_map_.end()) {
        ELINUX_LOG(ERROR) << "Failed to find the seat";
        return;
      }
      auto& inputs = seat_iter->second;

      if ((caps & WL_SEAT_CAPABILITY_POINTER) && !inputs.pointer) {
        inputs.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(inputs.pointer, &kWlPointerListener, self);
        ELINUX_LOG(TRACE) << "Pointer device connected: " << inputs.pointer;
      } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && inputs.pointer) {
        ELINUX_LOG(TRACE) << "Pointer device disconnecting: " << inputs.pointer;
        if (self->cursor_info_.pointer == inputs.pointer) {
          self->cursor_info_.pointer = nullptr;
        }
        wl_pointer_release(inputs.pointer);
        inputs.pointer = nullptr;
      }

      if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !inputs.touch) {
        inputs.touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(inputs.touch, &kWlTouchListener, self);
      } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && inputs.touch) {
        wl_touch_release(inputs.touch);
        inputs.touch = nullptr;
      }

      if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !inputs.keyboard) {
        inputs.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(inputs.keyboard, &kWlKeyboardListener, self);
      } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && inputs.keyboard) {
        wl_keyboard_release(inputs.keyboard);
        inputs.keyboard = nullptr;
      }
    },
    .name = [](void* data, struct wl_seat* wl_seat, const char* name) -> void {
      ELINUX_LOG(TRACE) << "wl_seat_listener.name";
    },
};

const wl_pointer_listener ELinuxWindowWayland::kWlPointerListener = {
    .enter = [](void* data,
                wl_pointer* wl_pointer,
                uint32_t serial,
                wl_surface* surface,
                wl_fixed_t surface_x,
                wl_fixed_t surface_y) -> void {
      ELINUX_LOG(TRACE) << "wl_pointer_listener.enter";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->wl_current_surface_ = surface;
      self->serial_ = serial;

      if (self->view_properties_.use_mouse_cursor) {
        self->cursor_info_.pointer = wl_pointer;
        self->cursor_info_.serial = serial;
      }

      if (self->binding_handler_delegate_) {
        double x_px = wl_fixed_to_double(surface_x) * self->current_scale_;
        double y_px = wl_fixed_to_double(surface_y) * self->current_scale_;
        self->binding_handler_delegate_->OnPointerMove(x_px, y_px);
        self->pointer_x_ = x_px;
        self->pointer_y_ = y_px;
      }

      // Force redraw even though it is the same cursor name
      auto copy = self->cursor_info_.cursor_name;
      self->cursor_info_.cursor_name.clear();
      self->UpdateFlutterCursor(copy);
    },
    .leave = [](void* data,
                wl_pointer* pointer,
                uint32_t serial,
                wl_surface* surface) -> void {
      ELINUX_LOG(TRACE) << "wl_pointer_listener.leave";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->wl_current_surface_ = surface;
      self->serial_ = serial;

      if (self->view_properties_.use_mouse_cursor) {
        // Clear the cursor name in order to make sure it gets redrawn next time
        // it enters the surface.
        self->cursor_info_.cursor_name.clear();
      }

      if (self->binding_handler_delegate_) {
        self->binding_handler_delegate_->OnPointerLeave();
        self->pointer_x_ = -1;
        self->pointer_y_ = -1;
      }
    },
    .motion = [](void* data,
                 wl_pointer* pointer,
                 uint32_t time,
                 wl_fixed_t surface_x,
                 wl_fixed_t surface_y) -> void {
      ELINUX_LOG(TRACE) << "wl_pointer_listener.motion";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      if (self->binding_handler_delegate_) {
        double x_px = wl_fixed_to_double(surface_x) * self->current_scale_;
        double y_px = wl_fixed_to_double(surface_y) * self->current_scale_;
        self->binding_handler_delegate_->OnPointerMove(x_px, y_px);
        self->pointer_x_ = x_px;
        self->pointer_y_ = y_px;
      }
    },
    .button = [](void* data,
                 wl_pointer* pointer,
                 uint32_t serial,
                 uint32_t time,
                 uint32_t button,
                 uint32_t status) -> void {
      ELINUX_LOG(TRACE) << "wl_pointer_listener.button";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->serial_ = serial;

      if (button == BTN_LEFT && status == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (self->window_decorations_ &&
            self->window_decorations_->IsMatched(
                self->wl_current_surface_,
                WindowDecoration::DecorationType::TITLE_BAR)) {
          for (auto& [seat, inputs] : self->seat_inputs_map_) {
            if (inputs.pointer == pointer) {
              xdg_toplevel_move(self->xdg_toplevel_, seat, serial);
              return;
            }
          }
          ELINUX_LOG(TRACE)
              << "Failed to find the pointer for moving the window";
          return;
        }

        if (self->window_decorations_ &&
            self->window_decorations_->IsMatched(
                self->wl_current_surface_,
                WindowDecoration::DecorationType::CLOSE_BUTTON)) {
          self->running_ = false;
          return;
        }

        if (self->window_decorations_ &&
            self->window_decorations_->IsMatched(
                self->wl_current_surface_,
                WindowDecoration::DecorationType::MAXIMISE_BUTTON)) {
          if (self->maximised_) {
            xdg_toplevel_unset_maximized(self->xdg_toplevel_);

            // Requests to return to the original window size before maximizing.
            self->restore_window_required_ = true;
          } else {
            // Stores original window size.
            self->restore_window_width_ = self->view_properties_.width;
            self->restore_window_height_ = self->view_properties_.height;
            self->restore_window_required_ = false;

            xdg_toplevel_set_maximized(self->xdg_toplevel_);
          }
          self->maximised_ = !self->maximised_;
          return;
        }

        if (self->window_decorations_ &&
            self->window_decorations_->IsMatched(
                self->wl_current_surface_,
                flutter::WindowDecoration::DecorationType::MINIMISE_BUTTON)) {
          xdg_toplevel_set_minimized(self->xdg_toplevel_);
          return;
        }
      }

      if (self->binding_handler_delegate_) {
        FlutterPointerMouseButtons flutter_button;
        switch (button) {
          case BTN_LEFT:
            flutter_button = kFlutterPointerButtonMousePrimary;
            break;
          case BTN_RIGHT:
            flutter_button = kFlutterPointerButtonMouseSecondary;
            break;
          case BTN_MIDDLE:
            flutter_button = kFlutterPointerButtonMouseMiddle;
            break;
          case BTN_SIDE:
          case BTN_BACK:
            flutter_button = kFlutterPointerButtonMouseBack;
            break;
          case BTN_EXTRA:
          case BTN_FORWARD:
            flutter_button = kFlutterPointerButtonMouseForward;
            break;
          default:
            ELINUX_LOG(ERROR) << "Not expected button input: " << button;
            return;
        }

        if (status == WL_POINTER_BUTTON_STATE_PRESSED) {
          self->binding_handler_delegate_->OnPointerDown(
              self->pointer_x_, self->pointer_y_, flutter_button);
        } else {
          self->binding_handler_delegate_->OnPointerUp(
              self->pointer_x_, self->pointer_y_, flutter_button);
        }
      }
    },
    .axis = [](void* data,
               wl_pointer* wl_pointer,
               uint32_t time,
               uint32_t axis,
               wl_fixed_t value) -> void {
      ELINUX_LOG(TRACE) << "wl_pointer_listener.axis";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      if (self->binding_handler_delegate_) {
        double delta = wl_fixed_to_double(value);
        constexpr int32_t kScrollOffsetMultiplier = 20;
        self->binding_handler_delegate_->OnScroll(
            self->pointer_x_, self->pointer_y_,
            axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? 0 : delta,
            axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? delta : 0,
            kScrollOffsetMultiplier);
      }
    },
};

const wl_touch_listener ELinuxWindowWayland::kWlTouchListener = {
    .down = [](void* data,
               wl_touch* wl_touch,
               uint32_t serial,
               uint32_t time,
               wl_surface* surface,
               int32_t id,
               wl_fixed_t surface_x,
               wl_fixed_t surface_y) -> void {
      ELINUX_LOG(TRACE) << "wl_touch_listener.down";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->serial_ = serial;
      if (self->binding_handler_delegate_) {
        // wl_touch reports surface-local (logical) coordinates, whereas the
        // engine expects physical pixels. Convert them the same way the
        // wl_pointer handlers do.
        double x_px = wl_fixed_to_double(surface_x) * self->current_scale_;
        double y_px = wl_fixed_to_double(surface_y) * self->current_scale_;
        self->binding_handler_delegate_->OnTouchDown(time, id, x_px, y_px);
      }
    },
    .up = [](void* data,
             wl_touch* wl_touch,
             uint32_t serial,
             uint32_t time,
             int32_t id) -> void {
      ELINUX_LOG(TRACE) << "wl_touch_listener.up";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->serial_ = serial;
      if (self->binding_handler_delegate_) {
        self->binding_handler_delegate_->OnTouchUp(time, id);
      }
    },
    .motion = [](void* data,
                 wl_touch* wl_touch,
                 uint32_t time,
                 int32_t id,
                 wl_fixed_t surface_x,
                 wl_fixed_t surface_y) -> void {
      ELINUX_LOG(TRACE) << "wl_touch_listener.motion";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      if (self->binding_handler_delegate_) {
        // See the comment in wl_touch_listener.down.
        double x_px = wl_fixed_to_double(surface_x) * self->current_scale_;
        double y_px = wl_fixed_to_double(surface_y) * self->current_scale_;
        self->binding_handler_delegate_->OnTouchMotion(time, id, x_px, y_px);
      }
    },
    .frame = [](void* data, wl_touch* wl_touch) -> void {},
    .cancel = [](void* data, wl_touch* wl_touch) -> void {
      ELINUX_LOG(TRACE) << "wl_touch_listener.cancel";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      if (self->binding_handler_delegate_) {
        self->binding_handler_delegate_->OnTouchCancel();
      }
    },
};

const wl_keyboard_listener ELinuxWindowWayland::kWlKeyboardListener = {
    .keymap = [](void* data,
                 wl_keyboard* wl_keyboard,
                 uint32_t format,
                 int fd,
                 uint32_t size) -> void {
      ELINUX_LOG(TRACE) << "wl_keyboard_listener.keymap";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      assert(format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1);
      if (self->binding_handler_delegate_) {
        self->binding_handler_delegate_->OnKeyMap(format, fd, size);
      }
    },
    .enter = [](void* data,
                wl_keyboard* wl_keyboard,
                uint32_t serial,
                wl_surface* surface,
                wl_array* keys) -> void {
      ELINUX_LOG(TRACE) << "wl_keyboard_listener.enter";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->serial_ = serial;
      // Restore keys already held when the window gains keyboard focus.
      if (self->binding_handler_delegate_) {
        const auto* held_keys = static_cast<const uint32_t*>(keys->data);
        for (size_t i = 0; i < keys->size / sizeof(uint32_t); ++i) {
          if (self->pressed_keys_.insert(held_keys[i]).second) {
            self->binding_handler_delegate_->OnKey(held_keys[i], true);
          }
        }
      }
    },
    .leave = [](void* data,
                wl_keyboard* wl_keyboard,
                uint32_t serial,
                wl_surface* surface) -> void {
      ELINUX_LOG(TRACE) << "wl_keyboard_listener.leave";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->serial_ = serial;
      // The compositor won't send key releases after keyboard focus is lost.
      // Release them now so Flutter doesn't retain a stale Super modifier.
      if (self->binding_handler_delegate_) {
        for (uint32_t key : self->pressed_keys_) {
          self->binding_handler_delegate_->OnKey(key, false);
        }
      }
      self->pressed_keys_.clear();
    },
    .key = [](void* data,
              wl_keyboard* wl_keyboard,
              uint32_t serial,
              uint32_t time,
              uint32_t key,
              uint32_t state) -> void {
      ELINUX_LOG(TRACE) << "wl_keyboard_listener.key";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->serial_ = serial;
      if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        self->pressed_keys_.insert(key);
      } else {
        self->pressed_keys_.erase(key);
      }
      if (self->binding_handler_delegate_) {
        self->binding_handler_delegate_->OnKey(
            key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
      }
    },
    .modifiers = [](void* data,
                    wl_keyboard* wl_keyboard,
                    uint32_t serial,
                    uint32_t mods_depressed,
                    uint32_t mods_latched,
                    uint32_t mods_locked,
                    uint32_t group) -> void {
      ELINUX_LOG(TRACE) << "wl_keyboard_listener.modifiers";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      if (self->binding_handler_delegate_) {
        self->binding_handler_delegate_->OnKeyModifiers(
            mods_depressed, mods_latched, mods_locked, group);
      }
    },
    .repeat_info = [](void* data, wl_keyboard* wl_keyboard, int rate, int delay)
        -> void { ELINUX_LOG(TRACE) << "wl_keyboard_listener.repeat_info"; },
};

const wl_output_listener ELinuxWindowWayland::kWlOutputListener = {
    .geometry = [](void* data,
                   wl_output* wl_output,
                   int32_t x,
                   int32_t y,
                   int32_t physical_width,
                   int32_t physical_height,
                   int32_t subpixel,
                   const char* make,
                   const char* model,
                   int32_t output_transform) -> void {
      ELINUX_LOG(TRACE) << "wl_output_listener.geometry";
      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->transform_ = output_transform;
    },
    .mode = [](void* data,
               wl_output* wl_output,
               uint32_t flags,
               int32_t width,
               int32_t height,
               int32_t refresh) -> void {
      ELINUX_LOG(TRACE) << "wl_output_listener.mode";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      if (flags & WL_OUTPUT_MODE_CURRENT) {
        if (self->current_rotation_ == 90 || self->current_rotation_ == 270 ||
            self->transform_ == WL_OUTPUT_TRANSFORM_90 ||
            self->transform_ == WL_OUTPUT_TRANSFORM_270 ||
            self->transform_ == WL_OUTPUT_TRANSFORM_FLIPPED_90 ||
            self->transform_ == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
          std::swap(width, height);
        }

        ELINUX_LOG(INFO) << "Display output info: width = " << width
                         << ", height = " << height
                         << ", refresh = " << refresh;
        self->display_max_width_ = width;
        self->display_max_height_ = height;

        // Some composers send 0 for the refresh value.
        if (refresh > 0) {
          self->frame_rate_ = refresh;
        }

        // wl_output reports physical pixels; the rest of the codebase tracks
        // view_properties_ as logical DIP (physical_px == DIP * current_scale_)
        // — convert once so the storage and clipping below share units, and
        // the invariant view_properties_.width * current_scale_ == native_px
        // holds consistently with xdg_toplevel_listener.configure.
        const int32_t width_dip =
            static_cast<int32_t>(width / self->current_scale_);
        const int32_t height_dip =
            static_cast<int32_t>(height / self->current_scale_);

        if (self->view_properties_.view_mode ==
            FlutterDesktopViewMode::kFullscreen) {
          self->view_properties_.width = width_dip;
          self->view_properties_.height = height_dip;
          self->request_redraw_ = true;
        }

        if (self->view_properties_.width > width_dip) {
          ELINUX_LOG(WARNING)
              << "Requested width size(" << self->view_properties_.width << ") "
              << "is larger than display size(" << width_dip
              << ")"
                 ", clipping";
          self->view_properties_.width = width_dip;
          self->request_redraw_ = true;
        }
        if (self->view_properties_.height > height_dip) {
          ELINUX_LOG(WARNING)
              << "Requested height size(" << self->view_properties_.height
              << ") " << "is larger than display size(" << height_dip
              << ")"
                 ", clipping";
          self->view_properties_.height = height_dip;
          self->request_redraw_ = true;
        }
      }
    },
    .done = [](void* data, wl_output* wl_output) -> void {
      ELINUX_LOG(TRACE) << "wl_output_listener.done";
    },
    .scale = [](void* data, wl_output* wl_output, int32_t scale) -> void {
      ELINUX_LOG(TRACE) << "wl_output_listener.scale";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      const uint32_t output_id =
          wl_proxy_get_id(reinterpret_cast<wl_proxy*>(wl_output));

      ELINUX_LOG(INFO) << "Display scale for output(" << output_id
                       << "): " << scale;

      self->wl_output_scale_factors_[output_id] = scale;

      self->UpdateWindowScale();
    },
};

const zwp_text_input_v1_listener ELinuxWindowWayland::kZwpTextInputV1Listener =
    {
        .enter = [](void* data,
                    zwp_text_input_v1* zwp_text_input_v1,
                    wl_surface* surface) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.enter";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          // If there is no input data, the backspace key cannot be used,
          // so set dummy data.
          if (self->zwp_text_input_v1_) {
            zwp_text_input_v1_set_surrounding_text(self->zwp_text_input_v1_,
                                                   " ", 1, 1);
          }
        },
        .leave = [](void* data, zwp_text_input_v1* zwp_text_input_v1) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.leave";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->zwp_text_input_v1_) {
            zwp_text_input_v1_hide_input_panel(self->zwp_text_input_v1_);
          }
        },
        .modifiers_map = [](void* data,
                            zwp_text_input_v1* zwp_text_input_v1,
                            wl_array* map) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.modifiers_map";
        },
        .input_panel_state = [](void* data,
                                zwp_text_input_v1* zwp_text_input_v1,
                                uint32_t state) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.input_panel_state";
        },
        .preedit_string = [](void* data,
                             zwp_text_input_v1* zwp_text_input_v1,
                             uint32_t serial,
                             const char* text,
                             const char* commit) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.preedit_string";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->binding_handler_delegate_ && strlen(text)) {
            std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t>
                utf8_converter;
            std::u16string utf16_text = utf8_converter.from_bytes(text);
            self->binding_handler_delegate_->OnVirtualKey(utf16_text[0]);
          }
          if (self->zwp_text_input_v1_) {
            zwp_text_input_v1_reset(self->zwp_text_input_v1_);
            // If there is no input data, the backspace key cannot be used,
            // so set dummy data.
            zwp_text_input_v1_set_surrounding_text(self->zwp_text_input_v1_,
                                                   " ", 1, 1);
          }
        },
        .preedit_styling = [](void* data,
                              zwp_text_input_v1* zwp_text_input_v1,
                              uint32_t index,
                              uint32_t length,
                              uint32_t style) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.preedit_styling";
        },
        .preedit_cursor = [](void* data,
                             zwp_text_input_v1* zwp_text_input_v1,
                             int32_t index) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.preedit_cursor";
        },
        .commit_string = [](void* data,
                            zwp_text_input_v1* zwp_text_input_v1,
                            uint32_t serial,
                            const char* text) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.commit_string";

          // commit_string is notified only when the space key is pressed.
          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->binding_handler_delegate_ && strlen(text)) {
            std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t>
                utf8_converter;
            std::u16string utf16_text = utf8_converter.from_bytes(text);
            self->binding_handler_delegate_->OnVirtualKey(utf16_text[0]);
          }
          // If there is no input data, the backspace key cannot be used,
          // so set dummy data.
          if (self->zwp_text_input_v1_) {
            zwp_text_input_v1_set_surrounding_text(self->zwp_text_input_v1_,
                                                   " ", 1, 1);
          }
        },
        .cursor_position = [](void* data,
                              zwp_text_input_v1* zwp_text_input_v1,
                              int32_t index,
                              int32_t anchor) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.cursor_position";
        },
        .delete_surrounding_text = [](void* data,
                                      zwp_text_input_v1* zwp_text_input_v1,
                                      int32_t index,
                                      uint32_t length) -> void {
          ELINUX_LOG(TRACE)
              << "zwp_text_input_v1_listener.delete_surrounding_text";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->binding_handler_delegate_) {
            self->binding_handler_delegate_->OnVirtualSpecialKey(KEY_BACKSPACE);
          }
          // If there is no input data, the backspace key cannot be used,
          // so set dummy data.
          if (self->zwp_text_input_v1_) {
            zwp_text_input_v1_set_surrounding_text(self->zwp_text_input_v1_,
                                                   " ", 1, 1);
          }
        },
        .keysym = [](void* data,
                     zwp_text_input_v1* zwp_text_input_v1,
                     uint32_t serial,
                     uint32_t time,
                     uint32_t sym,
                     uint32_t state,
                     uint32_t modifiers) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.keysym";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if ((state == WL_KEYBOARD_KEY_STATE_PRESSED) &&
              (self->binding_handler_delegate_)) {
            switch (sym) {
              case XKB_KEY_Left:
                self->binding_handler_delegate_->OnVirtualSpecialKey(KEY_LEFT);
                break;
              case XKB_KEY_Right:
                self->binding_handler_delegate_->OnVirtualSpecialKey(KEY_RIGHT);
                break;
              case XKB_KEY_Up:
                self->binding_handler_delegate_->OnVirtualSpecialKey(KEY_UP);
                break;
              case XKB_KEY_Down:
                self->binding_handler_delegate_->OnVirtualSpecialKey(KEY_DOWN);
                break;
              case XKB_KEY_Tab:
                self->binding_handler_delegate_->OnVirtualSpecialKey(KEY_TAB);
                break;
              case XKB_KEY_Return:
                self->binding_handler_delegate_->OnVirtualSpecialKey(KEY_ENTER);
                break;
              default:
                break;
            }
          }
        },
        .language = [](void* data,
                       zwp_text_input_v1* zwp_text_input_v1,
                       uint32_t serial,
                       const char* language) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.language";
        },
        .text_direction = [](void* data,
                             zwp_text_input_v1* zwp_text_input_v1,
                             uint32_t serial,
                             uint32_t direction) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v1_listener.text_direction";
        },
};

const zwp_text_input_v3_listener ELinuxWindowWayland::kZwpTextInputV3Listener =
    {
        .enter = [](void* data,
                    zwp_text_input_v3* zwp_text_input_v3,
                    wl_surface* surface) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v3_listener.enter";

          // To appear the on-screen keyboard when the user returns to a Flutter
          // app which needs to show the on-screen keyboard.
          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->is_requested_show_virtual_keyboard_) {
            self->ShowVirtualKeyboard();
          }
        },
        .leave = [](void* data,
                    zwp_text_input_v3* zwp_text_input_v3,
                    wl_surface* surface) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v3_listener.leave";
        },
        .preedit_string = [](void* data,
                             zwp_text_input_v3* zwp_text_input_v3,
                             const char* text,
                             int32_t cursor_begin,
                             int32_t cursor_end) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v3_listener.preedit_string";
        },
        .commit_string = [](void* data,
                            zwp_text_input_v3* zwp_text_input_v3,
                            const char* text) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v3_listener.commit_string";

          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->binding_handler_delegate_ && strlen(text)) {
            std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t>
                utf8_converter;
            std::u16string utf16_text = utf8_converter.from_bytes(text);
            self->binding_handler_delegate_->OnVirtualKey(utf16_text[0]);
          }
        },
        .delete_surrounding_text = [](void* data,
                                      zwp_text_input_v3* zwp_text_input_v3,
                                      uint32_t before_length,
                                      uint32_t after_length) -> void {
          ELINUX_LOG(TRACE)
              << "zwp_text_input_v3_listener.delete_surrounding_text";
        },
        .done = [](void* data,
                   zwp_text_input_v3* zwp_text_input_v3,
                   uint32_t serial) -> void {
          ELINUX_LOG(TRACE) << "zwp_text_input_v3_listener.done";
        },
};

const wl_data_device_listener ELinuxWindowWayland::kWlDataDeviceListener = {
    .data_offer = [](void* data,
                     wl_data_device* wl_data_device,
                     wl_data_offer* offer) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.data_offer";
    },
    .enter = [](void* data,
                wl_data_device* wl_data_device,
                uint32_t serial,
                wl_surface* surface,
                wl_fixed_t x,
                wl_fixed_t y,
                wl_data_offer* offer) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.enter";
    },
    .leave = [](void* data, wl_data_device* wl_data_device) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.leave";
    },
    .motion = [](void* data,
                 wl_data_device* wl_data_device,
                 uint32_t time,
                 wl_fixed_t x,
                 wl_fixed_t y) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.motion";
    },
    .drop = [](void* data, wl_data_device* wl_data_device) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.drop";
    },
    .selection = [](void* data,
                    wl_data_device* wl_data_device,
                    wl_data_offer* offer) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.selection";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      if (self->wl_data_offer_) {
        wl_data_offer_destroy(self->wl_data_offer_);
      }
      self->wl_data_offer_ = offer;
    },
};

const wl_data_source_listener ELinuxWindowWayland::kWlDataSourceListener = {
    .target = [](void* data,
                 wl_data_source* wl_data_source,
                 const char* mime_type) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.target";
    },
    .send = [](void* data,
               wl_data_source* wl_data_source,
               const char* mime_type,
               int32_t fd) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.send";

      if (strcmp(mime_type, kClipboardMimeTypeText)) {
        ELINUX_LOG(ERROR) << "Not expected mime_type: " << mime_type;
        return;
      }
      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      // Write the copied data to the clipboard.
      write(fd, self->clipboard_data_.c_str(),
            strlen(self->clipboard_data_.c_str()));
      close(fd);
    },
    .cancelled = [](void* data, wl_data_source* wl_data_source) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.cancelled";

      auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
      self->clipboard_data_ = "";
      if (self->wl_data_source_) {
        wl_data_source_destroy(self->wl_data_source_);
        self->wl_data_source_ = nullptr;
      }
    },
    .dnd_drop_performed = [](void* data,
                             wl_data_source* wl_data_source) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.dnd_drop_performed";
    },
    .dnd_finished = [](void* data, wl_data_source* wl_data_source) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.dnd_finished";
    },
    .action = [](void* data,
                 wl_data_source* wl_data_source,
                 uint32_t dnd_action) -> void {
      ELINUX_LOG(TRACE) << "wl_data_device_listener.action";
    },
};

const zxdg_toplevel_decoration_v1_listener
    ELinuxWindowWayland::kZxdgToplevelDecorationV1Listener = {
        .configure =
            [](void* data,
               struct zxdg_toplevel_decoration_v1* zxdg_toplevel_decoration_v1,
               uint32_t mode) -> void {
          ELINUX_LOG(INFO)
              << "zxdg_toplevel_decoration_v1_listener.configure: mode is "
              << ((mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE)
                      ? "server-side"
                      : "client-side");
          auto self = reinterpret_cast<ELinuxWindowWayland*>(data);
          if (self->view_properties_.use_window_decoration &&
              mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE &&
              !self->window_decorations_) {
            int32_t width_dip = self->view_properties_.width;
            int32_t height_dip = self->view_properties_.height;
            self->CreateDecoration(width_dip, height_dip);
          }
        },
};

ELinuxWindowWayland::ELinuxWindowWayland(
    FlutterDesktopViewProperties view_properties)
    : cursor_info_({"", 0, nullptr}),
      display_valid_(false),
      running_(false),
      maximised_(false),
      is_requested_show_virtual_keyboard_(false),
      xdg_toplevel_(nullptr),
      wl_compositor_(nullptr),
      wl_subcompositor_(nullptr),
      wl_current_surface_(nullptr),
      wl_shm_(nullptr),
      seat_inputs_map_(),
      wl_data_device_manager_(nullptr),
      wl_data_device_(nullptr),
      wl_data_offer_(nullptr),
      wl_data_source_(nullptr),
      serial_(0),
      text_input_serial_(0),
      zwp_text_input_manager_v1_(nullptr),
      zwp_text_input_manager_v3_(nullptr),
      zwp_text_input_v1_(nullptr),
      zwp_text_input_v3_(nullptr),
      wp_presentation_(nullptr),
      wp_presentation_clk_id_(UINT32_MAX),
      window_decorations_(nullptr) {
  view_properties_ = view_properties;
  current_scale_ =
      view_properties.force_scale_factor ? view_properties.scale_factor : 1.0;
  SetRotation(view_properties_.view_rotation);

  auto xcursor_size_string = std::getenv(kXcursorSizeEnvironmentKey);
  cursor_size_ =
      xcursor_size_string ? atoi(xcursor_size_string) : kDefaultPointerSize;
  if (cursor_size_ <= 0) {
    cursor_size_ = kDefaultPointerSize;
  }

  wl_display_ = wl_display_connect(nullptr);
  if (!wl_display_) {
    ELINUX_LOG(ERROR) << "Failed to connect to the Wayland display.";
    return;
  }

  wl_registry_ = wl_display_get_registry(wl_display_);
  if (!wl_registry_) {
    ELINUX_LOG(ERROR) << "Failed to get the wayland registry.";
    return;
  }

  wl_registry_add_listener(wl_registry_, &kWlRegistryListener, this);
  wl_display_roundtrip(wl_display_);

  for (auto& [seat, _] : seat_inputs_map_) {
    if (wl_data_device_manager_ && seat) {
      wl_data_device_ =
          wl_data_device_manager_get_data_device(wl_data_device_manager_, seat);
      wl_data_device_add_listener(wl_data_device_, &kWlDataDeviceListener,
                                  this);
    }

    // Setup text-input protocol for onscreen keyboard inputs.
    {
      if (zwp_text_input_manager_v3_ && seat) {
        zwp_text_input_v3_ = zwp_text_input_manager_v3_get_text_input(
            zwp_text_input_manager_v3_, seat);
        if (!zwp_text_input_v3_) {
          ELINUX_LOG(ERROR) << "Failed to create the text input manager v3.";
          return;
        }
        zwp_text_input_v3_add_listener(zwp_text_input_v3_,
                                       &kZwpTextInputV3Listener, this);
      } else if (zwp_text_input_manager_v1_) {
        zwp_text_input_v1_ = zwp_text_input_manager_v1_create_text_input(
            zwp_text_input_manager_v1_);
        if (!zwp_text_input_v1_) {
          ELINUX_LOG(ERROR) << "Failed to create text input manager v1.";
          return;
        }
        zwp_text_input_v1_add_listener(zwp_text_input_v1_,
                                       &kZwpTextInputV1Listener, this);
      } else {
        // do nothing.
      }
    }
  }

  display_valid_ = true;
  running_ = true;
}

ELinuxWindowWayland::~ELinuxWindowWayland() {
  display_valid_ = false;
  running_ = false;

  for (auto theme : wl_cursor_themes_) {
    wl_cursor_theme_destroy(theme.second);
  }
  wl_cursor_themes_.clear();

  {
    if (zwp_text_input_v1_) {
      zwp_text_input_v1_destroy(zwp_text_input_v1_);
      zwp_text_input_v1_ = nullptr;
    }

    if (zwp_text_input_manager_v1_) {
      zwp_text_input_manager_v1_destroy(zwp_text_input_manager_v1_);
      zwp_text_input_manager_v1_ = nullptr;
    }

    if (zwp_text_input_v3_) {
      zwp_text_input_v3_destroy(zwp_text_input_v3_);
      zwp_text_input_v3_ = nullptr;
    }

    if (zwp_text_input_manager_v3_) {
      zwp_text_input_manager_v3_destroy(zwp_text_input_manager_v3_);
      zwp_text_input_manager_v3_ = nullptr;
    }
  }

  {
    if (zxdg_decoration_manager_v1_) {
      zxdg_decoration_manager_v1_destroy(zxdg_decoration_manager_v1_);
      zxdg_decoration_manager_v1_ = nullptr;
    }

    if (zxdg_toplevel_decoration_v1_) {
      zxdg_toplevel_decoration_v1_destroy(zxdg_toplevel_decoration_v1_);
      zxdg_toplevel_decoration_v1_ = nullptr;
    }
  }

  if (wl_data_offer_) {
    wl_data_offer_destroy(wl_data_offer_);
    wl_data_offer_ = nullptr;
  }

  if (wl_data_source_) {
    wl_data_source_destroy(wl_data_source_);
    wl_data_source_ = nullptr;
  }

  if (wl_data_device_) {
    if (wl_data_device_manager_version_ >=
        WL_DATA_DEVICE_RELEASE_SINCE_VERSION) {
      wl_data_device_release(wl_data_device_);
    } else {
      wl_data_device_destroy(wl_data_device_);
    }
    wl_data_device_ = nullptr;
  }

  if (wl_data_device_manager_) {
    wl_data_device_manager_destroy(wl_data_device_manager_);
    wl_data_device_manager_ = nullptr;
  }

  for (auto& [seat, inputs] : seat_inputs_map_) {
    if (inputs.pointer) {
      wl_pointer_destroy(inputs.pointer);
      inputs.pointer = nullptr;
    }

    if (inputs.touch) {
      wl_touch_destroy(inputs.touch);
      inputs.touch = nullptr;
    }

    if (inputs.keyboard) {
      wl_keyboard_destroy(inputs.keyboard);
      inputs.keyboard = nullptr;
    }

    if (seat) {
      wl_seat_destroy(seat);
    }
  }

  seat_inputs_map_.clear();

  if (wl_output_) {
    wl_output_destroy(wl_output_);
    wl_output_ = nullptr;
  }

  if (wl_shm_) {
    wl_shm_destroy(wl_shm_);
    wl_shm_ = nullptr;
  }

  if (xdg_toplevel_) {
    xdg_toplevel_destroy(xdg_toplevel_);
    xdg_toplevel_ = nullptr;
  }

  if (xdg_wm_base_) {
    xdg_wm_base_destroy(xdg_wm_base_);
    xdg_wm_base_ = nullptr;
  }

  if (wl_compositor_) {
    wl_compositor_destroy(wl_compositor_);
    wl_compositor_ = nullptr;
  }

  if (wl_subcompositor_) {
    wl_subcompositor_destroy(wl_subcompositor_);
    wl_subcompositor_ = nullptr;
  }

  if (wl_registry_) {
    wl_registry_destroy(wl_registry_);
    wl_registry_ = nullptr;
  }

  if (wl_display_) {
    wl_display_flush(wl_display_);
    wl_display_disconnect(wl_display_);
    wl_display_ = nullptr;
  }
}

void ELinuxWindowWayland::SetView(WindowBindingHandlerDelegate* window) {
  binding_handler_delegate_ = window;
}

ELinuxRenderSurfaceTarget* ELinuxWindowWayland::GetRenderSurfaceTarget() const {
  return render_surface_.get();
}

uint16_t ELinuxWindowWayland::GetRotationDegree() const {
  return current_rotation_;
}

double ELinuxWindowWayland::GetDpiScale() {
  return current_scale_;
}

PhysicalWindowBounds ELinuxWindowWayland::GetPhysicalWindowBounds() {
  return {GetCurrentWidth(), GetCurrentHeight()};
}

int32_t ELinuxWindowWayland::GetFrameRate() {
  return frame_rate_;
}

bool ELinuxWindowWayland::DispatchEvent() {
  return DispatchEventWithTimeout(0, -1, -1);
}

bool ELinuxWindowWayland::DispatchEventWithTimeout(uint64_t timeout_ns,
                                                  int task_fd,
                                                  int vsync_fd) {
  const bool deadline_mode = task_fd >= 0 || vsync_fd >= 0 || timeout_ns != 0;
  // The runner supplies a short bounded timeout. Clamp external callers too.
  const auto deadline = std::chrono::steady_clock::now() +
      std::chrono::nanoseconds(std::min<uint64_t>(timeout_ns, 16666667ULL));
  if (!IsValid()) {
    ELINUX_LOG(ERROR) << "Wayland display is invalid.";
    return false;
  }

  if (!running_) {
    return false;
  }

  if (request_redraw_) {
    request_redraw_ = false;
    if (window_decorations_) {
      window_decorations_->Resize(view_properties_.width,
                                  view_properties_.height, current_scale_);
    }

    if (binding_handler_delegate_) {
      binding_handler_delegate_->OnWindowSizeChanged(
          view_properties_.width * current_scale_,
          view_properties_.height * current_scale_ -
              WindowDecorationsPhysicalHeight());
    }
    NotifyDisplayInfoUpdates();
  }

  if (!deadline_mode) {
    // Prepare to call wl_display_read_events.
    while (wl_display_prepare_read(wl_display_) != 0) {
      // If Wayland compositor terminates, -1 is returned.
      auto result = wl_display_dispatch_pending(wl_display_);
      if (result == -1) {
        return false;
      }
    }
    wl_display_flush(wl_display_);

    // Handle Wayland events.
    pollfd fds[] = {
        {wl_display_get_fd(wl_display_), POLLIN},
    };
    if (poll(fds, 1, 0) > 0) {
      auto result = wl_display_read_events(wl_display_);
      if (result == -1) {
        return false;
      }

      result = wl_display_dispatch_pending(wl_display_);
      if (result == -1) {
        return false;
      }
    } else {
      wl_display_cancel_read(wl_display_);
    }
  } else {
    // Reserve a Wayland read before waiting. Every path after a successful
    // prepare_read must either read_events or cancel_read, including EINTR
    // and non-Wayland wakeups. Keep other threads' WSI reads coordinated.
    bool dispatched = false;
    while (wl_display_prepare_read(wl_display_) != 0) {
      const int result = wl_display_dispatch_pending(wl_display_);
      if (result < 0) return false;
      dispatched |= result > 0;
    }
    short events = POLLIN;
    if (wl_display_flush(wl_display_) < 0) {
      if (errno != EAGAIN) {
        wl_display_cancel_read(wl_display_);
        return false;
      }
      events |= POLLOUT;
    }
    pollfd fds[] = {
        {wl_display_get_fd(wl_display_), events, 0},
        {task_fd, POLLIN, 0},
        {vsync_fd, POLLIN, 0},
    };
    // Pending callbacks may already have changed the state or posted work.
    const auto remaining = dispatched || request_redraw_
        ? std::chrono::nanoseconds::zero()
        : std::max(std::chrono::nanoseconds::zero(),
                   std::chrono::duration_cast<std::chrono::nanoseconds>(
                       deadline - std::chrono::steady_clock::now()));
    const timespec timeout{static_cast<time_t>(remaining.count() / 1000000000),
                           static_cast<long>(remaining.count() % 1000000000)};
#ifdef USE_VULKAN
    const bool tracing = vulkan_trace::Enabled();
    const uint64_t wait_begin = tracing ? vulkan_trace::Now() : 0;
#endif
    const int result = ppoll(fds, 3, &timeout, nullptr);
    const int poll_errno = result < 0 ? errno : 0;
    const short failure = POLLERR | POLLHUP | POLLNVAL;
#ifdef USE_VULKAN
    if (tracing) {
      const uint64_t wake_mask = ((fds[0].revents & POLLIN) ? 1 : 0) |
                                 ((fds[1].revents & POLLIN) ? 2 : 0) |
                                 ((fds[2].revents & POLLIN) ? 4 : 0) |
                                 ((fds[0].revents & POLLOUT) ? 8 : 0);
      vulkan_trace::Record("platform_wait", 0, remaining.count(),
          vulkan_trace::Now() - wait_begin, wake_mask, poll_errno);
    }
#endif
    if (result > 0 && !(fds[0].revents & failure) &&
        (fds[0].revents & POLLIN)) {
      if (wl_display_read_events(wl_display_) < 0) return false;
    } else {
      wl_display_cancel_read(wl_display_);
    }
    if ((result < 0 && poll_errno != EINTR) ||
        (fds[0].revents & failure) || (fds[1].revents & failure) ||
        (fds[2].revents & failure)) {
      ELINUX_LOG(ERROR) << "Deadline event poll failed.";
      return false;
    }
    // POLLOUT-only wakeups retry flush on the next pass. Dispatch the default
    // queue even after cancel_read: WSI may have queued events on another thread.
    if (wl_display_dispatch_pending(wl_display_) < 0) return false;
    // Leave task and vsync eventfds to their owners to drain under their locks.
  }

  // Consume newly dispatched presentation feedback before scheduling vsync.
  if (binding_handler_delegate_) {
    const int32_t rate = frame_rate_ > 0 ? frame_rate_ : 60000;
    const uint64_t interval = 1000000000000ULL / rate;
    binding_handler_delegate_->OnVsync(last_frame_time_nanos_, interval);
  }

  gamepad_input_.Poll(activated_, [this](const char* action, bool pressed) {
    if (binding_handler_delegate_) {
      binding_handler_delegate_->OnGamepadEvent(action, pressed);
    }
  });
  return true;
}

bool ELinuxWindowWayland::CreateRenderSurface(int32_t width_px,
                                              int32_t height_px,
                                              bool enable_impeller) {
  enable_impeller_ = enable_impeller;

#ifdef USE_VULKAN
  if (VulkanRendererSelected() && !LoadVulkanLoader()) {
    MarkVulkanStartupFailure();
    return false;
  }
#endif

  if (!display_valid_) {
    ELINUX_LOG(ERROR) << "Wayland display is invalid.";
    return false;
  }

  if (!wl_compositor_) {
    ELINUX_LOG(ERROR) << "Wl_compositor is invalid";
    return false;
  }

  if (!xdg_wm_base_) {
    ELINUX_LOG(ERROR) << "Xdg-shell is invalid";
    return false;
  }

  if (view_properties_.view_mode == FlutterDesktopViewMode::kFullscreen) {
    if (view_properties_.force_scale_factor && display_max_width_ > 0 &&
        display_max_height_ > 0) {
      // When force_scale_factor is active, the surface must be the native
      // display resolution (display_max). Using display_max directly avoids
      // floating-point rounding when current_scale_ is non-integer (e.g. 1.3).
      width_px = display_max_width_;
      height_px = display_max_height_;
    } else {
      width_px = view_properties_.width * current_scale_;
      height_px = view_properties_.height * current_scale_;
    }
  }

  ELINUX_LOG(TRACE) << "Created the Wayland surface: " << width_px << "x"
                    << height_px;
  if (view_properties_.use_mouse_cursor) {
    wl_cursor_surface_ = wl_compositor_create_surface(wl_compositor_);
    if (!wl_cursor_surface_) {
      ELINUX_LOG(ERROR)
          << "Failed to create the compositor surface for cursor.";
      return false;
    }
  }

  if (current_rotation_ == 90 || current_rotation_ == 270) {
    std::swap(width_px, height_px);
  }
  native_window_ = std::make_unique<NativeWindowWayland>(
      wl_compositor_, width_px, height_px, view_properties_.enable_vsync,
      !VulkanRendererSelected());
  if (!native_window_->IsValid()) return false;

  wl_surface_add_listener(native_window_->Surface(), &kWlSurfaceListener, this);

  xdg_surface_ =
      xdg_wm_base_get_xdg_surface(xdg_wm_base_, native_window_->Surface());
  if (!xdg_surface_) {
    ELINUX_LOG(ERROR) << "Failed to get the xdg surface.";
    return false;
  }
  xdg_surface_add_listener(xdg_surface_, &kXdgSurfaceListener, this);

  xdg_toplevel_ = xdg_surface_get_toplevel(xdg_surface_);
  if (view_properties_.title != nullptr) {
    xdg_toplevel_set_title(xdg_toplevel_, view_properties_.title);
  }
  if (view_properties_.app_id != nullptr) {
    xdg_toplevel_set_app_id(xdg_toplevel_, view_properties_.app_id);
  }
  xdg_toplevel_add_listener(xdg_toplevel_, &kXdgToplevelListener, this);
  wl_surface_set_buffer_scale(native_window_->Surface(), current_scale_);

  {
    auto* callback = wl_surface_frame(native_window_->Surface());
    wl_callback_add_listener(callback, &kWlSurfaceFrameListener, this);

    if (wp_presentation_) {
      wp_presentation_feedback_add_listener(
          ::wp_presentation_feedback(wp_presentation_,
                                     native_window_->Surface()),
          &kWpPresentationFeedbackListener, this);
    }
  }

  if (view_properties_.view_mode == FlutterDesktopViewMode::kFullscreen) {
    xdg_toplevel_set_fullscreen(xdg_toplevel_, NULL);
  }

  wait_for_configure_ = true;
  wl_surface_commit(native_window_->Surface());

  if (!VulkanRendererSelected()) {
    render_surface_ = std::make_unique<SurfaceGl>(std::make_unique<ContextEgl>(
        std::make_unique<EnvironmentEgl>(EGL_PLATFORM_WAYLAND_KHR, wl_display_),
        enable_impeller));
    if (!render_surface_->SetNativeWindow(native_window_.get())) return false;
  }

  if (view_properties_.use_window_decoration) {
    if (zxdg_decoration_manager_v1_) {
      ELINUX_LOG(INFO) << "Use server-side xdg-decoration mode";
      zxdg_toplevel_decoration_v1_ =
          zxdg_decoration_manager_v1_get_toplevel_decoration(
              zxdg_decoration_manager_v1_, xdg_toplevel_);
      zxdg_toplevel_decoration_v1_set_mode(
          zxdg_toplevel_decoration_v1_,
          ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
      zxdg_toplevel_decoration_v1_add_listener(
          zxdg_toplevel_decoration_v1_, &kZxdgToplevelDecorationV1Listener,
          this);
    } else {
      int32_t width_dip = width_px / current_scale_;
      int32_t height_dip = height_px / current_scale_;
      CreateDecoration(width_dip, height_dip);
    }
  }

  // Wait for making sure that xdg_surface has been configured.
  while (wait_for_configure_) {
    if (wl_display_dispatch(wl_display_) == -1 || !running_) return false;
  }

#ifdef USE_VULKAN
  if (VulkanRendererSelected()) {
    // The initial configure may replace the requested dimensions (tiling WM).
    if (current_rotation_ != 0) {
      ELINUX_LOG(ERROR) << "Vulkan runner does not support rotated views yet.";
      MarkVulkanStartupFailure();
      return false;
    }
    const char* gpu = std::getenv("SONY_VULKAN_GPU");
    const char* validation = std::getenv("SONY_VULKAN_VALIDATION");
    vulkan_context_ = std::make_unique<ContextVulkan>();
    if (!vulkan_context_->Initialize(wl_display_, native_window_->Surface(),
                                     gpu ? gpu : "",
                                     validation && std::string(validation) == "1", true)) {
      MarkVulkanStartupFailure();
      return false;
    }
    vulkan_bridge_ = std::make_unique<ImpellerVulkanBridge>(*vulkan_context_);
    if (!vulkan_bridge_->Initialize(GetCurrentWidth(), GetCurrentHeight())) {
      MarkVulkanStartupFailure();
      return false;
    }
    SetStartupGpuName(vulkan_context_->properties().deviceName);
  }
#endif
  return true;
}

void ELinuxWindowWayland::CreateDecoration(int32_t width_dip,
                                           int32_t height_dip) {
  // The legacy client decoration renderer creates an EGL context.
  // Use compositor decorations or an undecorated surface for Vulkan.
  if (VulkanRendererSelected()) return;
  if (window_decorations_) {
    ELINUX_LOG(WARNING) << "Window decoration has already created";
    return;
  }

  window_decorations_ = std::make_unique<WindowDecorationsWayland>(
      wl_display_, wl_compositor_, wl_subcompositor_, native_window_->Surface(),
      width_dip, height_dip, current_scale_, enable_impeller_,
      view_properties_.enable_vsync);
}

void ELinuxWindowWayland::DestroyRenderSurface() {
  // The view has already stopped Flutter before destroying its surface.
  if (window_decorations_) {
    window_decorations_ = nullptr;
  }
#ifdef USE_VULKAN
  vulkan_bridge_.reset();
  vulkan_context_.reset();
#endif
  render_surface_ = nullptr;
  if (zxdg_toplevel_decoration_v1_) {
    zxdg_toplevel_decoration_v1_destroy(zxdg_toplevel_decoration_v1_);
    zxdg_toplevel_decoration_v1_ = nullptr;
  }
  if (xdg_toplevel_) {
    xdg_toplevel_destroy(xdg_toplevel_);
    xdg_toplevel_ = nullptr;
  }
  if (xdg_surface_) {
    xdg_surface_destroy(xdg_surface_);
    xdg_surface_ = nullptr;
  }
  native_window_ = nullptr;

  if (wl_cursor_surface_) {
    wl_surface_destroy(wl_cursor_surface_);
    wl_cursor_surface_ = nullptr;
  }
}

void ELinuxWindowWayland::UpdateVirtualKeyboardStatus(
    const bool show,
    const std::string& input_type) {
  // Not supported virtual keyboard.
  if (!(zwp_text_input_v1_ || zwp_text_input_v3_) || seat_inputs_map_.empty()) {
    return;
  }

  text_input_type_ = input_type;
  is_requested_show_virtual_keyboard_ = show;
  if (is_requested_show_virtual_keyboard_) {
    ShowVirtualKeyboard();
  } else {
    DismissVirtualKeybaord();
  }
}

void ELinuxWindowWayland::UpdateFlutterCursor(const std::string& cursor_name) {
  if (view_properties_.use_mouse_cursor) {
    if (!cursor_info_.pointer) {
      return;
    }
    if (cursor_name.compare(cursor_info_.cursor_name) == 0) {
      return;
    }
    cursor_info_.cursor_name = cursor_name;

    if (cursor_name.compare(kCursorNameNone) == 0) {
      // Turn off the cursor.
      wl_pointer_set_cursor(cursor_info_.pointer, cursor_info_.serial,
                            wl_cursor_surface_, 0, 0);
      wl_surface_attach(wl_cursor_surface_, nullptr, 0, 0);
      wl_surface_damage(wl_cursor_surface_, 0, 0, 0, 0);
      wl_surface_commit(wl_cursor_surface_);
      return;
    }

    auto wl_cursor = GetWlCursor(cursor_name, cursor_size_ * current_scale_);
    if (!wl_cursor) {
      return;
    }
    auto image = wl_cursor->images[0];
    auto buffer = wl_cursor_image_get_buffer(image);
    if (buffer) {
      wl_pointer_set_cursor(
          cursor_info_.pointer, cursor_info_.serial, wl_cursor_surface_,
          image->hotspot_x / current_scale_, image->hotspot_y / current_scale_);
      wl_surface_attach(wl_cursor_surface_, buffer, 0, 0);
      wl_surface_damage(wl_cursor_surface_, 0, 0, image->width, image->height);
      wl_surface_set_buffer_scale(wl_cursor_surface_, current_scale_);
      wl_surface_commit(wl_cursor_surface_);
    }
  }
}

std::string ELinuxWindowWayland::GetClipboardData() {
  // If we own the data source, we can return the local data directly.
  // This avoids a synchronous read() and prevents a deadlock when
  // pasting data copied from this app.
  if (wl_data_source_) {
    return clipboard_data_;
  }

  std::string str = "";

  if (wl_data_offer_) {
    int fd[2];
    if (pipe2(fd, O_CLOEXEC) == -1) {
      return str;
    }

    wl_data_offer_receive(wl_data_offer_, kClipboardMimeTypeText, fd[1]);
    close(fd[1]);
    wl_display_dispatch(wl_display_);

    char buf[256];
    int len;
    // Read data form the clipboard.
    while ((len = read(fd[0], buf, sizeof(buf))) > 0) {
      str.append(buf, len);
    }
    close(fd[0]);
    return str;
  }

  return str;
}

void ELinuxWindowWayland::SetClipboardData(const std::string& data) {
  clipboard_data_ = data;
  if (wl_data_device_manager_) {
    if (wl_data_source_) {
      wl_data_source_destroy(wl_data_source_);
      wl_data_source_ = nullptr;
    }

    wl_data_source_ =
        wl_data_device_manager_create_data_source(wl_data_device_manager_);
    if (!wl_data_source_) {
      return;
    }

    wl_data_source_offer(wl_data_source_, kClipboardMimeTypeText);
    wl_data_source_add_listener(wl_data_source_, &kWlDataSourceListener, this);
    wl_data_device_set_selection(wl_data_device_, wl_data_source_, serial_);
  }
}

bool ELinuxWindowWayland::IsValid() const {
#ifdef USE_VULKAN
  if (VulkanRendererSelected()) {
    return display_valid_ && native_window_ && native_window_->IsValid() &&
           vulkan_bridge_ && !vulkan_bridge_->failed();
  }
#endif
  if (!display_valid_ || !native_window_ || !render_surface_ ||
      !native_window_->IsValid() || !render_surface_->IsValid()) {
    return false;
  }
  return true;
}

void ELinuxWindowWayland::WlRegistryHandler(wl_registry* wl_registry,
                                            uint32_t name,
                                            const char* interface,
                                            uint32_t version) {
  if (!strcmp(interface, wl_compositor_interface.name)) {
    constexpr uint32_t kMaxVersion = 5;
    wl_compositor_ = static_cast<decltype(wl_compositor_)>(
        wl_registry_bind(wl_registry, name, &wl_compositor_interface,
                         std::min(kMaxVersion, version)));
    return;
  }

  if (!strcmp(interface, wl_subcompositor_interface.name)) {
    constexpr uint32_t kMaxVersion = 1;
    wl_subcompositor_ = static_cast<wl_subcompositor*>(wl_registry_bind(
        wl_registry, name, &wl_subcompositor_interface, kMaxVersion));
  }

  if (!strcmp(interface, xdg_wm_base_interface.name)) {
    constexpr uint32_t kMaxVersion = 3;
    xdg_wm_base_ = static_cast<decltype(xdg_wm_base_)>(
        wl_registry_bind(wl_registry, name, &xdg_wm_base_interface,
                         std::min(kMaxVersion, version)));
    xdg_wm_base_add_listener(xdg_wm_base_, &kXdgWmBaseListener, this);
    return;
  }

  if (!strcmp(interface, wl_seat_interface.name)) {
    constexpr uint32_t kMaxVersion = 4;
    auto [inserted, _] =
        seat_inputs_map_.emplace(static_cast<wl_seat*>(wl_registry_bind(
                                     wl_registry, name, &wl_seat_interface,
                                     std::min(kMaxVersion, version))),
                                 seat_inputs());
    registry_names_to_seat_ptr_.emplace(name, inserted->first);
    wl_seat_add_listener(inserted->first, &kWlSeatListener, this);
    return;
  }

  if (!strcmp(interface, wl_output_interface.name)) {
    constexpr uint32_t kMaxVersion = 2;
    wl_output_ = static_cast<decltype(wl_output_)>(
        wl_registry_bind(wl_registry, name, &wl_output_interface,
                         std::min(kMaxVersion, version)));
    wl_output_add_listener(wl_output_, &kWlOutputListener, this);
    return;
  }

  if (!strcmp(interface, wl_shm_interface.name)) {
    if (view_properties_.use_mouse_cursor) {
      constexpr uint32_t kMaxVersion = 1;
      wl_shm_ = static_cast<decltype(wl_shm_)>(
          wl_registry_bind(wl_registry, name, &wl_shm_interface, kMaxVersion));
    }
    return;
  }

  if (!strcmp(interface, kZwpTextInputManagerV1)) {
    if (view_properties_.use_onscreen_keyboard) {
      constexpr uint32_t kMaxVersion = 1;
      zwp_text_input_manager_v1_ =
          static_cast<decltype(zwp_text_input_manager_v1_)>(wl_registry_bind(
              wl_registry, name, &zwp_text_input_manager_v1_interface,
              kMaxVersion));
    }
    return;
  }

  if (!strcmp(interface, kZwpTextInputManagerV3)) {
    if (view_properties_.use_onscreen_keyboard) {
      constexpr uint32_t kMaxVersion = 1;
      zwp_text_input_manager_v3_ =
          static_cast<decltype(zwp_text_input_manager_v3_)>(wl_registry_bind(
              wl_registry, name, &zwp_text_input_manager_v3_interface,
              std::min(kMaxVersion, version)));
    }
    return;
  }

  if (!strcmp(interface, wl_data_device_manager_interface.name)) {
    // Save the version of wl_data_device_manager because the release method of
    // wl_data_device differs depending on it. Since wl_data_device_manager has
    // been released up to version 3, set the upper limit to 3.
    constexpr uint32_t kMaxVersion = 3;
    wl_data_device_manager_version_ = std::min(kMaxVersion, version);
    wl_data_device_manager_ = static_cast<decltype(wl_data_device_manager_)>(
        wl_registry_bind(wl_registry, name, &wl_data_device_manager_interface,
                         wl_data_device_manager_version_));
    return;
  }

  if (!strcmp(interface, wp_presentation_interface.name)) {
    constexpr uint32_t kMaxVersion = 1;
    wp_presentation_ = static_cast<decltype(wp_presentation_)>(wl_registry_bind(
        wl_registry, name, &wp_presentation_interface, kMaxVersion));
    wp_presentation_add_listener(wp_presentation_, &kWpPresentationListener,
                                 this);
    return;
  }

  if (!strcmp(interface, kZxdgDecorationManagerV1)) {
    constexpr uint32_t kMaxVersion = 1;
    zxdg_decoration_manager_v1_ =
        static_cast<decltype(zxdg_decoration_manager_v1_)>(wl_registry_bind(
            wl_registry, name, &zxdg_decoration_manager_v1_interface,
            std::min(kMaxVersion, version)));
    return;
  }
}

void ELinuxWindowWayland::WlUnRegistryHandler(wl_registry* wl_registry,
                                              uint32_t name) {
  // Just remove seats for now, as we don't need to do anything else.
  // But there is also no interface name here.
  auto seat_iter = registry_names_to_seat_ptr_.find(name);
  if (seat_iter != registry_names_to_seat_ptr_.end()) {
    auto seat = seat_iter->second;
    auto seat_inputs_iter = seat_inputs_map_.find(seat);
    if (seat_inputs_iter != seat_inputs_map_.end()) {
      auto& inputs = seat_inputs_iter->second;
      if (inputs.pointer) {
        if (cursor_info_.pointer == inputs.pointer) {
          cursor_info_.pointer = nullptr;
        }
        wl_pointer_release(inputs.pointer);
        inputs.pointer = nullptr;
      }
      if (inputs.touch) {
        wl_touch_release(inputs.touch);
        inputs.touch = nullptr;
      }
      if (inputs.keyboard) {
        wl_keyboard_release(inputs.keyboard);
        inputs.keyboard = nullptr;
      }
      seat_inputs_map_.erase(seat_inputs_iter);
    }
    if (seat) {
      wl_seat_destroy(seat);
    }
    registry_names_to_seat_ptr_.erase(name);
  }
}

bool ELinuxWindowWayland::LoadCursorTheme(uint32_t size) {
  if (!wl_shm_) {
    ELINUX_LOG(ERROR) << "Failed to load cursor theme because shared memory "
                         "buffers are not available.";
    return false;
  }

  auto theme = wl_cursor_theme_load(nullptr, size, wl_shm_);
  if (!theme) {
    ELINUX_LOG(ERROR) << "Failed to load cursor theme for size: " << size;
    return false;
  }

  wl_cursor_themes_[size] = theme;

  std::vector<std::string> wl_cursor_names{
      kWlCursorThemeLeftPtr,
      kWlCursorThemeBottomLeftCorner,
      kWlCursorThemeBottomRightCorner,
      kWlCursorThemeBottomSide,
      kWlCursorThemeGrabbing,
      kWlCursorThemeLeftSide,
      kWlCursorThemeRightSide,
      kWlCursorThemeTopLeftCorner,
      kWlCursorThemeTopRightCorner,
      kWlCursorThemeTopSide,
      kWlCursorThemeXterm,
      kWlCursorThemeHand1,
      kWlCursorThemeWatch,
  };

  std::unordered_map<std::string, wl_cursor*> cursor_list;

  for (const auto& cursor_name : wl_cursor_names) {
    auto wl_cursor = wl_cursor_theme_get_cursor(theme, cursor_name.c_str());
    if (!wl_cursor) {
      ELINUX_LOG(ERROR) << "Unsupported cursor theme: " << cursor_name.c_str();
      continue;
    }
    cursor_list[cursor_name] = wl_cursor;
  }

  supported_wl_cursor_list_.insert(std::make_pair(size, cursor_list));

  return true;
}

wl_cursor* ELinuxWindowWayland::GetWlCursor(const std::string& cursor_name,
                                            uint32_t size) {
  // Convert the cursor theme name from Flutter's cursor value to Wayland's one.
  // However, Wayland has not all cursor themes corresponding to Flutter.
  // If there is no Wayland's cursor theme corresponding to the Flutter's cursor
  // name, it is defined as empty.
  // If empty, the default cursor theme(left_ptr) will be displayed.
  static const std::unordered_map<std::string, std::string>
      flutter_to_wayland_cursor_map = {
          {"alias", ""},
          {"allScroll", ""},
          {"basic", kWlCursorThemeLeftPtr},
          {"cell", ""},
          {"click", kWlCursorThemeHand1},
          {"contextMenu", ""},
          {"copy", ""},
          {"forbidden", ""},
          {"grab", ""},
          {"grabbing", kWlCursorThemeGrabbing},
          {"help", ""},
          {"move", ""},
          {"noDrop", ""},
          {"precise", ""},
          {"progress", ""},
          {"text", kWlCursorThemeXterm},
          {"resizeColumn", ""},
          {"resizeDown", kWlCursorThemeBottomSide},
          {"resizeDownLeft", kWlCursorThemeBottomLeftCorner},
          {"resizeDownRight", kWlCursorThemeBottomRightCorner},
          {"resizeLeft", kWlCursorThemeLeftSide},
          {"resizeLeftRight", ""},
          {"resizeRight", kWlCursorThemeRightSide},
          {"resizeRow", ""},
          {"resizeUp", kWlCursorThemeTopSide},
          {"resizeUpDown", ""},
          {"resizeUpLeft", kWlCursorThemeTopLeftCorner},
          {"resizeUpRight", kWlCursorThemeTopRightCorner},
          {"resizeUpLeftDownRight", ""},
          {"resizeUpRightDownLeft", ""},
          {"verticalText", ""},
          {"wait", kWlCursorThemeWatch},
          {"zoomIn", ""},
          {"zoomOut", ""},
      };

  if (supported_wl_cursor_list_.find(size) == supported_wl_cursor_list_.end()) {
    if (!LoadCursorTheme(size)) {
      return nullptr;
    }
  }

  auto cursor_list = supported_wl_cursor_list_.at(size);

  if (flutter_to_wayland_cursor_map.find(cursor_name) !=
      flutter_to_wayland_cursor_map.end()) {
    auto theme = flutter_to_wayland_cursor_map.at(cursor_name);
    if (!theme.empty() && cursor_list.find(theme) != cursor_list.end()) {
      return cursor_list[theme];
    }
  }

  ELINUX_LOG(ERROR) << "Unsupported cursor: " << cursor_name.c_str();
  return cursor_list[kWlCursorThemeLeftPtr];
}

void ELinuxWindowWayland::ShowVirtualKeyboard() {
  if (zwp_text_input_v3_) {
    // I'm not sure the reason, but enable needs to be called twice.
    zwp_text_input_v3_enable(zwp_text_input_v3_);
    zwp_text_input_v3_commit(zwp_text_input_v3_);
    zwp_text_input_v3_enable(zwp_text_input_v3_);
    zwp_text_input_v3_commit(zwp_text_input_v3_);

    // Map Flutter input types to Wayland content purposes.
    uint32_t hint = ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE;
    uint32_t purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;

    if (text_input_type_ == "TextInputType.number") {
      purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER;
    } else if (text_input_type_ == "TextInputType.phone") {
      purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PHONE;
    } else if (text_input_type_ == "TextInputType.emailAddress") {
      purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_EMAIL;
    } else if (text_input_type_ == "TextInputType.url") {
      purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_URL;
    } else if (text_input_type_ == "TextInputType.visiblePassword") {
      purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD;
    } else if (text_input_type_ == "TextInputType.multiline") {
      hint |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_MULTILINE;
    }

    zwp_text_input_v3_set_content_type(zwp_text_input_v3_, hint,
                                       purpose);  // Untested code path
    zwp_text_input_v3_commit(zwp_text_input_v3_);
  } else {
    if (native_window_) {
      // Map Flutter input types to Wayland v1 content purposes.
      uint32_t hint = ZWP_TEXT_INPUT_V1_CONTENT_HINT_NONE;
      uint32_t purpose = ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_NORMAL;

      if (text_input_type_ == "TextInputType.number") {
        purpose = ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_NUMBER;
      } else if (text_input_type_ == "TextInputType.phone") {
        purpose = ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_PHONE;
      } else if (text_input_type_ == "TextInputType.emailAddress") {
        purpose = ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_EMAIL;
      } else if (text_input_type_ == "TextInputType.url") {
        purpose = ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_URL;
      } else if (text_input_type_ == "TextInputType.visiblePassword") {
        purpose = ZWP_TEXT_INPUT_V1_CONTENT_PURPOSE_PASSWORD;
      } else if (text_input_type_ == "TextInputType.multiline") {
        hint |= ZWP_TEXT_INPUT_V1_CONTENT_HINT_MULTILINE;
      }

      zwp_text_input_v1_activate(zwp_text_input_v1_,
                                 seat_inputs_map_.begin()->first,
                                 native_window_->Surface());
      zwp_text_input_v1_set_content_type(zwp_text_input_v1_, hint, purpose);
      zwp_text_input_v1_commit_state(zwp_text_input_v1_, ++text_input_serial_);
      zwp_text_input_v1_show_input_panel(zwp_text_input_v1_);
    }
  }
}

void ELinuxWindowWayland::DismissVirtualKeybaord() {
  if (zwp_text_input_v3_) {
    zwp_text_input_v3_disable(zwp_text_input_v3_);
    zwp_text_input_v3_commit(zwp_text_input_v3_);
  } else {
    zwp_text_input_v1_deactivate(zwp_text_input_v1_,
                                 seat_inputs_map_.begin()->first);
  }
}

void ELinuxWindowWayland::UpdateWindowScale() {
  if (view_properties_.force_scale_factor) {
    return;
  }

  double scale_factor = 1.0;
  for (auto output_id : entered_outputs_) {
    if (wl_output_scale_factors_.find(output_id) ==
        wl_output_scale_factors_.end())
      continue;

    auto output_scale_factor = wl_output_scale_factors_.at(output_id);
    if (output_scale_factor > scale_factor)
      scale_factor = output_scale_factor;
  }

  if (current_scale_ == scale_factor) {
    return;
  }

  ELINUX_LOG(TRACE) << "Window scale has changed: " << scale_factor;
  current_scale_ = scale_factor;

  wl_surface_set_buffer_scale(native_window_->Surface(), current_scale_);
  request_redraw_ = true;
}

uint32_t ELinuxWindowWayland::WindowDecorationsPhysicalHeight() const {
  if (!window_decorations_) {
    return 0;
  }

  return window_decorations_->Height() * current_scale_;
}

}  // namespace flutter
