# viro_sim_host — minimal macOS OpenXR host that drives Viro-rendered frames
# through Meta XR Simulator via XR_KHR_metal_enable.
#
# The OpenXR loader + headers come from the Khronos SDK (the repo's vendored
# headers under android/ are an Android-era drop without XR_KHR_metal_enable).
# If offline, pass -DFETCHCONTENT_SOURCE_DIR_OPENXR=<path to an openxr source
# checkout>, e.g. an existing ~/tools/xr-probe/build/_deps/openxr-src.
#
# SOT-KEYWORDS: cmake, openxr, metal, macos, simulator
cmake_minimum_required(VERSION 3.24)
project(viro_sim_host C CXX OBJCXX)  # C: the zstd decoder under ViroRenderer/basisu

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 17)

include(FetchContent)
FetchContent_Declare(
  openxr
  GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK-Source.git
  GIT_TAG release-1.1.41
  GIT_SHALLOW TRUE
)
set(BUILD_LOADER ON CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
set(DYNAMIC_LOADER ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(openxr)

# VIRO_DESKTOP_SCENE: render a Viro scene through the real VRORenderer and the
# shared Metal substrate. OFF builds the triangle-only minimal host.
option(VIRO_DESKTOP_SCENE "Render a Viro scene via VRORenderer + Metal" ON)
# VRO_BRIDGE_FALLBACK: use the hand-rolled bridge pipeline
# (VROSceneGraphMetalBridge) instead of VRORenderer.
option(VRO_BRIDGE_FALLBACK "Use bridge renderer instead of real VRORenderer" OFF)

set(VIRO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
# The OpenXR input stack that ships on Quest / PICO / Android XR. The host
# compiles it unchanged; VROOpenXRPlatformDesktop.mm supplies its host seam.
set(VIRO_OPENXR_SHARED_DIR ${VIRO_ROOT}/android/sharedCode/src/main/cpp)

add_executable(viro_sim_host
  main.mm
  VROSceneRendererMetalOpenXR.mm
  VROPassthroughXR.mm
  VROSimSceneContent.mm
)

if(VIRO_DESKTOP_SCENE)
  include(ViroMetalRenderer.cmake)

  target_compile_definitions(viro_sim_host PRIVATE
    VIRO_DESKTOP_SCENE=1
    VRO_BRIDGE_FALLBACK=$<BOOL:${VRO_BRIDGE_FALLBACK}>)
  target_include_directories(viro_sim_host PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    # Ahead of the shared Android directory, whose headers must not shadow these.
    $<TARGET_PROPERTY:viro_metal_renderer,INTERFACE_INCLUDE_DIRECTORIES>
    ${VIRO_OPENXR_SHARED_DIR})

  set(VIRO_HOST_CPP
    ${VIRO_OPENXR_SHARED_DIR}/VROInputControllerOpenXR.cpp
    ${VIRO_OPENXR_SHARED_DIR}/VROOpenXRRenderModel.cpp)
  # As in ViroMetalRenderer.cmake.
  set_source_files_properties(${VIRO_HOST_CPP} PROPERTIES COMPILE_FLAGS "-x objective-c++ -fno-objc-arc")
  target_sources(viro_sim_host PRIVATE
    VROSceneGraphMetalBridge.mm
    VRODriverMetalOpenXR.mm
    VROOpenXRPlatformDesktop.mm
    ${VIRO_HOST_CPP})
  target_link_libraries(viro_sim_host PRIVATE viro_metal_renderer)

  # VRODriverMetal compiles the shader library at runtime when no ViroKit bundle or
  # default.metallib exists, which is the case for this host.
  viro_add_shader_source(viro_sim_host)

  # The neutral controller GLB VROInputPresenterOpenXR falls back to when the
  # runtime has no XR_FB_render_model model; looked up next to the executable.
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/controller_neutral.glb
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${VIRO_ROOT}/android/sharedCode/src/main/assets/controller_neutral.glb
            ${CMAKE_CURRENT_BINARY_DIR}/controller_neutral.glb
    DEPENDS ${VIRO_ROOT}/android/sharedCode/src/main/assets/controller_neutral.glb)
  add_custom_target(viro_host_assets DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/controller_neutral.glb)
  add_dependencies(viro_sim_host viro_host_assets)
endif()

target_link_libraries(viro_sim_host PRIVATE
  openxr_loader
  z
  "-framework Metal"
  "-framework MetalKit"
  "-framework Foundation"
  "-framework AppKit"
  "-framework QuartzCore"
  dl
)
