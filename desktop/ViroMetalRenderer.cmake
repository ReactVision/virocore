# viro_metal_renderer: the Viro renderer with its Metal driver, as a static library for macOS.
#
# The same sources as the ViroKitVisionOS target (ios/add_visionos_target.rb). The driver,
# render targets, render passes and sound engine are in ios/ViroKit/VisionOS; only their
# location says visionOS.
#
# Used by the OpenXR host in this directory and by the tests in tests/metal. Include it after
# project(), which has to enable C, CXX and OBJCXX.
#
#   VIRO_WITH_RIVE   link VRORiveContent. Needs scripts/build-rive-runtime-apple.sh macos.
#
#   viro_add_shader_source(<target>)   put ViroShadersSource.txt next to the executable, where
#                                      VRODriverMetal looks for the shaders.
include_guard()

option(VIRO_WITH_RIVE "Link the Rive runtime (docs/RIVE_APPLE.md)" OFF)

get_filename_component(VIRO_ROOT ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
set(VIRO_RENDERER_DIR ${VIRO_ROOT}/ViroRenderer)
set(VIRO_IOS_DIR ${VIRO_ROOT}/ios/ViroKit)
set(VIRO_METAL_DIR ${VIRO_IOS_DIR}/VisionOS)
set(VIRO_PLATFORM_DIR ${VIRO_ROOT}/desktop/platform)
set(VIRO_BULLET_DIR ${VIRO_ROOT}/wasm/libs/bullet)

# freetype backs the driver's typefaces. Homebrew ships it for macOS; the copies in
# ios/Libraries are for iOS and visionOS.
find_package(Freetype REQUIRED)

file(GLOB VIRO_RENDERER_CPP CONFIGURE_DEPENDS ${VIRO_RENDERER_DIR}/*.cpp)
set(VIRO_EXCLUDE_REGEX
  "OpenGL|FBX|Nodes\\.pb|gzip_stream|cnpy|Body(Mesh|Track|Surface|Player|Anim|IK)|AnimBody|SkeletonRenderer|VROIKTest|VROPose|VROOneEuro"
  "|AR(Session|Frame|Camera|Hit|Image|Object|Declarative|Imperative|Scene|Anchor|Constrain|Depth|WorldMesh|Shadow|Plane|Draggable)|VROInputControllerAR|VROARImperative|VROARNode|VROImageTrackerORB|VROTSDFVolume"
  "|GVR|Cardboard|Distortion|Stereoscopic|VROPhysicsTest|VROHeadTracker|TestHarness|RendererTest|Test\\.cpp$|VROTestUtil|VROTextTest|VRODebugHUD"
  "|VROBRDFRenderPass|VROToneMappingRenderPass|VROGaussianBlurRenderPass|VROIrradianceRenderPass|VROPrefilterRenderPass|VROEquirectangularToCubeRenderPass|VROIBLPreprocess"
  "|VROObjectRecogniz"
  "|VROShaderProgram\\.cpp$|VRORenderUtil\\.cpp$|VROShaderFactory\\.cpp$|VROImageShaderProgram\\.cpp$|VROBoneUBO\\.cpp$|VROLightingUBO\\.cpp$|VROParticleUBO\\.cpp$|VROInstancedUBO\\.cpp$")
string(JOIN "" VIRO_EXCLUDE_REGEX ${VIRO_EXCLUDE_REGEX})
list(FILTER VIRO_RENDERER_CPP EXCLUDE REGEX "${VIRO_EXCLUDE_REGEX}")
file(GLOB_RECURSE VIRO_POLY2TRI CONFIGURE_DEPENDS ${VIRO_RENDERER_DIR}/poly2tri/*.cc)
file(GLOB VIRO_EXTENSION_CPP CONFIGURE_DEPENDS ${VIRO_RENDERER_DIR}/extension/*.cpp)

set(VIRO_SOURCES
  ${VIRO_RENDERER_CPP}
  ${VIRO_POLY2TRI}
  ${VIRO_EXTENSION_CPP}
  ${VIRO_RENDERER_DIR}/tiny_obj_loader.cc
  # Nothing of GVR but the name.
  ${VIRO_RENDERER_DIR}/VROSoundDataGVR.cpp
  ${VIRO_METAL_DIR}/VRODriverVisionOS.mm
  ${VIRO_METAL_DIR}/VRORenderTargetMetal.mm
  ${VIRO_METAL_DIR}/VROMetalPostProcess.mm
  ${VIRO_METAL_DIR}/VROMetalFrameTimer.mm
  ${VIRO_METAL_DIR}/VROMetalRenderPasses.cpp
  ${VIRO_METAL_DIR}/VROMetalUnsupported.cpp
  ${VIRO_METAL_DIR}/VROSoundApple.mm
  ${VIRO_METAL_DIR}/VROSoundEngineApple.mm
  ${VIRO_METAL_DIR}/VROSoundFileApple.mm
  ${VIRO_METAL_DIR}/VROSoundGraphApple.mm
  ${VIRO_METAL_DIR}/VROSoundRoom.cpp
  ${VIRO_METAL_DIR}/VROSoundVoice.cpp
  ${VIRO_IOS_DIR}/VROAudioPlayeriOS.cpp
  ${VIRO_IOS_DIR}/VROAudioPlayerStreamiOS.mm
  ${VIRO_IOS_DIR}/VROExternalSurfaceTextureImpl.mm
  ${VIRO_IOS_DIR}/VROTypefaceiOS.cpp
  ${VIRO_IOS_DIR}/VROVideoTextureCacheMetal.cpp
  ${VIRO_IOS_DIR}/Rive/VRORiveContentMetal.mm
  ${VIRO_PLATFORM_DIR}/VROImageMacOS.cpp)
# Every .cpp builds as Objective-C++: VRODefines.h only selects VRO_PLATFORM_MACOS under
# __OBJC__, and the Metal headers need it.
set_source_files_properties(${VIRO_SOURCES} PROPERTIES COMPILE_FLAGS "-x objective-c++ -fno-objc-arc")

add_library(viro_metal_renderer STATIC ${VIRO_SOURCES})
target_compile_definitions(viro_metal_renderer PUBLIC
  VRO_METAL=1
  VIRO_WITH_RIVE=$<BOOL:${VIRO_WITH_RIVE}>)
target_include_directories(viro_metal_renderer PUBLIC
  ${VIRO_RENDERER_DIR}
  ${VIRO_RENDERER_DIR}/poly2tri
  ${VIRO_METAL_DIR}
  # Before ios/ViroKit: both carry VROViewScene.h.
  ${VIRO_PLATFORM_DIR}
  ${VIRO_IOS_DIR}
  ${VIRO_BULLET_DIR}/include
  ${VIRO_BULLET_DIR}/src
  ${FREETYPE_INCLUDE_DIRS})

# Bullet physics from the vendored sources. VRONode and VROScene link the physics classes
# whether or not a scene uses them.
file(GLOB_RECURSE VIRO_BULLET_SOURCES CONFIGURE_DEPENDS ${VIRO_BULLET_DIR}/src/*.cpp)
add_library(viro_bullet STATIC ${VIRO_BULLET_SOURCES})
target_include_directories(viro_bullet PRIVATE ${VIRO_BULLET_DIR}/include ${VIRO_BULLET_DIR}/src)
target_compile_options(viro_bullet PRIVATE -w)

# Basis Universal KTX2 transcoder for glTF KHR_texture_basisu; defines VRO_HAS_BASISU=1.
add_subdirectory(${VIRO_RENDERER_DIR}/basisu ${CMAKE_CURRENT_BINARY_DIR}/basisu)

target_link_libraries(viro_metal_renderer PUBLIC
  viro_bullet
  viro_basisu
  ${FREETYPE_LIBRARIES}
  # Dead-strip as an app link does: the GL shader-binding path (VROMaterialShaderBinding ->
  # VROShaderProgram::getUniform) is compiled in but never reached under Metal, and its GL
  # implementation is not built.
  "-Wl,-dead_strip"
  z
  "-framework Metal"
  "-framework MetalKit"
  "-framework Foundation"
  "-framework AppKit"
  "-framework QuartzCore"
  "-framework Accelerate"
  "-framework ImageIO"
  "-framework CoreGraphics"
  "-framework CoreText"
  "-framework CoreVideo"
  "-framework CoreMedia"
  "-framework IOSurface"
  "-framework AVFoundation"
  "-framework AudioToolbox")

if(VIRO_WITH_RIVE)
  set(VIRO_RIVE_ARCHIVE ${VIRO_ROOT}/apple/rive/out/macos/libviro_rive_runtime.a)
  if(NOT EXISTS ${VIRO_RIVE_ARCHIVE})
    message(FATAL_ERROR "VIRO_WITH_RIVE needs ${VIRO_RIVE_ARCHIVE}: run scripts/build-rive-runtime-apple.sh macos")
  endif()
  # These two include Rive's headers, so they are compiled the way the archive was
  # (docs/RIVE_APPLE.md).
  add_library(viro_rive_scene STATIC
    ${VIRO_IOS_DIR}/Rive/VRORiveMetalScene.mm
    ${VIRO_IOS_DIR}/Rive/VRORiveSharedSources.mm)
  target_compile_definitions(viro_rive_scene PRIVATE VRO_METAL=1 VIRO_WITH_RIVE=1)
  target_compile_options(viro_rive_scene PRIVATE
    -std=c++17 -fobjc-arc -fno-rtti -fno-exceptions -fvisibility=hidden -fvisibility-inlines-hidden)
  target_include_directories(viro_rive_scene PRIVATE
    ${VIRO_RENDERER_DIR}
    ${VIRO_ROOT}/apple/rive/include
    ${VIRO_RENDERER_DIR}/rive-runtime/include
    ${VIRO_RENDERER_DIR}/rive-runtime/renderer/include
    ${VIRO_RENDERER_DIR}/rive-runtime/dependencies
    ${VIRO_ROOT}/apple/rive/out/yoga)
  target_link_libraries(viro_rive_scene PRIVATE ${VIRO_RIVE_ARCHIVE})
  target_link_libraries(viro_metal_renderer PUBLIC viro_rive_scene)
endif()

function(viro_add_shader_source target)
  find_program(RUBY ruby REQUIRED)
  set(output ${CMAKE_CURRENT_BINARY_DIR}/ViroShadersSource.txt)
  add_custom_command(
    OUTPUT ${output}
    COMMAND ${RUBY} ${VIRO_ROOT}/ios/generate_shader_source.rb ${output}
    DEPENDS ${VIRO_RENDERER_DIR}/Shaders.metal
            ${VIRO_RENDERER_DIR}/VROSharedStructures.h
            ${VIRO_ROOT}/ios/generate_shader_source.rb
    COMMENT "Generating ViroShadersSource.txt")
  add_custom_target(${target}_shader_source DEPENDS ${output})
  add_dependencies(${target} ${target}_shader_source)
endfunction()
