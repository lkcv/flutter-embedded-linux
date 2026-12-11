// Copyright 2026 The Flutter eLinux contributors.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VSYNC_TIMING_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VSYNC_TIMING_H_

#include <algorithm>
#include <cstdint>

namespace flutter {

struct VsyncTiming {
  uint64_t start;
  uint64_t target;
};

// Predict the next refresh boundary in the engine's monotonic clock domain.
// Without a valid presentation anchor, use a stable timer phase rather than
// resetting the phase on every platform-loop iteration.
inline VsyncTiming PredictVsync(uint64_t now, uint64_t last_presentation,
                                uint64_t interval) {
  if (interval == 0) interval = 1000000000ULL / 60;
  const uint64_t phase = last_presentation != 0 && last_presentation <= now
                             ? (now - last_presentation) % interval
                             : now % interval;
  const uint64_t start = now + interval - phase;
  return {start, start + interval};
}

// Start from the phase validated at 120 Hz: 4 ms of an 8.333 ms period.
// This is a refresh-relative seed, not an adaptive rendering margin.
inline uint64_t RefreshRelativeVsyncPhase(VsyncTiming raw) {
  if (raw.target <= raw.start) return 0;
  const uint64_t interval = raw.target - raw.start;
  // 12/25 = 48%; divide first to avoid overflowing on multiplication.
  return (interval / 25) * 12 + (interval % 25) * 12 / 25;
}

// Move the predicted refresh phase without changing its period. Pick the
// first shifted slot strictly after now, including the current refresh if
// the shifted phase has not elapsed. Zero offset is a strict no-op.
inline VsyncTiming OffsetVsyncPhase(uint64_t now, VsyncTiming raw,
                                    uint64_t offset_ns) {
  if (!offset_ns || raw.target <= raw.start) return raw;
  const uint64_t interval = raw.target - raw.start;
  if (offset_ns >= interval) return raw;
  const uint64_t phase = (raw.start % interval + offset_ns) % interval;
  uint64_t delta = (phase + interval - now % interval) % interval;
  if (!delta) delta = interval;
  const uint64_t start = now + delta;
  return {start, start + interval};
}

// Maintain a refresh sequence across presentation feedback phase changes.
// Only commit a prediction when a pending engine baton was delivered.
class StableVsyncPredictor {
 public:
  VsyncTiming Predict(uint64_t now, VsyncTiming raw,
                      bool allow_phase_correction) const {
    const uint64_t interval = raw.target > raw.start
                                  ? raw.target - raw.start
                                  : 1000000000ULL / 60;
    // A request can reach the waiter just after the raw boundary elapsed.
    if (raw.start <= now) {
      raw.start += ((now - raw.start) / interval + 1) * interval;
    }
    raw.target = raw.start + interval;

    // After idle, reacquire the compositor's phase rather than carrying a
    // stale prediction forward. Both paths still use the current refresh rate.
    if (!last_start_ ||
        (now >= last_start_ && (now - last_start_) / interval >= 4)) {
      return raw;
    }

    // Advance at least one refresh from the last delivered start. Never
    // mistake a slightly later feedback phase for a second refresh slot.
    uint64_t start = last_start_ + interval;
    if (start <= now) {
      start += ((now - start) / interval + 1) * interval;
    }

    // Advance the existing cadence without correcting twice against the
    // same presentation anchor. Idle reacquisition above is unchanged.
    if (!allow_phase_correction) return {start, start + interval};

    // Project the raw phase onto the nearest refresh slot, then slew gently
    // towards it. This preserves cadence even if sampled feedback jitters.
    const uint64_t forward =
        (raw.start % interval + interval - start % interval) % interval;
    const uint64_t max_step = interval / 32;
    if (forward <= interval / 2) {
      start += std::min(forward, max_step);
    } else {
      const uint64_t step = std::min(interval - forward, max_step);
      // Do not move the deadline into the past.
      if (step < start - now) {
        start -= step;
      }
    }
    return {start, start + interval};
  }

  void Commit(VsyncTiming timing) { last_start_ = timing.start; }

 private:
  uint64_t last_start_ = 0;
};

}  // namespace flutter

#endif  // FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VSYNC_TIMING_H_
