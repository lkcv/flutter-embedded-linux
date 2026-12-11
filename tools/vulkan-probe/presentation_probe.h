#ifndef ELINUX_VULKAN_PRESENTATION_PROBE_H_
#define ELINUX_VULKAN_PRESENTATION_PROBE_H_

#include <string>

int RunPresentationProbe(const std::string& gpu, bool validation, unsigned frames);

int RunFlutterPresentationProbe(const std::string& gpu, bool validation, unsigned frames,
                               const std::string& engine, const std::string& bundle);

#endif
