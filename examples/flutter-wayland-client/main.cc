// Copyright 2021 Sony Corporation. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <flutter/dart_project.h>
#include <flutter/flutter_view_controller.h>

#include <iostream>
#include <memory>
#include <string>

#include "flutter_embedder_options.h"
#include "flutter_window.h"
#include "flutter/shell/platform/linux_embedded/runtime_options.h"

int main(int argc, char** argv) {
  FlutterEmbedderOptions options;
  if (!options.Parse(argc, argv)) {
    return 0;
  }

  // Creates the Flutter project.
  const auto bundle_path = options.BundlePath();
  const std::wstring fl_path(bundle_path.begin(), bundle_path.end());
  flutter::DartProject project(fl_path);
  auto command_line_arguments = std::vector<std::string>();
  project.set_dart_entrypoint_arguments(std::move(command_line_arguments));

  flutter::FlutterViewController::ViewProperties view_properties = {};
  view_properties.width = options.WindowWidth();
  view_properties.height = options.WindowHeight();
  view_properties.view_mode = options.WindowViewMode();
  view_properties.view_rotation = options.WindowRotation();
  view_properties.title = options.WindowTitle();
  view_properties.app_id = options.WindowAppID();
  view_properties.use_mouse_cursor = options.IsUseMouseCursor();
  view_properties.use_onscreen_keyboard = options.IsUseOnscreenKeyboard();
  view_properties.use_window_decoration = options.IsUseWindowDecoraation();
  view_properties.text_scale_factor = options.TextScaleFactor();
  view_properties.enable_high_contrast = options.EnableHighContrast();
  view_properties.force_scale_factor = options.IsForceScaleFactor();
  view_properties.scale_factor = options.ScaleFactor();
  view_properties.enable_vsync = options.EnableVsync();

  const char* requested = std::getenv("RENDERER");
  const std::string renderer = requested ? requested : "auto";
  if (renderer != "auto" && renderer != "vulkan" && renderer != "gles3") {
    std::cerr << "RENDERER must be auto, vulkan or gles3.\n";
    return 1;
  }
  if (renderer == "vulkan" && !flutter::VulkanRendererCompiled()) {
    std::cerr << "Vulkan support is not compiled into this runner.\n";
    return 1;
  }

  auto run = [&](bool vulkan) {
    flutter::SelectStartupRenderer(vulkan);
    FlutterWindow window(view_properties, project);
    if (!window.OnCreate()) {
      window.OnDestroy();
      return false;
    }
    std::cout << "Graphics API: "
              << (vulkan ? "Vulkan" : "OpenGL ES 3");
    if (vulkan && !flutter::StartupGpuName().empty()) {
      std::cout << " (" << flutter::StartupGpuName() << ")";
    }
    std::cout << std::endl;
    window.Run();
    window.OnDestroy();
    return true;
  };

  const bool prefer_vulkan = renderer != "gles3" &&
                             flutter::VulkanRendererCompiled();
  if (run(prefer_vulkan)) return 0;
  if (renderer == "auto" && prefer_vulkan && flutter::VulkanStartupFailed()) {
    // The failed view, engine, bridge and Wayland connection are gone.
    // Reconstruct the GLES3 task runner and vsync waiter with legacy defaults.
    std::cerr << "Vulkan startup failed; retrying with GLES3.\n";
    if (run(false)) return 0;
  }
  return 1;
}
