# Release Notes

## v3.5.1

**Android and Quest move many nodes a frame for the cost of one bounds pass, cloud anchor hosts report how many features they stored, cancelled touches end on Android and iOS, and a bad shader no longer takes a web page down.**

### Performance

- **Android and Quest: one bounds pass per scene per main-thread task** (`Node.updateAllUmbrellaBounds`, `CoalescedUpdater`). Every `setPosition`, `setRotation` and `setScale` walked the whole scene with a JNI call per node; `getBoundingBox()` and `getBoundingBoxLocal()` still return current bounds.

### Cloud anchors

- **`rvGetScanDiagnosticsJson` covers anchor-placed hosts** and adds `storedFeatures`, `minStoredFeatures` and `recommendedStoredFeatures`, from Spatial 1.5.1, which refuses a host that stores fewer than 100 features.

### Input

- **Android: a touch taken by a parent view ends** (`ViroTouchGestureListener` handles `ACTION_CANCEL`): the drag ends and no click fires.
- **iOS: a cancelled pan cancels the touch** instead of moving it, and a cancelled pinch or rotation ends like a lifted finger.

### Fixes

- **Android: the game loop no longer races the render thread** when a `ViroGameLoop` mounts, unmounts or changes its fixed rate mid-frame.
- **Web: a shader that fails to compile is skipped and logged** instead of aborting the page.
- **Web: shader overrides reach only as far as native.** **Binding change:** `viroSetShaderOverrides(node, materials, recursive)` and `viroApplyShaderOverride(node, material, recursive)` take a third argument.
