#!/usr/bin/env bash
# Copyright © 2026 ReactVision
#
# Builds the Draco decoder the glTF loader uses for KHR_draco_mesh_compression, for every
# platform, from one pinned release. VROGLTFDraco.cpp is the only file that includes it.
#
# Only the mesh decoder is built, with the features of Draco's glTF bitstream
# (DRACO_GLTF_BITSTREAM in its CMake). The sources are compiled directly: Draco's own CMake
# target always adds the encoder, the file readers and the animation code. draco-limits.patch
# adds two size checks, where the decoder allocates from counts in the data.
#
# `draco` is renamed to `viro_draco` as it is compiled, so an app that links its own Draco
# does not clash with this one. Hidden visibility alone is not enough: on visionOS ViroKit is
# a static library.
#
# Output:
#   ViroRenderer/draco/                                       headers, LICENSE, AUTHORS, version.txt
#   android/sharedCode/src/main/jniLibs/<abi>/libdraco.a      arm64-v8a, armeabi-v7a
#   ios/Libraries/draco/<iphoneos|iphonesimulator|xros|xrsimulator>/libdraco.a
#   wasm/libs/draco/libdraco.a
#
# Usage:
#   scripts/build-draco.sh [android] [ios] [visionos] [web]      (default: all)
#
# Android needs ANDROID_HOME (or ~/Library/Android/sdk) with the NDK below, web an activated
# emsdk. DRACO_SRC uses an existing checkout of the pinned commit instead of cloning.
#
# scripts/run-gltf-draco-test.sh calls this as `build-draco.sh host <output.a>`, which builds
# only a macOS archive with AddressSanitizer.
set -euo pipefail

DRACO_VERSION="1.5.9"
DRACO_COMMIT="554628821c3448319d7d4ae48db170b8c63e1aaf"
NDK_VERSION="27.1.12297006"
ANDROID_API="24"
IOS_MIN="15.1"
VISIONOS_MIN="1.0"

SOURCES=(
  attributes/attribute_octahedron_transform
  attributes/attribute_quantization_transform
  attributes/attribute_transform
  attributes/geometry_attribute
  attributes/point_attribute
  compression/attributes/attributes_decoder
  compression/attributes/sequential_attribute_decoder
  compression/attributes/sequential_attribute_decoders_controller
  compression/attributes/sequential_integer_attribute_decoder
  compression/attributes/sequential_normal_attribute_decoder
  compression/attributes/sequential_quantization_attribute_decoder
  compression/bit_coders/rans_bit_decoder
  compression/entropy/symbol_decoding
  compression/mesh/mesh_decoder
  compression/mesh/mesh_edgebreaker_decoder
  compression/mesh/mesh_edgebreaker_decoder_impl
  compression/mesh/mesh_sequential_decoder
  compression/point_cloud/point_cloud_decoder
  core/bit_utils
  core/data_buffer
  core/decoder_buffer
  core/draco_types
  core/options
  core/quantization_utils
  mesh/corner_table
  mesh/mesh
  mesh/mesh_attribute_corner_table
  metadata/geometry_metadata
  metadata/metadata
  metadata/metadata_decoder
  point_cloud/point_cloud
)

# What VROGLTFDraco.cpp includes; the headers these pull in are copied with them.
PUBLIC_HEADERS=(
  draco/compression/mesh/mesh_edgebreaker_decoder.h
  draco/compression/mesh/mesh_sequential_decoder.h
  draco/core/varint_decoding.h
)

CALLER="$PWD"
cd "$(dirname "$0")/.."
ROOT="$PWD"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

