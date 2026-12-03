# Release Notes

## v3.4.0

**Quest reads the passthrough camera for session recordings, image targets and the room under video captures, reports hand joints, and plays one-shot sounds. Every node has a rest pose to reset to. AR frames give their depth map to the CPU, and recordings carry what the camera did on each frame, with capture settings for low light.** The native build ships in `@reactvision/react-viro` 3.4.0.

### Quest (OpenXR)

- **Passthrough camera:** `PassthroughCameraFeed` shares the left camera; `PassthroughRecordingSource` records the same video.mp4 and session.jsonl as phones; `VROImageTrackerORB` finds image targets and `VROARSessionOpenXR` publishes them as `VROARImageAnchor`s; video captures draw the room under the scene.
- **Hand joints:** `ViroViewOpenXR.setHandUpdateListener` gets 25 joints per hand, up to 30 times a second, only while a listener is set.
- **Input:** the menu button reaches the scene root; the input presenter holds its event delegate strongly; a `ViroInput` logcat trace follows each click.

### Audio

- **One-shots (`VRODriver::playSoundOneShot`, `VROSoundGVR::playOneShot`, Android `SoundData.playOneShot`)** on Android and iOS: decoded once into GVR audio, up to 8 plays of a clip at once, on a background thread. Web and visionOS return false.
- **Bundled sounds** are copied out of the package once per process and on a background thread; `VROSoundDataGVR` no longer races its delegate against its load; `ViroSound` on Android drives its player from the thread that created it.

### Animation

- **`VRONode::captureRestPose`, `resetToRestPose` and `clearRestPose`:** transform, morph weights and skeleton. The glTF and FBX loaders capture every node they build.

### AR

- **`VROARFrame::getDepthMap`:** depth in metres, confidence, intrinsics and pose, from LiDAR, the monocular estimator or ARCore.
- **Recording for low light:** per-frame `exposure`, `light` and `tracking` in session.jsonl; `VROARRecordingConfig` gains `maxExposureSeconds`, `torch`, `hevc`, `bitrate` and `stills`; `VROARSession::getCaptureConditions()`.

### Fixed

- **Physics:** a box inferred from a scaled node keeps a solid core; the web no longer adds and removes each body twice.
- **glTF:** byte and short skin weights no longer explode the mesh; two loads cannot share the loader's static caches.
- **Hit tests** no longer crash on a geometry without a vertex source.
- **Android controllers:** ray and forward-vector requests always call back.
