#!/usr/bin/env bash
# Host unit test for the parts of the Metal driver's sound that use no Apple framework:
# playback of a decoded clip, distance rolloff and room estimation. Builds and runs
# tests/metal/sound_voice_test.cpp.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/viro-sound-voice.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

"$CXX" -std=c++14 -O2 -Wall -Wno-unknown-pragmas -Wno-sign-compare \
    -I"$ROOT/tests/host_shims" -I"$ROOT/ViroRenderer" -I"$ROOT/ios/ViroKit/VisionOS" \
    "$ROOT/tests/metal/sound_voice_test.cpp" \
    "$ROOT/ios/ViroKit/VisionOS/VROSoundVoice.cpp" \
    "$ROOT/ios/ViroKit/VisionOS/VROSoundRoom.cpp" \
    -o "$BUILD_DIR/sound_voice_test"
"$BUILD_DIR/sound_voice_test"
