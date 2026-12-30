# Release Notes

## v3.7.0 (unreleased)

**The AR camera gains a torch, zoom, images with their pose and intrinsics; iOS gains body tracking and a frame rate setting; glTF models with Draco meshes load. The world mesh on Android is more accurate and costs less, and closing AR views on Android no longer crashes.**

### AR camera

- **`VROARSession::setTorchEnabled`** turns the torch on in AR, on iOS 16 and later and Android.
- **`VROARSession::setCameraZoom`** zooms from 1 to 10 times, with taps, hit tests, occlusion and projections following.
- **`VROARScene::captureCameraFrame`** gives the latest AR frame in RGBA with its intrinsics, pose and time, converted off the render thread.
- **`VROARScene::getCameraIntrinsics`** gives the focal length and principal point, with the size of the image they belong to.
- **iOS: `VROARSessioniOS::setBodyTrackingEnabled` and `getBodies`** give 17 joints in world space, on an A12 chip or later.

### Rendering and models

- **`KHR_draco_mesh_compression`** on Android, Quest, iOS, visionOS and the web, decoded on the loading thread. The decoder is Draco 1.5.9, in its own namespace.
- **iOS: `setPreferredFrameRate:`** in `VROViewAR` and `VROViewScene`. The default stays at 60.
- **`VROMaterial::setChromaKeyFilteringRange`** sets the threshold and the fade of a chroma key.
- **iOS and Android: a model's pictures are decoded off the render thread:** 2 ms on it instead of about half a second for four 4096 px textures.
- **The scene's depth is copied only when a shader reads it.**

### World mesh and physics

- **Android: the whole depth image is fused,** and doubtful depth needs a second image to agree. On a recorded walk through one room (Pixel 6 Pro), the points within 10 cm of the mesh went from 52% to 85%.
- **Fusing takes 26 ms instead of 88** for a room of 120,000 vertices on a Pixel 6 Pro, with the same result.
- **The wireframe stays on the GPU,** with up to 30,000 lines (`debugDrawMaxEdges`), any color (`debugDrawColor`) and a grid that holds still.
- **The physics shape is built in the background, one at a time,** so the mesh collides on slower devices too.
- **Fast and small bodies stop at static and kinematic bodies** instead of passing through.
- **A mesh saved from depth is simplified** and can be saved without blocking (`ARScene.rvSnapshotWorldMeshAsync`).

### Fixes

- **Android: AR views.** Only one uses the camera at a time, and one can be closed right after it is paused, or outlive a newer one, without crashing.
- **Android: depth comes back after ARCore loses tracking,** and an old depth image is not used again.
- **Android: a plane's outline and centre match its anchor.**
- **Android: textures and models disposed while they load no longer crash,** copies of one bundled model load at once, and downloaded models do not stay in the cache.
- **iOS: gestures land under the finger in landscape,** a screenshot no longer freezes the camera, and planes and targets survive a change of AR configuration.
- **iOS and Android: the scene's camera follows the device in AR,** so a `ViroARCamera` no longer pins the world to the phone.
- **Damaged, empty or cut-off model files report an error** instead of crashing.

### Check when upgrading

- **A texture on a sphere that faces outward is no longer mirrored.** An app that mirrored its picture has to stop, and one that looks at the texture from inside should set `facesOutward` to false.
- **Android: `stride` and `minConfidence` of `VROWorldMeshConfig` do not apply to the depth image any more;** `maxDepth` does.
- **The vertices of a mesh saved from depth are no longer evenly spread.** Weigh by area to measure a room from them.
