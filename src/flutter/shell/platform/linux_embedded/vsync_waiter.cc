// Copyright 2021 Sony Corporation. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/shell/platform/linux_embedded/vsync_waiter.h"

#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/eventfd.h>
#include <unistd.h>

#ifdef USE_VULKAN
#include "flutter/shell/platform/linux_embedded/vulkan_trace.h"
#endif

#include "flutter/shell/platform/embedder/embedder.h"
#include "flutter/shell/platform/linux_embedded/logger.h"
#include "flutter/shell/platform/linux_embedded/runtime_options.h"

namespace flutter {

VsyncWaiter::VsyncWaiter() : event_counter_(0) {
  const char* prediction = RendererOption("SONY_VSYNC_PREDICTION",
                                          "stable", "legacy");
  hold_prediction_ =
      prediction && std::strcmp(prediction, "stable-hold") == 0;
  // Keep the experimental name as an alias for the consolidated predictor.
  stable_prediction_ =
      hold_prediction_ ||
      (prediction && (std::strcmp(prediction, "stable") == 0 ||
                      std::strcmp(prediction, "stable-sampled") == 0));
  // Auto scales with the current refresh interval; numeric overrides remain.
  const char* phase = RendererOption("SONY_VSYNC_PHASE_US", "auto", "0");
  if (phase && stable_prediction_ && std::strcmp(phase, "auto") == 0) {
    refresh_relative_phase_ = true;
  } else if (phase && stable_prediction_) {
    char* end = nullptr;
    errno = 0;
    const long us = std::strtol(phase, &end, 10);
    if (!errno && end != phase && *end == '\0' && us >= 0 && us <= 6000) {
      phase_offset_ns_ = static_cast<uint64_t>(us) * 1000;
    } else {
      ELINUX_LOG(ERROR) << "Invalid SONY_VSYNC_PHASE_US; using zero.";
    }
  }
  const char* enabled = RendererOption("SONY_VSYNC_WAKEUP", "1", "0");
  if (enabled && std::strcmp(enabled, "1") == 0) {
    wakeup_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ < 0) {
      ELINUX_LOG(ERROR) << "Failed to create vsync wakeup fd; using polling.";
    }
  }
}

VsyncWaiter::~VsyncWaiter() {
  if (wakeup_fd_ >= 0) {
    close(wakeup_fd_);
  }
}

void VsyncWaiter::NotifyWaitForVsync(intptr_t baton) {
  std::lock_guard<std::mutex> lk(mutex_);
  baton_ = baton;
  event_counter_++;
#ifdef USE_VULKAN
  vulkan_trace::Record("vsync_request", 0, static_cast<uint64_t>(baton));
#endif
  // Signal while holding the same mutex used to consume the baton.
  if (wakeup_fd_ >= 0) {
    const uint64_t value = 1;
    ssize_t result;
    do {
      result = write(wakeup_fd_, &value, sizeof(value));
    } while (result < 0 && errno == EINTR);
    // EAGAIN means the descriptor is already readable.
    if (result < 0 && errno != EAGAIN) {
      ELINUX_LOG(ERROR) << "Failed to signal vsync wakeup fd.";
    }
  }
}

void VsyncWaiter::NotifyVsync(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                              FlutterEngineProcTable* embedder_api,
                              uint64_t frame_start_time_nanos,
                              uint64_t frame_target_time_nanos,
                              uint64_t presentation_anchor_nanos) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (event_counter_ > 0 && baton_ != 0) {
    assert(event_counter_ == 1);
    event_counter_--;
    // Consume the wakeup together with its baton. A later request cannot
    // signal until this mutex is released, so its notification is not lost.
    if (wakeup_fd_ >= 0) {
      uint64_t value;
      ssize_t result;
      do {
        result = read(wakeup_fd_, &value, sizeof(value));
      } while (result < 0 && errno == EINTR);
      if (result < 0 && errno != EAGAIN) {
        ELINUX_LOG(ERROR) << "Failed to drain vsync wakeup fd.";
      }
    }
    uint64_t valid_anchor = 0;
    if (stable_prediction_) {
      const uint64_t now = embedder_api->GetCurrentTime();
      const VsyncTiming unshifted{frame_start_time_nanos,
                                  frame_target_time_nanos};
      const uint64_t offset = refresh_relative_phase_
                                  ? RefreshRelativeVsyncPhase(unshifted)
                                  : phase_offset_ns_;
      const auto raw = OffsetVsyncPhase(now, unshifted, offset);
      const uint64_t interval = raw.target > raw.start
                                    ? raw.target - raw.start
                                    : 0;
      valid_anchor = presentation_anchor_nanos <= now
                         ? presentation_anchor_nanos
                         : 0;
      const bool interval_changed = interval != last_prediction_interval_;
      // Correct only on fresh presentation feedback or interval changes.
      // The diagnostic hold mode suppresses corrections during active
      // rendering at an unchanged refresh interval.
      const bool allow_correction =
          valid_anchor != 0 &&
          (valid_anchor != last_prediction_anchor_ || interval_changed) &&
          (!hold_prediction_ || interval_changed);
      const auto timing = predictor_.Predict(now, raw, allow_correction);
#ifdef USE_VULKAN
      if (vulkan_trace::Enabled()) {
        if (offset && raw.target > raw.start &&
            offset < raw.target - raw.start) {
          vulkan_trace::Record("vsync_phase_offset", 0,
              static_cast<uint64_t>(baton_), frame_start_time_nanos, raw.start,
              offset);
        }
        vulkan_trace::Record("vsync_feedback_anchor", 0,
            static_cast<uint64_t>(baton_), presentation_anchor_nanos,
            last_prediction_anchor_, allow_correction ? 1 : 0);
        vulkan_trace::Record("vsync_prediction", 0,
            static_cast<uint64_t>(baton_), frame_start_time_nanos, timing.start,
            timing.target - timing.start);
      }
#endif
      frame_start_time_nanos = timing.start;
      frame_target_time_nanos = timing.target;
    }
#ifdef USE_VULKAN
    vulkan_trace::Record("vsync_deliver", 0, static_cast<uint64_t>(baton_),
        frame_start_time_nanos, frame_target_time_nanos);
#endif
    auto result = embedder_api->OnVsync(engine, baton_, frame_start_time_nanos,
                                        frame_target_time_nanos);
    if (result != kSuccess) {
      ELINUX_LOG(ERROR) << "FlutterEngineOnVsync failed: batton = " << baton_;
    } else if (stable_prediction_) {
      predictor_.Commit({frame_start_time_nanos, frame_target_time_nanos});
      last_prediction_anchor_ = valid_anchor;
      last_prediction_interval_ =
          frame_target_time_nanos - frame_start_time_nanos;
    }
  }
}

}  // namespace flutter
