#!/usr/bin/env bash
# Copyright © 2026 ReactVision
#
# Builds and runs the rest pose test on the host.
#
# It drives the production VRONode::captureRestPose / resetToRestPose over a small model: a
# joint and a mesh node captured as a loader captures them, a skinned and morphed geometry,
# a child that is not part of the model, and the component node's own transform. The node,
# skeleton, bone, skinner and morpher are the shipping sources, with the classes whose vtables
# they reference; functions the test never reaches (rendering, physics, lights) are left
# unresolved at link time and looked up only if called.
set -euo pipefail

cd "$(dirname "$0")/.."
RENDERER="$PWD/ViroRenderer"
BULLET="$PWD/ios/Libraries/bullet/include"
TEST="$RENDERER/test/restpose"
OUT="${TMPDIR:-/tmp}/viro-rest-pose-test"
mkdir -p "$OUT"

# -Wno-argument-outside-range: Bullet's own SSE headers trip it with current clang.
FLAGS=(-std=c++17 -x objective-c++ -w -I"$RENDERER" -I"$BULLET")

SOURCES=(
  "$RENDERER/VRONode.cpp"
  "$RENDERER/VROSkeleton.cpp"
  "$RENDERER/VROBone.cpp"
  "$RENDERER/VROSkinner.cpp"
  "$RENDERER/VROMorpher.cpp"
  "$RENDERER/VROGeometry.cpp"
  "$RENDERER/VROGeometrySource.cpp"
  "$RENDERER/VROData.cpp"
  "$RENDERER/VROAnimatable.cpp"
  "$RENDERER/VROTransaction.cpp"
  "$RENDERER/VROThreadRestricted.cpp"
  "$RENDERER/VROPortal.cpp"
  "$RENDERER/VROAnimationChain.cpp"
  "$RENDERER/VROBoneConstraint.cpp"
  "$RENDERER/VROCamera.cpp"
  "$RENDERER/VROFrustum.cpp"
  "$RENDERER/VROFrustumPlane.cpp"
  "$RENDERER/VROFrustumBoxIntersectionMetadata.cpp"
  "$RENDERER/VROPlane.cpp"
  "$RENDERER/VROTriangle.cpp"
  "$RENDERER/VROBoundingBox.cpp"
  "$RENDERER/VROMath.cpp"
  "$RENDERER/VROByteBuffer.cpp"
  "$RENDERER/VROStringUtil.cpp"
  "$RENDERER/VROLog.cpp"
  "$RENDERER/VROTime.cpp"
  "$RENDERER/VROVector3f.cpp"
  "$RENDERER/VROVector4f.cpp"
  "$RENDERER/VROMatrix4f.cpp"
  "$RENDERER/VROQuaternion.cpp"
  "$TEST/VRORestPoseTest.mm"
)

OBJECTS=()
for src in "${SOURCES[@]}"; do
  obj="$OUT/$(basename "${src%.*}").o"
  clang++ "${FLAGS[@]}" -c "$src" -o "$obj"
  OBJECTS+=("$obj")
done

clang++ -o "$OUT/restPoseTest" "${OBJECTS[@]}" -framework Foundation -Wl,-undefined,dynamic_lookup
"$OUT/restPoseTest"
