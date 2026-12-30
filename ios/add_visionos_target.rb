#!/usr/bin/env ruby
# add_visionos_target.rb
#
# Keeps the ViroKitVisionOS static-library target of ViroRenderer.xcodeproj in line with the
# sources: creates it if missing, sets its build settings, and adds or removes files so that
# it compiles exactly the selection below. Run it after adding a file to ViroRenderer/.
#
#   ruby ios/add_visionos_target.rb          update the project
#   ruby ios/add_visionos_target.rb --check  fail if it would change the target's files
#
# Prerequisites: gem install xcodeproj

require 'xcodeproj'
require 'pathname'

PROJ_PATH   = File.expand_path('../ios/ViroRenderer.xcodeproj', __dir__)
RENDERER_DIR = File.expand_path('../ViroRenderer', __dir__)
IOS_DIR     = File.expand_path('../ios/ViroKit', __dir__)

proj = Xcodeproj::Project.open(PROJ_PATH)

CHECK_ONLY = ARGV.include?('--check')

target = proj.targets.find { |t| t.name == 'ViroKitVisionOS' } ||
         proj.new_target(:static_library, 'ViroKitVisionOS', :visionos, '1.0')
target.build_configuration_list.set_setting('SDKROOT', 'xros')
target.build_configuration_list.set_setting('SUPPORTED_PLATFORMS', 'xros xrsimulator')
target.build_configuration_list.set_setting('TARGETED_DEVICE_FAMILY', '7')
target.build_configuration_list.set_setting('XROS_DEPLOYMENT_TARGET', '1.0')
target.build_configuration_list.set_setting('IPHONEOS_DEPLOYMENT_TARGET', '')

# Force Metal (VRO_METAL=1) and suppress OpenGL path (no VRO_OPENGL)
target.build_configuration_list.set_setting('GCC_PREPROCESSOR_DEFINITIONS', [
  '$(inherited)',
  'VRO_METAL=1',
  'VIRO_WITH_RIVE=$(VIRO_WITH_RIVE)',
])
# Rive needs the archives of scripts/build-rive-runtime-apple.sh. build_visionos.sh builds
# them and passes 1; without them the Rive sources compile to stubs that say so.
target.build_configuration_list.set_setting('VIRO_WITH_RIVE', '0')

# Header search paths: ViroRenderer + ios/ViroKit (VisionOS subdir)
header_paths = [
  '$(inherited)',
  '"$(SRCROOT)/../ViroRenderer"',
  '"$(SRCROOT)/ViroKit"',
  '"$(SRCROOT)/ViroKit/VisionOS"',
  # Note: glm/ intentionally NOT listed as a root — GLM headers are accessed
  # as "glm/..." so $(SRCROOT)/../ViroRenderer is sufficient.
  # Adding glm/ as a root would make glm/simd/ visible as simd/, shadowing
  # Apple's <simd/simd.h> includes (ModelIO → simd/geometric.h etc.).
  '"$(SRCROOT)/../ViroRenderer/giflib"',
  '"$(SRCROOT)/../ViroRenderer/poly2tri"',
  '"$(SRCROOT)/../ViroRenderer/ucdn"',
  # freetype, built from source for xros by ios/build_freetype_visionos.sh
  '"$(SRCROOT)/Libraries/freetype/include-visionos"',
  # bullet, built from source for xros by ios/build_bullet_visionos.sh
  '"$(SRCROOT)/Libraries/bullet/include-visionos"',
]
target.build_configuration_list.set_setting('HEADER_SEARCH_PATHS', header_paths)

# C++ standard
target.build_configuration_list.set_setting('CLANG_CXX_LANGUAGE_STANDARD', 'c++14')
target.build_configuration_list.set_setting('CLANG_CXX_LIBRARY', 'libc++')
target.build_configuration_list.set_setting('GCC_C_LANGUAGE_STANDARD', 'gnu11')

# Compiler flags
target.build_configuration_list.set_setting('OTHER_CPLUSPLUSFLAGS', [
  '$(inherited)',
  '-fno-objc-arc',
])
target.build_configuration_list.set_setting('CLANG_ENABLE_OBJC_ARC', 'NO')

