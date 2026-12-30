# Tests of the Metal renderer on macOS: scenes drawn by VRORenderer into a texture that is
# read back, sound rendered offline, and Rive content.
#
#   scripts/build-rive-runtime-apple.sh macos        # for the Rive tests
#   cmake -S tests/metal -B build/metal-tests -G Ninja -DVIRO_WITH_RIVE=ON
#   cmake --build build/metal-tests
#   build/metal-tests/viro_metal_tests [name...]     # all tests, or those whose name contains one
#
# Needs Homebrew's freetype and a Mac with a GPU.
cmake_minimum_required(VERSION 3.24)
project(viro_metal_tests C CXX OBJCXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 17)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

include(${CMAKE_CURRENT_LIST_DIR}/../../desktop/ViroMetalRenderer.cmake)

add_executable(viro_metal_tests
  main.mm
  render_test.mm
  sound_test.mm)
target_link_libraries(viro_metal_tests PRIVATE viro_metal_renderer)
target_compile_options(viro_metal_tests PRIVATE -fno-objc-arc -Wall)
if(VIRO_WITH_RIVE)
  target_sources(viro_metal_tests PRIVATE rive_content_test.mm)
  target_compile_definitions(viro_metal_tests PRIVATE VIRO_RIVE_FIXTURES="${VIRO_ROOT}/tests/rive/fixtures")
endif()
viro_add_shader_source(viro_metal_tests)
