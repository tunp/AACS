cmake_minimum_required(VERSION 2.8)
project (Screencast)

find_package(PkgConfig REQUIRED)
pkg_check_modules (wayland REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules (gstre REQUIRED IMPORTED_TARGET gstreamer-1.0)
pkg_check_modules (gio REQUIRED IMPORTED_TARGET gio-2.0)

include_directories(${CMAKE_CURRENT_SOURCE_DIR})
include_directories(${wayland_INCLUDE_DIRS})
include_directories(${gstre_INCLUDE_DIRS})
include_directories(${gio_INCLUDE_DIRS})

add_executable(aacsscreencast main.c zwlr-screencopy-protocol.c)
target_link_libraries(aacsscreencast PkgConfig::wayland)
target_link_libraries(aacsscreencast PkgConfig::gstre)
target_link_libraries(aacsscreencast PkgConfig::gio)