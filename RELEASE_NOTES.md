# Release Notes

## v3.5.0

**Quest draws the wearer's hands as an outline and can ask for Space Setup, a drag can report without moving, Android plays video as an emission map, the web build takes camera planes and caps its frame rate, and a round of renderer and input fixes.**

### Quest (OpenXR)

- **Hand outline:** `ViroViewOpenXR.setHandOutlineEnabled`, drawn over virtual content from the hand-occlusion geometry.
- **Space Setup:** `ViroViewOpenXR.requestSpaceSetup(SpaceSetupListener)` through `XR_FB_scene_capture`, answered once on the UI thread; the room is queried again on the next frame when it completes.
- **The laser ends at the grab point while dragging,** and no longer sticks during a drag that leaves its node in place.

### Input

- **`VRODragType::ReportOnly`:** the node stays put and the drag is reported.
- **Taps reach the scene on Android** (`ViroTouchGestureListener`), go to what is under the finger on phones and the web, and a handler-less node under a rotated parent no longer takes them.

### Rendering

- **Android: video as an emission map** (`VROShaderFactory::createEmissiveEGLImageModifier`).
- **`vec2` and texture shader uniforms survive a material copy;** Android can set `vec2` (`Material.setShaderUniform(String, float, float)`).
- **Rough metal under HDR lighting is smooth,** PBR with a custom surface modifier keeps its colour, text atlas rows no longer overlap (OpenGL and Metal), particle explosions draw, and a glTF mesh sharing a buffer view no longer overruns its descriptor.
- **Android: leaving a scene with a `ViroGameLoop` no longer crashes.**

### Web

- **`viroUpdateTextureFromYuv` and `viroSetSourceTextureRotation`:** camera planes converted and turned on the GPU.
- **`viroSetMaxFrameRate`** and **`viroSetShaderOverrides`** (overrides that can be cleared and re-applied).
- **A portal's sky shows through its doorway from outside.**
