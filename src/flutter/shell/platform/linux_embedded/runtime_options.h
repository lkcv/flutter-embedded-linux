// Copyright 2026 The Flutter eLinux contributors.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_RUNTIME_OPTIONS_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_RUNTIME_OPTIONS_H_

#include <cstdlib>
#include <cstring>

namespace flutter {

// Default only the Vulkan runner to the validated scheduling policy.
// Keep the other backends unchanged and honor explicit diagnostic overrides.
inline const char* RendererOption(const char* name, const char* vulkan_default,
                                  const char* legacy_default) {
  if (const char* value = std::getenv(name)) return value;
#ifdef USE_VULKAN
  (void)legacy_default;
  return vulkan_default;
#else
  (void)vulkan_default;
  return legacy_default;
#endif
}

// Both the runner and its task queue must use the same event-loop policy.
inline bool DeadlineEventLoopEnabled() {
  return std::strcmp(RendererOption("SONY_EVENT_LOOP", "deadline", "poll"),
                     "deadline") == 0;
}

}  // namespace flutter

#endif  // FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_RUNTIME_OPTIONS_H_
