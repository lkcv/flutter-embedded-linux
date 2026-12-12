// Copyright 2021 Sony Corporation. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter_window.h"

#include <poll.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <limits>
#include <cmath>
#include <iostream>
#include <thread>

#include "flutter/generated_plugin_registrant.h"
#include "flutter/shell/platform/linux_embedded/runtime_options.h"

FlutterWindow::FlutterWindow(
    const flutter::FlutterViewController::ViewProperties view_properties,
    const flutter::DartProject project)
    : view_properties_(view_properties), project_(project) {}

bool FlutterWindow::OnCreate() {
  flutter_view_controller_ = std::make_unique<flutter::FlutterViewController>(
      view_properties_, project_);

  // Ensure that basic setup of the controller was successful.
  if (!flutter_view_controller_->engine() ||
      !flutter_view_controller_->view()) {
    return false;
  }

  // Register Flutter plugins.
  RegisterPlugins(flutter_view_controller_->engine());

  return true;
}

void FlutterWindow::OnDestroy() {
  if (flutter_view_controller_) {
    flutter_view_controller_ = nullptr;
  }
}

void FlutterWindow::Run() {
  if (flutter::DeadlineEventLoopEnabled()) {
    if (flutter::RendererVerbose()) {
      std::cerr << "Platform event loop: deadline (ppoll)" << std::endl;
    }
    auto* engine = flutter_view_controller_->engine();
    auto* view = flutter_view_controller_->view();
    // Retain periodic gamepad polling and lifecycle redraw checks even when
    // no Wayland or engine event arrives. No whole-millisecond rounding.
    do {
      const auto delay = engine->ProcessMessages();
      const int32_t rate = view->GetFrameRate();
      const auto poll_cap = std::chrono::nanoseconds(
          std::min<uint64_t>(1000000000000ULL / (rate > 0 ? rate : 60000),
                             16666667ULL));
      const auto wait = std::max(std::chrono::nanoseconds::zero(),
                                 std::min(delay, poll_cap));
      if (!view->DispatchEventWithTimeout(wait.count())) return;
    } while (true);
  }

  // Legacy polling path, optionally interruptible by a vsync request.
  int vsync_fd = flutter_view_controller_->engine()->GetVsyncWakeupFd();
  if (vsync_fd >= 0) {
    if (flutter::RendererVerbose()) {
      std::cerr << "Vsync wakeup: eventfd" << std::endl;
    }
  }
  // Main loop.
  auto next_flutter_event_time =
      std::chrono::steady_clock::time_point::clock::now();
  while (flutter_view_controller_->view()->DispatchEvent()) {
    // Wait until the next event.
    {
      auto wait_duration =
          std::max(std::chrono::nanoseconds(0),
                   next_flutter_event_time -
                       std::chrono::steady_clock::time_point::clock::now());
      const auto wait_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(wait_duration);
      if (vsync_fd >= 0) {
        pollfd fd{vsync_fd, POLLIN, 0};
        const int timeout = static_cast<int>(std::min<int64_t>(
            wait_ms.count(), std::numeric_limits<int>::max()));
        const int result = poll(&fd, 1, timeout);
        // The waiter, not the runner, drains the fd with its baton.
        // EINTR simply lets the loop dispatch again.
        if ((result < 0 && errno != EINTR) ||
            (result > 0 && (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))) {
          std::cerr << "Vsync wakeup poll failed; using polling." << std::endl;
          vsync_fd = -1;
          std::this_thread::sleep_for(wait_ms);
        }
      } else {
        std::this_thread::sleep_for(wait_ms);
      }
    }

    // Processes any pending events in the Flutter engine, and returns the
    // number of nanoseconds until the next scheduled event (or max, if none).
    auto wait_duration = flutter_view_controller_->engine()->ProcessMessages();
    {
      auto next_event_time = std::chrono::steady_clock::time_point::max();
      if (wait_duration != std::chrono::nanoseconds::max()) {
        next_event_time =
            std::min(next_event_time,
                     std::chrono::steady_clock::time_point::clock::now() +
                         wait_duration);
      } else {
        // Wait for the next frame if no events.
        auto frame_rate = flutter_view_controller_->view()->GetFrameRate();
        next_event_time = std::min(
            next_event_time,
            std::chrono::steady_clock::time_point::clock::now() +
                std::chrono::milliseconds(
                    static_cast<int>(std::trunc(1000000.0 / frame_rate))));
      }
      next_flutter_event_time =
          std::max(next_flutter_event_time, next_event_time);
    }
  }
}
