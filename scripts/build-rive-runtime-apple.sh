#!/usr/bin/env bash
# Build the rive-runtime static archives, with Rive's Metal renderer, that
# VRORiveContent links on Apple platforms (VIRO_WITH_RIVE=1, docs/RIVE_APPLE.md).
#
#   scripts/build-rive-runtime-apple.sh                    # ios-device visionos-device
#   scripts/build-rive-runtime-apple.sh all                # every target below
#   scripts/build-rive-runtime-apple.sh macos ios-simulator
#   scripts/build-rive-runtime-apple.sh clean all          # wipe each target first
#
# Targets, each written to apple/rive/out/<target>/libviro_rive_runtime.a:
#   ios-device          arm64
#   ios-simulator       arm64 and x86_64
#   visionos-device     arm64
#   visionos-simulator  arm64 and x86_64
#   macos               the host's architecture
#
# apple/rive/out/yoga links to the fetched yoga headers, which rive's public
# headers include, so projects can use one path whatever the pinned yoga ref is.
set -euo pipefail

usage() {
  echo "usage: $0 [clean] [ios-device] [ios-simulator] [visionos-device]" \
    "[visionos-simulator] [macos] [all]" >&2
}

CLEAN=0
TARGETS=()
for arg in "$@"; do
  case "$arg" in
    clean) CLEAN=1 ;;
    all) TARGETS+=(ios-device ios-simulator visionos-device visionos-simulator macos) ;;
    ios-device|ios-simulator|visionos-device|visionos-simulator|macos) TARGETS+=("$arg") ;;
    -h|--help) usage; exit 0 ;;
    *) echo "error: unknown target '$arg'" >&2; usage; exit 2 ;;
  esac
done
if [[ ${#TARGETS[@]} -eq 0 ]]; then
  TARGETS=(ios-device visionos-device)
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RIVE_RUNTIME="$ROOT/ViroRenderer/rive-runtime"
RIVE_BUILD="$RIVE_RUNTIME/build/build_rive.sh"
PREMAKE_DIR="$ROOT/apple/rive"

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "error: Apple Rive builds require macOS and Xcode." >&2
  exit 2
fi
if ! command -v xcrun >/dev/null 2>&1; then
  echo "error: xcrun not found; install Xcode and select its command-line tools." >&2
  exit 2
fi

# Premake is a host tool even when it emits iOS/visionOS targets. Do not inherit
# CC/CXX/SDKROOT from Homebrew, an Android NDK, or a caller's cross-build shell:
# bootstrap with Xcode's macOS host toolchain, then let Premake select the
# requested Apple target SDK for the generated project.
HOST_SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
HOST_CC="$(xcrun --sdk macosx --find clang)"
HOST_CXX="$(xcrun --sdk macosx --find clang++)"
export SDKROOT="$HOST_SDKROOT"
export CC="$HOST_CC"
export CXX="$HOST_CXX"

# Same modules as the Android build (scripts/build-rive-runtime.sh, docs/RIVE_RUNTIME.md).
# Without this build_rive.sh uses its own defaults, which compile the renderer against the
# rive_decoders library: apple/rive/premake5.lua does not build it, so the combined archive
# would carry an undefined rive::Bitmap::decode.
# --no-lto: a release build is otherwise -flto=full, so the archive would hold LLVM bitcode
# that only the same or a newer Xcode can link. ViroKitVisionOS ships as a static library.
VIRO_RIVE_PREMAKE_ARGS="--with_rive_text --with_rive_layout --no-rive-decoders --no-lto"
RIVE_COMMIT="$(tr -d '[:space:]' < "$ROOT/android/rive/RIVE_RUNTIME_COMMIT")"
YOGA_REF="$(tr -d '[:space:]' < "$RIVE_RUNTIME/dependencies/yoga.ref")"

# build_archive <output> <embedded metallib symbol> <build_rive.sh platform arguments...>
build_archive() {
  local output="$1"
  local metallib="$2"
  shift 2
  local build_dir="$PREMAKE_DIR/out/$output"
  local archive="$build_dir/libviro_rive_runtime.a"
  local libs=(
    "$build_dir/librive_pls_renderer.a"
    "$build_dir/librive.a"
    "$build_dir/librive_harfbuzz.a"
    "$build_dir/librive_sheenbidi.a"
    "$build_dir/librive_yoga.a"
  )

  if [[ "$CLEAN" -eq 1 ]]; then
    rm -rf "$build_dir"
  fi

  # Rive's build script uses the current working directory for premake5.lua
  # and RIVE_OUT. Separate output directories prevent argument reuse between
  # platforms. DEPENDENCIES would move the fetched sources (build/dependency.lua).
  (
    cd "$PREMAKE_DIR"
    env -u RIVE_OS -u RIVE_VARIANT -u RIVE_ARCH -u RIVE_CONFIG \
      -u RIVE_BUILD_SYSTEM -u RIVE_CLEAN -u DEPENDENCIES \
      RIVE_PREMAKE_ARGS="$VIRO_RIVE_PREMAKE_ARGS" \
      SDKROOT="$HOST_SDKROOT" CC="$HOST_CC" CXX="$HOST_CXX" RIVE_OUT="out/$output" \
      "$RIVE_BUILD" ${1+"$@"} release
  )

  local lib
  for lib in "${libs[@]}"; do
    if [[ ! -f "$lib" ]]; then
      echo "error: expected Rive archive not produced: $lib" >&2
      exit 1
    fi
  done

  xcrun libtool -static -o "$archive" "${libs[@]}"
  xcrun ranlib "$archive"

  # Rive loads its Metal shaders from a metallib compiled into the archive, one
  # per SDK. The wrong one links but fails at run time.
  if ! xcrun nm "$archive" 2>/dev/null | grep "$metallib" >/dev/null; then
    echo "error: $archive does not embed $metallib" >&2
    exit 1
  fi
  printf '%s %s\n' "$RIVE_COMMIT" "$VIRO_RIVE_PREMAKE_ARGS" > "$build_dir/viro_rive.stamp"
  echo "Built $archive ($(xcrun lipo -archs "$archive"))"
}

for target in "${TARGETS[@]}"; do
  case "$target" in
    ios-device) build_archive "$target" rive_pls_ios_metallib ios ;;
    ios-simulator) build_archive "$target" rive_pls_ios_simulator_metallib iossim ;;
    visionos-device) build_archive "$target" rive_renderer_xros_metallib xros ;;
    visionos-simulator)
      build_archive "$target" rive_renderer_xros_simulator_metallib xrsimulator ;;
    # No platform argument: build_rive.sh builds for the host.
    macos) build_archive "$target" rive_pls_macosx_metallib ;;
  esac
done

YOGA_HEADERS="$PREMAKE_DIR/dependencies/rive-app_yoga_$YOGA_REF"
if [[ ! -f "$YOGA_HEADERS/yoga/Yoga.h" ]]; then
  echo "error: yoga headers not found at $YOGA_HEADERS" >&2
  exit 1
fi
ln -sfn "../dependencies/rive-app_yoga_$YOGA_REF" "$PREMAKE_DIR/out/yoga"
