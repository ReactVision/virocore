#!/usr/bin/env bash
# Copyright © 2026 ReactVision
#
# Builds and runs the KHR_draco_mesh_compression test on the host, with AddressSanitizer.
#
# It drives the shipping glTF parser, Draco pass and VROGLTFLoader over the Khronos sample models:
# decoded triangles against the uncompressed model, then small and damaged files. The dispatches,
# files, images and driver underneath are stand-ins, so nothing is drawn: it proves the geometry the
# loader hands on, not the picture.
#
# Usage: scripts/run-gltf-draco-test.sh [other .glb files that must load]
#
# The first run downloads the sample models and Draco. GLTF_SAMPLES (a checkout of
# KhronosGroup/glTF-Sample-Assets) and DRACO_SRC (see build-draco.sh) use local ones.
set -euo pipefail

SAMPLES_COMMIT="6927e3f720516e33929f0361d564a2c075f4b3d2"

for name in GLTF_SAMPLES DRACO_SRC; do
  [ -z "${!name:-}" ] || export "$name=$(cd "${!name}" && pwd)"
done
FILES=()
for file in "$@"; do FILES+=("$(cd "$(dirname "$file")" && pwd)/$(basename "$file")"); done

cd "$(dirname "$0")/.."
RENDERER="$PWD/ViroRenderer"
TEST="$RENDERER/test/draco"
OUT="${TMPDIR:-/tmp}/viro-gltf-draco-test"
mkdir -p "$OUT"

if [ -z "${GLTF_SAMPLES:-}" ]; then
  GLTF_SAMPLES="$OUT/samples-$SAMPLES_COMMIT"
  if [ ! -d "$GLTF_SAMPLES/Models" ]; then
    rm -rf "$GLTF_SAMPLES"
    git clone --quiet --filter=blob:none --no-checkout https://github.com/KhronosGroup/glTF-Sample-Assets.git "$GLTF_SAMPLES"
    git -C "$GLTF_SAMPLES" sparse-checkout set --no-cone \
      /Models/{Box,Duck,Avocado,CesiumMan,RiggedFigure,BrainStem,MorphPrimitivesTest,CesiumMilkTruck,VirtualCity}/{glTF-Draco,glTF-Binary}/ \
      /Models/SimpleSparseAccessor/glTF/
    git -C "$GLTF_SAMPLES" checkout --quiet "$SAMPLES_COMMIT"
  fi
fi

if [ ! "$OUT/libdraco.a" -nt scripts/build-draco.sh ] || [ ! "$OUT/libdraco.a" -nt scripts/draco-limits.patch ]; then
  scripts/build-draco.sh host "$OUT/libdraco.a"
fi

FLAGS=(-std=c++17 -x objective-c++ -w -g -O1 -fsanitize=address -I"$RENDERER" -I"$RENDERER/draco/include"
       -I"$PWD/ios/Libraries/bullet/include" -I"$TEST")

SOURCES=("$TEST/VRODracoTest.mm" "$TEST/VRODracoTestStubs.mm")
for name in VROGLTFLoader VROGLTFDraco VRONode VROSkeleton VROBone VROSkinner VROMorpher VROGeometry \
  VROGeometrySource VROGeometryElement VROGeometryUtil VROData VROAnimatable VROTransaction VROThreadRestricted \
  VROPortal VROAnimationChain VROBoneConstraint VROCamera VROFrustum VROFrustumPlane \
  VROFrustumBoxIntersectionMetadata VROPlane VROTriangle VROBoundingBox VROMath VROByteBuffer VROStringUtil \
  VROLog VROTime VROVector3f VROVector4f VROMatrix4f VROQuaternion VROMaterial VROMaterialVisual VROTexture \
  VROLight VRONodeCamera VRODriver VROKeyframeAnimation VROSkeletalAnimation \
  VROShaderModifier VROBoneUBO VROTimingFunction; do
  SOURCES+=("$RENDERER/$name.cpp")
done

OBJECTS=()
PIDS=()
for src in "${SOURCES[@]}"; do
  obj="$OUT/$(basename "${src%.*}").o"
  clang++ "${FLAGS[@]}" -c "$src" -o "$obj" &
  PIDS+=($!)
  OBJECTS+=("$obj")
done
for pid in "${PIDS[@]}"; do wait "$pid"; done

# Functions the test never reaches (rendering, physics) are left unresolved, as in run-rest-pose-test.sh.
clang++ -fsanitize=address -o "$OUT/dracoTest" "${OBJECTS[@]}" "$OUT/libdraco.a" -framework Foundation -framework QuartzCore \
  -Wl,-undefined,dynamic_lookup

# The loader's own log lines go to stderr.
"$OUT/dracoTest" "$GLTF_SAMPLES/Models" "$OUT" ${FILES[@]+"${FILES[@]}"} 2> "$OUT/log.txt" || {
  status=$?
  grep -A40 "ERROR: AddressSanitizer" "$OUT/log.txt" || true
  exit $status
}
