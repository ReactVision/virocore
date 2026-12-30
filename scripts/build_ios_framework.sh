#!/bin/bash
# Build ViroKit for the iOS device and the iOS Simulator and stage the CI artifact.
#
# Output in ios/dist/:
#   ViroKit.framework     the device framework (iphoneos, arm64), as before
#   ViroKit.xcframework   ios-arm64 plus ios-arm64-simulator
#   ViroKit.podspec
#
# The simulator pass builds arm64, the only simulator arch Xcode 27 runs (macOS 27 is Apple silicon
# only and the iOS 27 simulator runtime has no x86_64). ViroKit.podspec excludes x86_64 from
# simulator builds, because CocoaPods picks an xcframework slice only when it has every arch the
# build asks for. SIMULATOR_ARCHS="arm64 x86_64" adds x86_64 back for an older toolchain.
# Libraries/*/x86_64 and Libraries/GVRAudioSDK/simulator hold the simulator archives ViroKit
# links (ios/build_ios_simulator_libs.sh made their arm64 slices).
#
# VRORiveContent and the Rive runtime are part of the framework; the runtime is built first
# if apple/rive/out does not have it. VIRO_WITH_RIVE=0 leaves both out.
set -euo pipefail
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DERIVED="$REPO_ROOT/ios/build/derived-data"
SIMULATOR_ARCHS="${SIMULATOR_ARCHS:-arm64}"
VIRO_WITH_RIVE="${VIRO_WITH_RIVE:-1}"

if [ "$VIRO_WITH_RIVE" = 1 ]; then
  for target in ios-device ios-simulator; do
    if [ ! -f "$REPO_ROOT/apple/rive/out/$target/libviro_rive_runtime.a" ]; then
      "$REPO_ROOT/scripts/build-rive-runtime-apple.sh" "$target"
    fi
  done
fi
cd "$REPO_ROOT/ios"

xcodebuild \
  -workspace ViroRenderer.xcworkspace \
  -scheme ViroKit \
  -sdk iphoneos \
  -configuration Release \
  -derivedDataPath "$DERIVED" \
  VIRO_WITH_RIVE="$VIRO_WITH_RIVE"

xcodebuild \
  -workspace ViroRenderer.xcworkspace \
  -scheme ViroKit \
  -sdk iphonesimulator \
  -configuration Release \
  -derivedDataPath "$DERIVED" \
  VIRO_WITH_RIVE="$VIRO_WITH_RIVE" \
  ARCHS="$SIMULATOR_ARCHS" \
  ONLY_ACTIVE_ARCH=NO

DEVICE="$DERIVED/Build/Products/Release-iphoneos/ViroKit.framework"
SIMULATOR="$DERIVED/Build/Products/Release-iphonesimulator/ViroKit.framework"
for framework in "$DEVICE" "$SIMULATOR"; do
  test -s "$framework/ViroKit"
  test -d "$framework/Headers"
done

mkdir -p "$REPO_ROOT/ios/dist"
# Replace the staged frameworks so removed headers cannot survive a rebuild.
rm -rf "$REPO_ROOT/ios/dist/ViroKit.framework" "$REPO_ROOT/ios/dist/ViroKit.xcframework"
ditto "$DEVICE" "$REPO_ROOT/ios/dist/ViroKit.framework"
xcodebuild -create-xcframework \
  -framework "$DEVICE" \
  -framework "$SIMULATOR" \
  -output "$REPO_ROOT/ios/dist/ViroKit.xcframework"
cp ViroKit.podspec "$REPO_ROOT/ios/dist/ViroKit.podspec"
test -s "$REPO_ROOT/ios/dist/ViroKit.framework/ViroKit"
test -f "$REPO_ROOT/ios/dist/ViroKit.xcframework/Info.plist"