if [ $# -eq 0 ]; then
  set -- android ios visionos web
fi

if [ -n "${DRACO_SRC:-}" ]; then
  DRACO_SRC="$(cd "$CALLER" && cd "$DRACO_SRC" && pwd)"
else
  DRACO_SRC="$WORK/src"
  git clone --quiet --depth 1 --branch "$DRACO_VERSION" https://github.com/google/draco.git "$DRACO_SRC"
fi
if [ "$(git -C "$DRACO_SRC" rev-parse HEAD)" != "$DRACO_COMMIT" ]; then
  echo "error: $DRACO_SRC is not Draco $DRACO_VERSION ($DRACO_COMMIT)" >&2
  exit 1
fi
mkdir "$WORK/patched"
cp -R "$DRACO_SRC/src" "$WORK/patched/"
patch --quiet -p1 -d "$WORK/patched" < scripts/draco-limits.patch
SRC="$WORK/patched/src"

# Draco's CMake generates this from its options; these are the ones DRACO_GLTF_BITSTREAM sets.
mkdir -p "$WORK/gen/draco"
cat > "$WORK/gen/draco/draco_features.h" <<'FEATURES'
#ifndef DRACO_FEATURES_H_
#define DRACO_FEATURES_H_

#define DRACO_MESH_COMPRESSION_SUPPORTED
#define DRACO_NORMAL_ENCODING_SUPPORTED
#define DRACO_STANDARD_EDGEBREAKER_SUPPORTED

#endif  // DRACO_FEATURES_H_
FEATURES

# RTTI stays on: the loader derives from Draco's decoders and needs their type information.
FLAGS=(-std=c++17 -O2 -DNDEBUG -fPIC -fno-exceptions -fvisibility=hidden -fvisibility-inlines-hidden
       -ffunction-sections -fdata-sections -w -Ddraco=viro_draco -I"$WORK/gen" -I"$SRC")

# build_archive <output.a> <ar> <compiler and target flags...>
build_archive() {
  local out="$1" ar="$2"
  shift 2
  local dir="$WORK/obj/$(echo "$out" | tr '/' '_')"
  mkdir -p "$dir" "$(dirname "$out")"
  local objects=() pids=()
  for src in "${SOURCES[@]}"; do
    local obj="$dir/$(basename "$src").o"
    # From inside the sources, so no path of this machine ends up in the archive.
    (cd "$SRC" && "$@" "${FLAGS[@]}" -c "draco/$src.cc" -o "$obj") &
    pids+=($!)
    objects+=("$obj")
  done
  for pid in "${pids[@]}"; do wait "$pid"; done
  rm -f "$out"
  # D (llvm-ar) and ZERO_AR_DATE (Apple's ar) keep dates and user ids out of the archive.
  "$ar" Dcrs "$out" "${objects[@]}" 2>/dev/null || ZERO_AR_DATE=1 "$ar" crs "$out" "${objects[@]}"
}

apple_archive() {
  local out="$1" sdk="$2" target="$3"
  build_archive "$out" "$(xcrun -f ar)" xcrun clang++ -target "$target" -isysroot "$(xcrun --sdk "$sdk" --show-sdk-path)"
}

apple_simulator() {
  local out="$1" sdk="$2" target="$3"
  apple_archive "$WORK/$sdk/arm64.a" "$sdk" "arm64-$target"
  apple_archive "$WORK/$sdk/x86_64.a" "$sdk" "x86_64-$target"
  mkdir -p "$(dirname "$out")"
  xcrun lipo -create "$WORK/$sdk/arm64.a" "$WORK/$sdk/x86_64.a" -output "$out"
}

if [ "$1" = "host" ]; then
  build_archive "$2" "$(xcrun -f ar)" xcrun clang++ -g -fsanitize=address
  exit 0
fi

for platform in "$@"; do
  echo "--- $platform ---"
  case "$platform" in
    android)
      NDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/$NDK_VERSION"
      BIN="$(echo "$NDK"/toolchains/llvm/prebuilt/*/bin)"
      LIBS="$ROOT/android/sharedCode/src/main/jniLibs"
      build_archive "$LIBS/arm64-v8a/libdraco.a" "$BIN/llvm-ar" "$BIN/clang++" --target="aarch64-linux-android$ANDROID_API"
      build_archive "$LIBS/armeabi-v7a/libdraco.a" "$BIN/llvm-ar" "$BIN/clang++" --target="armv7a-linux-androideabi$ANDROID_API" -mthumb
      ;;
    ios)
      apple_archive "$ROOT/ios/Libraries/draco/iphoneos/libdraco.a" iphoneos "arm64-apple-ios$IOS_MIN"
      apple_simulator "$ROOT/ios/Libraries/draco/iphonesimulator/libdraco.a" iphonesimulator "apple-ios$IOS_MIN-simulator"
      ;;
    visionos)
      apple_archive "$ROOT/ios/Libraries/draco/xros/libdraco.a" xros "arm64-apple-xros$VISIONOS_MIN"
      apple_simulator "$ROOT/ios/Libraries/draco/xrsimulator/libdraco.a" xrsimulator "apple-xros$VISIONOS_MIN-simulator"
      ;;
    web)
      build_archive "$ROOT/wasm/libs/draco/libdraco.a" emar em++
      ;;
    *)
      echo "error: unknown platform '$platform'" >&2
      exit 1
      ;;
  esac
done

echo "--- headers ---"
OUT="$ROOT/ViroRenderer/draco"
rm -rf "$OUT/include"
mkdir -p "$OUT/include"
for header in "${PUBLIC_HEADERS[@]}"; do echo "#include \"$header\""; done > "$WORK/headers.cc"
clang++ -std=c++17 -I"$WORK/gen" -I"$SRC" -MM "$WORK/headers.cc" | tr ' ' '\n' | grep '/draco/.*\.h$' | sort -u |
while read -r header; do
  relative="draco/${header##*/draco/}"
  # ${header##*/draco/} drops everything up to the last /draco/, the include root's own folder.
  mkdir -p "$OUT/include/$(dirname "$relative")"
  cp "$header" "$OUT/include/$relative"
done
cp "$DRACO_SRC/LICENSE" "$DRACO_SRC/AUTHORS" "$OUT/"
echo "Draco $DRACO_VERSION ($DRACO_COMMIT) with scripts/draco-limits.patch, built by scripts/build-draco.sh" > "$OUT/version.txt"

find android/sharedCode/src/main/jniLibs ios/Libraries/draco wasm/libs/draco -name libdraco.a -exec ls -l {} + 2>/dev/null