# Product
target.build_configuration_list.set_setting('PRODUCT_NAME', '$(TARGET_NAME)')
target.build_configuration_list.set_setting('SKIP_INSTALL', 'YES')
target.build_configuration_list.set_setting('ENABLE_BITCODE', 'NO')
target.build_configuration_list.set_setting('ARCHS', '$(ARCHS_STANDARD)')

# ── Source file selection ─────────────────────────────────────────────────────
#
# Metal-only, no static-library deps:
#   Include: scene graph, math, animation, GLTF, Metal substrates, utility
#   Exclude: OpenGL, AR, text/glyph/typeface, physics (bullet), FBX (protobuf),
#            body tracking, GVR/Cardboard, test harness, capi, Nodes.pb

EXCLUDE_PATTERNS = [
  # OpenGL / GLES renderer — not applicable on xros
  /OpenGL/i,
  /VRODriverOpenGL/i,

  # Text subsystem — freetype is now built from source for xros
  # (ios/build_freetype_visionos.sh), so the text pipeline is in. Only the OpenGL glyph
  # implementation is excluded; VROGlyphMetal / VROGlyphAtlasMetal replace it.
  /VROGlyphOpenGL/i,
  /VROGlyphAtlasOpenGL/i,
  /VROTextTest/i,          # test harness, not production
  /VRODebugHUD/i,          # debug overlay, not needed on visionOS

  # FBX loader + protobuf helpers — needs protobuf (M5)
  /FBX/i,
  /Nodes\.pb/,
  /gzip_stream/i,            # protobuf GzipInputStream/GzipOutputStream helper
  /cnpy/i,                   # numpy/compression utility, protobuf-adjacent

  # Body tracking — needs CoreML / Vision framework (separate milestone)
  /Body(Mesh|Track|Surface|Player|Anim|IK)/i,
  /AnimBody/i,
  /SkeletonRenderer/i,
  /VROSkeletonRenderer/i,
  /VROIKTest/i,
  /VROPose/i,              # pose filters for body tracking
  /VROOneEuro/i,           # also used only by body tracking

  # AR subsystem — ARKit iOS (M3+)
  /AR(Session|Frame|Camera|Hit|Image|Object|Declarative|Imperative|Scene|Anchor|Constrain|Depth|WorldMesh|Shadow|Plane|Draggable)/i,
  /VROInputControllerAR/i,
  /VROARImperative/i,
  /VROARNode/i,
  /VROImageTrackerORB/i,
  /VROTSDFVolume/i,

  # Basis Universal KTX2 transcoder — viro_basisu is not built for xros
  /VROKTX2Texture/i,

  # GVR / Cardboard / stereoscopic distortion — not used on xros, except
  # VROSoundDataGVR.cpp (added below), which has nothing of GVR but the name
  /GVR/i,
  /Cardboard/i,
  /Distortion/i,
  /Stereoscopic/i,

  # Physics — bullet is now built from source for xros
  # (ios/build_bullet_visionos.sh). Only the test harness stays out.
  /VROPhysicsTest/i,

  # Head tracking (Cardboard inertial)
  /VROHeadTracker/i,

  # Input controllers — Cardboard only; visionOS input comes via RealityKit/hands
  /VROInputControllerCardboard/i,
  /VROInputPresenterCardboard/i,

  # Test harness / test files — omit from production target
  /TestHarness/i,
  /RendererTest/i,
  /Test\.cpp$/,            # VROBoxTest.cpp, VROGLTFTest.cpp, etc.
  /VROTestUtil/i,          # test utility that pulls in VRODriverOpenGL + FBX

  # GLSL render passes — VisionOS/VROMetalRenderPasses.cpp has the Metal ones
  /VROBRDFRenderPass/i,
  /VROToneMappingRenderPass/i,
  /VROGaussianBlurRenderPass/i,
  /VROIrradianceRenderPass/i,
  /VROPrefilterRenderPass/i,
  /VROEquirectangularToCubeRenderPass/i,
  /VROIBLPreprocess/i,

  # Object recognition — CoreML dependency
  /VROObjectRecogniz/i,

  # C API
  /capi\//,

  # OpenGL-only utility / UBO files — Metal has its own
  /VROShaderProgram\.cpp/,
  /VRORenderUtil\.cpp/,
  /VROShaderFactory\.cpp/,
  /VROImageShaderProgram\.cpp/,
  /VROBoneUBO\.cpp/,
  /VROLightingUBO\.cpp/,
  /VROParticleUBO\.cpp/,            # OpenGL UBO — Metal uses VROParticleUBOMetal instead
  /VROInstancedUBO\.cpp/,
]

