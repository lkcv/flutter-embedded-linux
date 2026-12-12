cmake_minimum_required(VERSION 3.16)
project(elinux_vulkan_probe LANGUAGES C CXX)

find_package(Vulkan REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
find_package(Threads REQUIRED)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner)
set(XDG_SHELL_XML "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml")
if(NOT WAYLAND_SCANNER OR NOT EXISTS "${XDG_SHELL_XML}")
  message(FATAL_ERROR "wayland-scanner and wayland-protocols are required")
endif()
set(XDG_HEADER "${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-client-protocol.h")
set(XDG_CODE "${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-protocol.c")
add_custom_command(OUTPUT "${XDG_HEADER}" "${XDG_CODE}"
  COMMAND "${WAYLAND_SCANNER}" client-header "${XDG_SHELL_XML}" "${XDG_HEADER}"
  COMMAND "${WAYLAND_SCANNER}" private-code "${XDG_SHELL_XML}" "${XDG_CODE}"
  DEPENDS "${XDG_SHELL_XML}" VERBATIM)

set(SURFACE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../src/flutter/shell/platform/linux_embedded/surface")
add_library(elinux_vulkan_context STATIC "${SURFACE_DIR}/context_vulkan.cc" "${SURFACE_DIR}/swapchain_vulkan.cc")
target_compile_features(elinux_vulkan_context PUBLIC cxx_std_17)
target_compile_definitions(elinux_vulkan_context PUBLIC
  VK_USE_PLATFORM_WAYLAND_KHR
  SONY_VULKAN_PROBE)
target_include_directories(elinux_vulkan_context PUBLIC "${SURFACE_DIR}")
target_link_libraries(elinux_vulkan_context PUBLIC Vulkan::Vulkan PkgConfig::WAYLAND Threads::Threads)

add_executable(elinux-vulkan-probe main.cc presentation_probe.cc flutter_probe.cc "${SURFACE_DIR}/impeller_vulkan_bridge.cc" "${XDG_HEADER}" "${XDG_CODE}")
target_include_directories(elinux-vulkan-probe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
target_link_libraries(elinux-vulkan-probe PRIVATE elinux_vulkan_context ${CMAKE_DL_LIBS})
