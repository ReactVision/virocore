# Release Notes

## v3.6.0-moyo.0

ReactVision 3.5.1 and 3.6.0 merged into the fork. The OpenXR and PICO input, hand joints, Eskiu, Nitro canvas, Rive and Android XR work is unchanged. ViroKit advertises 3.6.0, build 3600, and Android reads `3.6.0-moyo.0` from `VERSION`.

## v3.6.0

**Android records AR sessions and feeds camera listeners without costing camera frames, VPS localisation reports the location's frame for co-location across device families, the phone auto-locks again after a Viro view closes on iOS, and Android 17 reports a camera refused for good.**

### Performance

- **Android: AR session recording runs off the render thread.** The render thread copies each camera image into a pooled buffer; a recorder thread encodes it and drops a frame rather than stall the camera. A Pixel 6 Pro records at 30 fps in a release build (26 to 27 before) and in a debuggable one (6 before).
- **Android: camera images for a `CameraImageListener` are converted off the render thread**, one frame in flight. The new default method `CameraImageListener.isReadyForCameraImage()` lets a listener skip frames it would not use, so they are never copied or converted.
- **Android: the recording's encoder is built before the first frame**, so a recording from a cold start loses no frames near its start.

### VPS and co-location

- **`rvGetVPSLocalizationJson()` reports `worldFromMap`** on iOS and Android once the localiser has converged: the location's map frame in this session's world, which devices of different families share when they meet in a VPS location.

### Recording

- **Android: a repeated ARCore frame is not recorded twice,** and encoder, muxer and sidecar failures are handled without leaving partial files.
- **Android: a scene torn down mid-recording stops its own recording,** Java and native (the torch goes off), and `stopRecording()` no longer races `dispose()` on the scene's native reference. **Binding change:** `ARScene.onRecordingStartSuccess` now takes the camera image size, `(ZII)V`; it is called only from native.

### Fixes

- **iOS: the phone auto-locks again after a Viro view closes** (`VROScreenAwakeHold`). Auto-lock is off only while a Viro view is in a window, and the app's own setting is put back after the last one leaves.
- **A geometry's cached bounds are cleared when its sources change** (`VROGeometry::setSources`), on every platform. On Android a `ViroGeometry` was culled as soon as its node's origin left the view.
- **Android 17: a camera refused for good is reported** through the activity's `ActivityResultRegistry`, so `StartupListener.onFailure` is called instead of the view staying black. Needs `androidx.activity` 1.2 or later in the app, which React Native apps have; the renderer now depends on `androidx.activity:activity:1.7.0`.