def excluded?(path)
  EXCLUDE_PATTERNS.any? { |pat| path.to_s.match?(pat) }
end

# VisionOS-specific sources: driver, render targets, sound
visionos_mm = [
  "#{IOS_DIR}/VisionOS/VRODriverVisionOS.mm",
  "#{IOS_DIR}/VisionOS/VRORenderTargetMetal.mm",
  "#{IOS_DIR}/VisionOS/VROMetalPostProcess.mm",
  "#{IOS_DIR}/VisionOS/VROMetalFrameTimer.mm",
  "#{IOS_DIR}/VisionOS/VROSoundApple.mm",
  "#{IOS_DIR}/VisionOS/VROSoundEngineApple.mm",
  "#{IOS_DIR}/VisionOS/VROSoundFileApple.mm",
  "#{IOS_DIR}/VisionOS/VROSoundGraphApple.mm",
  "#{IOS_DIR}/VisionOS/VROSoundRoom.cpp",
  "#{IOS_DIR}/VisionOS/VROSoundVoice.cpp",
]

# .cpp files under VisionOS/ that reach Metal / ObjC headers and so must be compiled as
# ObjC++ despite the extension.
visionos_objcpp = [
  "#{IOS_DIR}/VisionOS/VROMetalRenderPasses.cpp",
  "#{IOS_DIR}/VisionOS/VROMetalUnsupported.cpp",
]

# Files that must be compiled as ObjC++ because they include Metal/ObjC headers.
# These have .cpp extension but transitively pull in Metal.h → Foundation.h.
OBJCPP_NAMES = %w[
  VROTextureSubstrateMetal.cpp
  VROGeometrySubstrateMetal.cpp
  VROMaterialSubstrateMetal.cpp
  VROVideoTextureCacheMetal.cpp
  VROConcurrentBuffer.cpp
  VRODriverMetal.cpp
  VROMetalRasterState.cpp
  VROMetalShaderTranslator.cpp
  VROPlatformUtil.cpp
  VROBoneUBOMetal.cpp
  VROParticleUBOMetal.cpp
  VROParticleEmitter.cpp
  VROFixedParticleEmitter.cpp
  VROGLTFLoader.cpp
  VROShadowMapRenderPass.cpp
  VROGlyphAtlasMetal.cpp
  VROGlyphMetal.cpp
].freeze

# Collect .cpp files from ViroRenderer/, splitting into plain C++ vs forced ObjC++
all_renderer_cpps = Dir.glob("#{RENDERER_DIR}/*.cpp").select { |f| !excluded?(f) }
renderer_cpps  = all_renderer_cpps.reject { |f| OBJCPP_NAMES.include?(File.basename(f)) }
renderer_objcpp = all_renderer_cpps.select { |f| OBJCPP_NAMES.include?(File.basename(f)) }

# poly2tri lives in a subdirectory, so the ViroRenderer/*.cpp glob above misses it. It is
# the constrained-Delaunay triangulator VROGlyphMetal::loadVector uses for vector text.
poly2tri_sources = Dir.glob("#{RENDERER_DIR}/poly2tri/**/*.cc")

# ios/ViroKit files available on visionOS (UIKit, CoreVideo, Accelerate)
ios_visionos_cpps = [
  "#{IOS_DIR}/VROVideoTextureCacheMetal.cpp",
  "#{IOS_DIR}/VROImageiOS.cpp",
  # CoreText font lookup, shared with the iOS build; needs ObjC++.
  "#{IOS_DIR}/VROTypefaceiOS.cpp",
  "#{IOS_DIR}/VROAudioPlayeriOS.cpp",
]
ios_visionos_mm = [
  "#{IOS_DIR}/VROAudioPlayerStreamiOS.mm",
  "#{IOS_DIR}/VROColocationBridge.mm",
  "#{IOS_DIR}/VROExternalSurfaceTextureImpl.mm",
  "#{IOS_DIR}/Rive/VRORiveContentMetal.mm",
]

