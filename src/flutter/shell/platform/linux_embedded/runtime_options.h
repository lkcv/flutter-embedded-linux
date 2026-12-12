// Copyright 2026 The Flutter eLinux contributors.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_RUNTIME_OPTIONS_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_RUNTIME_OPTIONS_H_

#include <cstdlib>
#include <cstring>
#include <string>

namespace flutter {

// Configuration logging is independent of frame timing instrumentation.
inline bool RendererVerbose() {
  static const bool enabled = [] {
    if (const char* value = std::getenv("SONY_RENDERER_VERBOSE"))
      return std::strcmp(value, "1") == 0;
#ifdef SONY_VULKAN_PROBE
    return true;
#else
    return false;
#endif
  }();
  return enabled;
}

inline constexpr bool VulkanRendererCompiled() {
#ifdef USE_VULKAN
  return true;
#else
  return false;
#endif
}

struct RendererStartupState {
  bool vulkan = VulkanRendererCompiled();
  bool failed = false;
  std::string gpu_name;
};

inline RendererStartupState& RendererState() {
  static RendererStartupState state;
  return state;
}

// Only the startup thread writes this state, before creating an engine or
// after completely destroying a failed startup attempt.
inline void SelectStartupRenderer(bool vulkan) {
  RendererState() = {vulkan && VulkanRendererCompiled(), false, {}};
}

inline bool VulkanRendererSelected() {
  return RendererState().vulkan;
}

inline void MarkVulkanStartupFailure() {
  if (VulkanRendererSelected()) RendererState().failed = true;
}

inline void SetStartupGpuName(const char* name) {
  RendererState().gpu_name = name;
}

inline const std::string& StartupGpuName() {
  return RendererState().gpu_name;
}

inline bool VulkanStartupFailed() {
  return RendererState().failed;
}

// Default only the Vulkan runner to the validated scheduling policy.
// Keep the other backends unchanged and honor explicit diagnostic overrides.
inline const char* RendererOption(const char* name, const char* vulkan_default,
                                  const char* legacy_default) {
  if (const char* value = std::getenv(name)) return value;
  return VulkanRendererSelected() ? vulkan_default : legacy_default;
}

// Both the runner and its task queue must use the same event-loop policy.
inline bool DeadlineEventLoopEnabled() {
  return std::strcmp(RendererOption("SONY_EVENT_LOOP", "deadline", "poll"),
                     "deadline") == 0;
}

}  // namespace flutter

#endif  // FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_RUNTIME_OPTIONS_H_
