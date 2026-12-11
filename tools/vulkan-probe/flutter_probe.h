#ifndef ELINUX_VULKAN_FLUTTER_PROBE_H_
#define ELINUX_VULKAN_FLUTTER_PROBE_H_

#include "context_vulkan.h"
#include <functional>

int RunFlutterProbe(flutter::ContextVulkan& context, uint32_t width, uint32_t height,
                    unsigned frames, const std::string& engine, const std::string& bundle,
                    const std::function<bool()>& pump);
#endif