# Renderer sources that the *.cpp glob or the exclusions above leave out.
other_sources = [
  "#{RENDERER_DIR}/VROSoundDataGVR.cpp",
  "#{RENDERER_DIR}/tiny_obj_loader.cc",
] + %w[AccessorABI AccessorBackend BackendSelector GeometryABI GeometryBackend].map { |name|
  "#{RENDERER_DIR}/extension/VROEngine#{name}.cpp"
}

# These include Rive's headers, so they are compiled the way the Rive archives were
# (docs/RIVE_APPLE.md).
rive_sources = [
  "#{IOS_DIR}/Rive/VRORiveMetalScene.mm",
  "#{IOS_DIR}/Rive/VRORiveSharedSources.mm",
]
RIVE_FLAGS = [
  '-std=c++17 -fobjc-arc -fno-rtti -fno-exceptions',
  '-fvisibility=hidden -fvisibility-inlines-hidden',
  '-I$(SRCROOT)/../apple/rive/include',
  '-I$(SRCROOT)/../ViroRenderer/rive-runtime/include',
  '-I$(SRCROOT)/../ViroRenderer/rive-runtime/renderer/include',
  '-I$(SRCROOT)/../ViroRenderer/rive-runtime/dependencies',
  '-I$(SRCROOT)/../apple/rive/out/yoga',
].join(' ')

metal_files = Dir.glob("#{RENDERER_DIR}/*.metal")

flags_by_path = {}
(renderer_cpps + poly2tri_sources + visionos_mm + ios_visionos_mm + other_sources + metal_files)
  .each { |f| flags_by_path[f] = nil }
(renderer_objcpp + ios_visionos_cpps + visionos_objcpp).each { |f| flags_by_path[f] = '-x objective-c++' }
rive_sources.each { |f| flags_by_path[f] = RIVE_FLAGS }

missing = flags_by_path.keys.reject { |f| File.exist?(f) }
abort "add_visionos_target: no such file:\n  #{missing.join("\n  ")}" unless missing.empty?

# ── Bring the target's files in line ─────────────────────────────────────────
# The project mixes references relative to ios/ with ones relative to their group, so files
# are compared by the path they resolve to.
def resolved_path(file_ref)
  if file_ref.source_tree == '<absolute>'
    File.expand_path(file_ref.path, File.dirname(PROJ_PATH))
  else
    file_ref.real_path.to_s
  end
end

phase = target.source_build_phase
present = {}
changes = []
phase.files.to_a.each do |build_file|
  path = build_file.file_ref && resolved_path(build_file.file_ref)
  if path && flags_by_path.key?(path) && !present.key?(path)
    present[path] = build_file
  else
    changes << "- #{path || 'dangling reference'}"
    build_file.remove_from_project
  end
end

group = proj.main_group.find_subpath('ViroKitVisionOS', true)
flags_by_path.sort.each do |path, flags|
  build_file = present[path]
  unless build_file
    changes << "+ #{path}"
    file_ref = group.files.find { |f| resolved_path(f) == path } || group.new_file(path)
    build_file = phase.add_file_reference(file_ref)
  end
  wanted = flags && { 'COMPILER_FLAGS' => flags }
  if build_file.settings != wanted
    changes << "~ #{path}" if present.key?(path)
    build_file.settings = wanted
  end
end
# References to files that no longer exist.
group.files.to_a.each { |f| f.remove_from_project unless File.exist?(resolved_path(f)) }

root = "#{File.expand_path('..', __dir__)}/"
puts changes.map { |change| change.sub(root, '') }
if CHECK_ONLY
  abort 'ViroKitVisionOS is out of date: run ruby ios/add_visionos_target.rb' unless changes.empty?
  puts "ViroKitVisionOS lists the #{flags_by_path.size} files it should."
else
  proj.save
  puts "ViroKitVisionOS: #{flags_by_path.size} source files."
end
