# Rive content on Apple platforms

`VRORiveContent` (`ViroRenderer/VRORiveContent.h`) draws a Rive artboard into a texture that
any Viro geometry can show. Depth, transforms and hit testing are the geometry's own; no
UIKit view or compositor layer is involved. Rive always draws with its Metal renderer.

| Platform | Viro driver | How the scene gets the pixels |
| --- | --- | --- |
| visionOS, macOS | Metal (`VRODriverVisionOS`) | samples the texture Rive drew, in the same frame |
| iOS | OpenGL ES | samples IOSurface-backed buffers that Metal has finished with |

Android has its own producer, `VRORivePanel` ([RIVE_RUNTIME.md](RIVE_RUNTIME.md)). The two
share the vendored runtime, the pin in `android/rive/RIVE_RUNTIME_COMMIT`, and the
GPU-neutral code: `VRORivePanelGeometry`, `VRORivePanelContent` and `VRORivePanelPlayer` in
`android/sharedCode/src/main/cpp`.

**Status.** CI builds these sources for iOS, visionOS and macOS, each with Rive, and draws the
macOS tests on a Mac's GPU. Nothing here has run on an iPhone, a Vision Pro or a simulator. See
[Not verified](#not-verified).

## Files

| File | Role | Compiled with |
| --- | --- | --- |
| `ViroRenderer/VRORiveContent.{h,cpp}` | Public API, call queue, when to draw | the target's flags, all builds |
| `ViroRenderer/VRORiveContentSurface.cpp` | Material setup, hit to pointer mapping | the target's flags, all builds |
| `ViroRenderer/VRORiveContentBackend.h` | Interface the platform halves implement | |
| `ios/ViroKit/Rive/VRORiveContentMetal.mm` | Texture for the Metal driver | the target's flags, no ARC |
| `ios/ViroKit/Rive/VRORiveContentOpenGLiOS.mm` | Buffer ring for the iOS driver | the target's flags, ARC |
| `ios/ViroKit/Rive/VRORiveMetalScene.{h,mm}` | Rive's render context, file, frames in flight | Rive flags |
| `ios/ViroKit/Rive/VRORiveSharedSources.mm` | Compiles the three sources shared with Android | Rive flags |
| `ios/ViroKit/Rive/VRORiveRuntimeConfig.h` | The defines the archives were built with | |
| `apple/rive/include/EGL/egl.h` | Two handle types `VRORivePanel.h` names | |

## Build the archives

On macOS with Xcode:

```sh
scripts/build-rive-runtime-apple.sh          # ios-device and visionos-device
scripts/build-rive-runtime-apple.sh all      # those, both simulators and macos
scripts/build-rive-runtime-apple.sh macos ios-simulator
scripts/build-rive-runtime-apple.sh clean all
```

| Target | `build_rive.sh` arguments | Architectures |
| --- | --- | --- |
| `ios-device` | `ios` | arm64 |
| `ios-simulator` | `iossim` | arm64, x86_64 |
| `visionos-device` | `xros` | arm64 |
| `visionos-simulator` | `xrsimulator` | arm64, x86_64 |
| `macos` | none | the host's |

Each writes `apple/rive/out/<target>/libviro_rive_runtime.a`, which combines Rive's renderer,
core, HarfBuzz, SheenBidi and Yoga. The first run needs network access, like the Android
build. The script also links `apple/rive/out/yoga` to the fetched Yoga headers. Everything
under `apple/rive/out` and `apple/rive/dependencies` is gitignored.

The archives are built without LTO, so that they hold native code instead of bitcode tied to
one Xcode version, and with hidden visibility. The script fails if an archive does not embed
the metallib of its own SDK: Rive would link, log an error at run time and draw nothing. After
a change to the build options, run with `clean`; Rive's build refuses to mix them.

## Link them into a target

Without `VIRO_WITH_RIVE=1` the sources above compile to nothing beyond the API, no archive or
header is needed, `VRORiveContent::isAvailable()` is false, and `create()` logs that and
returns null.

With it, a target needs:

- **Define** `VIRO_WITH_RIVE=1` for the whole target. The Metal targets also need `VRO_METAL=1`,
  which they already set.
- **Sources, target's own flags:** `VRORiveContent.cpp`, `VRORiveContentSurface.cpp`, and
  `VRORiveContentMetal.mm` (visionOS, macOS; `-fno-objc-arc`) or `VRORiveContentOpenGLiOS.mm`
  (iOS; ARC).
- **Sources, Rive flags:** `VRORiveMetalScene.mm` and `VRORiveSharedSources.mm`, with

  ```
  -std=c++17 -fobjc-arc -fno-rtti -fno-exceptions
  -fvisibility=hidden -fvisibility-inlines-hidden
  -I ViroRenderer
  -I apple/rive/include
  -I ViroRenderer/rive-runtime/include
  -I ViroRenderer/rive-runtime/renderer/include
  -I ViroRenderer/rive-runtime/dependencies
  -I apple/rive/out/yoga
  ```

  Rive's headers declare classes with ARC-managed members and change layout on `DEBUG` and the
  module defines, so a source that includes them has to match the archives.
  `VRORiveRuntimeConfig.h` sets the defines and stops the build if ARC, RTTI or exceptions are
  wrong. Only these two files include Rive headers.
- **Archive** `libviro_rive_runtime.a` of the same platform: device or simulator.
- **Frameworks** Metal, Foundation, CoreGraphics, CoreText, and on iOS CoreVideo and OpenGLES.

These targets are set up for it. Each leaves Rive out unless it is asked for:

| Target | With Rive |
| --- | --- |
| `ViroKit` (iOS framework) | `scripts/build_ios_framework.sh`, unless `VIRO_WITH_RIVE=0`; in Xcode, the build setting `VIRO_WITH_RIVE = 1` |
| `ViroKitVisionOS` (static library) | `ios/build_visionos.sh`, unless `VIRO_WITH_RIVE=0`; it merges the archives into `ViroKit.xcframework` |
| `viro_metal_renderer` (macOS, `desktop/ViroMetalRenderer.cmake`) | `-DVIRO_WITH_RIVE=ON`, after `scripts/build-rive-runtime-apple.sh macos` |

`ViroKitVisionOS` is itself a static library: whoever links it without `build_visionos.sh`
has to link the archive too. Hidden visibility does not keep two static copies of Rive
apart: an app that also links another static Rive runtime gets duplicate symbols. In the iOS
`ViroKit` framework, which is dynamic, no Rive symbol is exported.

## Use

```cpp
auto content = VRORiveContent::create(driver, 512, 512);   // null if unavailable
content->loadFile(bytes, length);
content->setNumber("level", 0.8f);
renderer->getFrameSynchronizer()->addFrameListener(content);

auto surface = VROSurface::createSurface(1, 1);
content->applyTo(surface->getMaterials().front());
node->setGeometry(surface);
```

Register on the render thread. The synchronizer holds listeners weakly, so the host keeps
`content`.

For input, take a hit test result and pass its position on:

```cpp
float x, y;
if (content->getPointerPosition(hit, &x, &y)) content->pointerDown(x, y);
```

`getPointerPosition` works for `VROSurface` geometry. For other geometry, scale the texture
coordinate of the hit by `getWidth()` and `getHeight()`; (0, 0) is the artboard's top left.

Available calls: `loadFile`, `selectArtboard`, `selectStateMachine`, `setNumber`,
`setBoolean`, `setString`, `fireTrigger`, `pointerDown/Move/Up`, `setPaused`, `resize`,
`dispose`. They return false when refused outright. Failures found later, such as a file that
does not import, are logged and available from `getLastError()`.

## Frames and threads

- Every call but `update` is safe from any thread. Changes are queued and applied on the
  render thread at the next `onFrameWillRender`, before one advance and at most one Rive frame.
- A frame is drawn only while the state machine is moving, or after a queued call changed
  something. The advance is the time since the last frame, at most 0.1 s, and 0 for the first
  frame after a settled or paused one.
- Rive allows three frames on the GPU. If all three are busy, the content skips the frame and
  adds the time to the next one; the render thread does not wait.
- A frame that fails on the GPU is retried twice more, then left until the content changes.
- `dispose()` and the destructor wait for Rive frames in flight, because Rive's completion
  handlers refer to its render context. The texture keeps the last frame for as long as a
  material uses it.

**Metal driver.** Each Rive frame has its own command buffer, committed on the queue of the
frame's command buffer (`VRODriverVisionOS::getFrameCommandBuffer()`), before that one is
committed. The queue is not always the driver's: the visionOS host has one of its own. A host
that calls `enqueue` on its command buffer before rendering breaks this order.

**iOS.** Rive draws into a ring of three `CVPixelBuffer`s. OpenGL ES is shown a buffer once
Metal has completed it, checked once per frame, so content appears one or two frames late.
Metal reuses a buffer once a GL fence says that nothing still samples it.

## Pixels

Premultiplied alpha, sRGB-encoded, transparent where the artboard draws nothing. Both drivers
decode to linear when sampling. `applyTo` sets Constant lighting, `PremultiplyAlpha` blending
and no tone mapping. The textures have no mipmaps, so size them for the distance they are seen
from.

- Node opacity scales the alpha but not the premultiplied colour. Fade inside the artboard.

## Tests

| Test | Covers | Runs on |
| --- | --- | --- |
| `scripts/test-rive-content.sh` | Queue, frame and failure logic with a fake backend, under ThreadSanitizer; the build without Rive | Linux, macOS |
| `scripts/test-rive-panel-content.sh` | The shared file, content and draw code against the real Rive core, under AddressSanitizer | Linux, macOS |
| `scripts/test-rive-panel-geometry.sh` | Fit and alignment against Rive's own | Linux, macOS |
| `tests/metal/rive_content_test.mm`, in `viro_metal_tests` | Pixels read back from the GPU, ordering, resize, teardown | macOS with Metal |

## Not verified

- Any Rive frame on an iPhone, an iPad, a Vision Pro or a simulator. CI compiles and links for
  them and runs only the macOS tests.
- iOS: that `CVOpenGLESTextureCache` accepts buffers Rive has drawn into, on devices and in the
  simulator; the latency; whether three buffers are enough at 120 Hz.
- visionOS: orientation and colour in the headset, both eyes, and frame time.
- In the simulators, and on Macs without an Apple GPU, Rive draws in its atomics mode. It has no
  precompiled pipelines there, so the first frame waits for shader compilation.
- Creation time and memory. Each content has a Rive render context of its own.
- `.riv` files with embedded images do not show them: the image decoders are off, as on Android.
- There is no React Native component for this API.
