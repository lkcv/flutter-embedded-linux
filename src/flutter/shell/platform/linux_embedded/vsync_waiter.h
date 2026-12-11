// Copyright 2021 Sony Corporation. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VSYNC_WAITER_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VSYNC_WAITER_H_

#include <memory>
#include <mutex>

#include "flutter/shell/platform/embedder/embedder.h"
#include "flutter/shell/platform/linux_embedded/vsync_timing.h"

namespace flutter {

class VsyncWaiter {
 public:
  VsyncWaiter();
  ~VsyncWaiter();

  // Borrowed descriptor, valid for the lifetime of this waiter. Poll only;
  // NotifyVsync drains it when it consumes the pending baton.
  int wakeup_fd() const { return wakeup_fd_; }

  void NotifyWaitForVsync(intptr_t baton);

  void NotifyVsync(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                   FlutterEngineProcTable* embedder_api,
                   uint64_t frame_start_time_nanos,
                   uint64_t frame_target_time_nanos,
                   uint64_t presentation_anchor_nanos);

 private:
  bool stable_prediction_ = false;
  bool hold_prediction_ = false;
  bool refresh_relative_phase_ = false;
  uint64_t phase_offset_ns_ = 0;
  StableVsyncPredictor predictor_;
  uint64_t last_prediction_anchor_ = 0;
  uint64_t last_prediction_interval_ = 0;
  int wakeup_fd_ = -1;
  intptr_t baton_ = 0;
  uint32_t event_counter_;
  std::mutex mutex_;
};

}  // namespace flutter

#endif  // FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VSYNC_WAITER_H_
