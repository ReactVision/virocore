#!/usr/bin/env bash
# Host test for VRORiveContent (ViroRenderer/VRORiveContent.cpp), the Apple Rive
# content's queue, frame and teardown logic, under ThreadSanitizer with a fake
# backend. The Metal half is covered by tests/metal/rive_content_test.mm. Also
# checks that the build without Rive compiles and links with no backend, as the
# C++11 the iOS target uses.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-c++}"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/viro-rive-apple-content.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

FLAGS=(-O1 -g -pthread -Wall -Wextra -Werror -Wno-unknown-pragmas
       -I"$ROOT/tests/host_shims" -isystem "$ROOT/ViroRenderer")

"$CXX" -std=c++17 -fsanitize=thread "${FLAGS[@]}" -DVIRO_WITH_RIVE=1 \
    "$ROOT/ViroRenderer/VRORiveContent.cpp" \
    "$ROOT/tests/rive/rive_content_test.cpp" \
    -o "$BUILD_DIR/rive_content_test"
TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=1}" "$BUILD_DIR/rive_content_test"

cat > "$BUILD_DIR/without_rive.cpp" <<'CPP'
#include "VRORiveContent.h"
int __android_log_print(int, const char *, const char *, ...) { return 0; }
int main() {
    return !VRORiveContent::isAvailable() && !VRORiveContent::create(nullptr, 64, 64) ? 0 : 1;
}
CPP
"$CXX" -std=gnu++11 "${FLAGS[@]}" \
    "$ROOT/ViroRenderer/VRORiveContent.cpp" "$BUILD_DIR/without_rive.cpp" \
    -o "$BUILD_DIR/without_rive"
"$BUILD_DIR/without_rive"
echo "rive content: the build without Rive reports it unavailable"
