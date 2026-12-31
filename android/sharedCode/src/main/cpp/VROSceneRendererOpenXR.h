// VROSceneRendererOpenXR.h
// ViroRenderer
//
// Scene renderer for Meta Quest via the Khronos OpenXR API.
// Replaces the legacy VROSceneRendererOVR (VrApi) which is not supported
// on Quest 3 and newer hardware.
//
// Lifecycle managed by ViroViewOpenXR (Java) via JNI:
//   constructor  → xrCreateInstance, xrGetSystem, EGL context, xrCreateSession
//   onResume     → start render thread
//   onPause      → signal render thread to pause
//   onDestroy    → stop render thread, destroy session + instance
//
// Render thread loop:
//   xrPollEvent (session state machine)
//   xrWaitFrame / xrBeginFrame
//   for each eye: acquire swapchain → render → release
//   xrEndFrame with projection layer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#ifndef ANDROID_VROSCENERENDEREROPENBXR_H
#define ANDROID_VROSCENERENDEREROPENBXR_H

#include "VROSceneRenderer.h"
#include "VROARHitTestResult.h"
#include <memory>
#include <thread>
#include <atomic>
#include <vector>
#include <mutex>
#include <cmath>
#include <functional>

// Must be defined before openxr_platform.h to enable OpenGL ES + Android types
// (XrSwapchainImageOpenGLESKHR, XrGraphicsBindingOpenGLESAndroidKHR, etc.)
#define XR_USE_GRAPHICS_API_OPENGL_ES
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_TIMESPEC   // xrConvertTimespecTimeToTimeKHR, for camera frame timestamps
#include <time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "VROOpenXRBoundaryVisibility.h"
#include "VROHandOcclusionOpenXR.h"
#include "VROHandUpdateOpenXR.h"

class VRORendererConfiguration;
class VRODriverOpenGLAndroidOpenXR;
class VROInputControllerOpenXR;
class VRODisplayOpenGLOpenXR;
class VROARSessionOpenXR;
class VROSceneController;
class VRONode;

namespace gvr { class AudioApi; }

// Per-eye swapchain state
struct VROOpenXRSwapchain {
    XrSwapchain                          handle   = XR_NULL_HANDLE;
    uint32_t                             width    = 0;
    uint32_t                             height   = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
};

class VROSceneRendererOpenXR : public VROSceneRenderer {
public:

    VROSceneRendererOpenXR(VRORendererConfiguration config,
                           std::shared_ptr<gvr::AudioApi> gvrAudio,
                           jobject view, jobject activity, JNIEnv *env);
    virtual ~VROSceneRendererOpenXR();

    // ── VROSceneRenderer interface ────────────────────────────────────────────
    void initGL()            {}  // OpenXR manages its own context; not used
    void onDrawFrame()       {}  // Render loop runs on dedicated thread; not used
    void onTouchEvent(int action, float x, float y);
    void onKeyEvent(int keyCode, int action);
    void setVRModeEnabled(bool enabled) {}
    // Any thread: the render thread applies it at its next frame.
    void recenterTracking();

    /*
     Ask Horizon OS to run Space Setup (XR_FB_scene_capture). `callback` gets a
     VROARSessionOpenXR::SceneCaptureStatus as an int and the XrResult, exactly
     once: Unsupported (2) when the runtime has no XR_FB_scene_capture or there
     is no room-model session, Busy when a request is already waiting, Failed
     with the XrResult, or Completed. A request still waiting when the session
     is destroyed is answered Failed with XR_ERROR_SESSION_LOST. Renderer thread.
     */
    void requestSpaceSetup(std::function<void(int status, int xrResult)> callback);

    // Wire up the Quest MR (AR) session when the scene is a VROARScene. For a
    // plain VR (VROScene) this behaves exactly like the base implementation.
    // Both overloads must be overridden: ViroViewOpenXR drives scene changes
    // through the timed (float seconds) variant.
    void setSceneController(std::shared_ptr<VROSceneController> sceneController) override;
    void setSceneController(std::shared_ptr<VROSceneController> sceneController, float seconds,
                            VROTimingFunctionType timingFunction) override;

    // ── OpenXR extensions (callable from Java via JNI) ────────────────────────
    /**
     * Enable or disable XR_FB_passthrough mixed-reality mode.
     * No-op if the extension is unavailable on the current device.
     * Safe to call from any thread — changes take effect on the next frame.
     */
    void setPassthroughEnabled(bool enabled);
    /**
     * Style the passthrough layer (XR_FB_passthrough). opacity is the texture
     * opacity factor [0,1]; edge[RGBA] is the edge-highlight colour (alpha 0
     * disables the edge effect). No-op if passthrough is unavailable.
     */
    void setPassthroughStyle(float opacity, float edgeR, float edgeG, float edgeB, float edgeA);
    void setHandTrackingEnabled(bool enabled);
    /**
     * Report the hand joints to ViroViewOpenXR.onNativeHandUpdate (see
     * VROHandUpdateOpenXR). Off by default; while off nothing is copied or
     * sent. Safe from any thread; applies on the next frame.
     */
    void setHandUpdateEnabled(bool enabled);

    /**
     * Let the user's real hands show through virtual content in passthrough:
     * each eye, the tracked hands are drawn depth-only before the scene, so
     * whatever is behind them is never written and the passthrough hand shows.
     * Off by default. Only draws while passthrough and hand tracking are both
     * on (otherwise a no-op, logged once). Safe from any thread; applies on the
     * next frame.
     */
    void setHandOcclusionEnabled(bool enabled);
    /**
     * Draw the tracked hands as a white outline over all virtual content, so a
     * hand behind a panel still shows. Same conditions and threading as hand
     * occlusion, independent of it; the hand geometry follows
     * setHandOcclusionMode and its inflate.
     */
    void setHandOutlineEnabled(bool enabled);
    /**
     * Hand geometry: Mesh (XR_FB_hand_tracking_mesh, the default) or Capsules
     * built from the joints. Mesh falls back to Capsules when the extension is
     * absent.
     */
    void setHandOcclusionMode(VROHandOcclusionMode mode);
    /**
     * Grow the hand geometry by this many millimetres (default 2) so tracking
     * misfit does not leave slivers of the real hand covered.
     */
    void setHandOcclusionInflateMm(float mm);

    /*
     Per-eye swapchain dimensions, or 0 until the session has created them.

     These are what a frame captured off this renderer measures: there is no
     Android surface to ask, so ViroViewOpenXR has no width or height of its own
     and the recorder has to be sized from here instead.
     */
    uint32_t getEyeWidth()  const { return _swapchains[0].width;  }
    uint32_t getEyeHeight() const { return _swapchains[0].height; }

    void onStart();
    void onResume();
    void onPause();
    void onStop();
    void onDestroy();

    /*
     The head (VIEW space) in _stageSpace at a CLOCK_MONOTONIC time in
     nanoseconds: out = [qx, qy, qz, qw, px, py, pz]. For pairing a passthrough
     camera frame, which arrives 20-40 ms after it was exposed, with where the
     head was then. False without XR_KHR_convert_timespec_time or a valid pose.
     */
    bool locateHeadAtMonotonicNs(int64_t monotonicNs, float out[7]);

    /*
     For compositing a passthrough camera frame under the recorded (left) eye:
     the row-major 3x3 homography taking the eye image's NDC (x, y in [-1, 1],
     +y up) to the camera image's UV (u right, v down, [0, 1]), through a plane
     2 m ahead. lens* and K are the camera's pose on the headset and its
     intrinsics; the head is located at the frame's time. False while
     passthrough is off or the head cannot be placed.
     */
    bool passthroughBackgroundTransform(int64_t monotonicNs, const float lensRotation[4],
                                        const float lensTranslation[3], const float K[4],
                                        int width, int height, float outH[9]);
    void onSurfaceCreated(jobject surface)  {}  // OpenXR owns the display surface
    void onSurfaceChanged(jobject surface, VRO_INT w, VRO_INT h) {}
    void onSurfaceDestroyed() {}

    /*
     AR hit test from a ray origin to a destination, against the planes the AR
     session tracks. See VROARSessionOpenXR::performARHitTest for how it resolves.
     Empty if there is no AR session — a plain VR scene has no surfaces to hit.

     There is no 2D-point overload, where VROSceneRendererARCore has one: a
     headset has no screen to take a tap from.
     */
    std::vector<std::shared_ptr<VROARHitTestResult>>
    performARHitTest(VROVector3f rayOrigin, VROVector3f rayDestination);

    /*
     The same test along `ray` from the camera's current position, for callers
     that hold a direction rather than two points (ARCore's
     performARHitTestWithRay(ray) shape). Renderer thread only.
     */
    std::vector<std::shared_ptr<VROARHitTestResult>>
    performARHitTestWithRay(VROVector3f ray);

private:

    // ── OpenXR core handles ───────────────────────────────────────────────────
    XrInstance      _instance   = XR_NULL_HANDLE;
    XrSystemId      _systemId   = XR_NULL_SYSTEM_ID;
    XrSession       _session    = XR_NULL_HANDLE;
    XrSpace         _stageSpace = XR_NULL_HANDLE;  // XR_REFERENCE_SPACE_TYPE_STAGE

    XrSessionState  _sessionState             = XR_SESSION_STATE_UNKNOWN;
    bool            _inputFocused             = false;
    bool            _hasBeenFocused           = false;
    std::atomic<bool> _recenterRequested { false };
    XrPosef         _spaceOffset = { {0, 0, 0, 1}, {0, 0, 0} };  // _stageSpace's pose in LOCAL

    // A recentre moves LOCAL, so a point fixed in the room has new scene
    // coordinates from _roomMoveAt on: _roomMove maps the old ones to the new.
    bool            _roomMovePending = false;
    XrTime          _roomMoveAt      = 0;
    VROMatrix4f     _roomMove;
    bool            _sessionRunning        = false;
    bool            _passthroughEnabled    = false;
    // The blend mode that shows the room on a runtime with no XR_FB_passthrough layer
    // (Android XR). OPAQUE means none is offered, so passthrough is unavailable.
    XrEnvironmentBlendMode _passthroughBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    bool            _handTrackingAvailable = false;  // XR_EXT_hand_tracking present
    bool            _handAimExtAvailable   = false;  // XR_FB_hand_tracking_aim present
    bool            _planeDetectionAvailable = false;  // XR_EXT_plane_detection present
    bool            _timespecConversionAvailable = false;  // XR_KHR_convert_timespec_time present
    PFN_xrConvertTimespecTimeToTimeKHR _xrConvertTimespecTimeToTime = nullptr;
    XrSpace         _headSpace  = XR_NULL_HANDLE;  // VIEW, for locating the head at a camera frame's time
    std::mutex      _eyeCacheMutex;
    XrFovf          _leftEyeFov = {};
    float           _ipd = 0.063f;
    bool            _eyeCacheValid = false;
    bool            _fbSceneAvailable         = false;  // XR_FB_scene present
    bool            _androidTrackablesAvailable = false;  // XR_ANDROID_trackables present
    bool            _fbSpatialEntityAvailable = false;  // XR_FB_spatial_entity present
    bool            _fbSpatialQueryAvailable  = false;  // XR_FB_spatial_entity_query present
    bool            _fbSceneCaptureAvailable  = false;  // XR_FB_scene_capture present
    bool            _eyeGazeAvailable         = false;  // XR_EXT_eye_gaze_interaction present
    bool            _eyeGazeSupported         = false;  // system actually has eye tracking (Quest Pro)
    bool            _boundaryVisibilityAvailable = false;  // XR_META_boundary_visibility present
    bool            _handMeshAvailable        = false;  // XR_FB_hand_tracking_mesh present

    // The boundary is suppressed while passthrough is submitted and shown again
    // when it is not; the runtime refuses suppression without passthrough.
    // _boundaryVisibility is the runtime's state as last confirmed, by an
    // accepted request or its changed event.
    PFN_xrRequestBoundaryVisibilityMETA _pfnRequestBoundaryVisibility = nullptr;
    XrBoundaryVisibilityMETA _boundaryVisibility = XR_BOUNDARY_VISIBILITY_NOT_SUPPRESSED_META;
    uint32_t        _boundaryRequestCooldown = 0;  // frames until the next request

    // Per-eye swapchains (index 0 = left, 1 = right)
    VROOpenXRSwapchain _swapchains[2];

    // Passthrough extension handles (XR_FB_passthrough)
    XrPassthroughFB      _passthrough      = XR_NULL_HANDLE;
    XrPassthroughLayerFB _passthroughLayer = XR_NULL_HANDLE;

    // Extension function pointers — loaded in initPassthrough() via xrGetInstanceProcAddr.
    // All are null until XR_FB_passthrough is confirmed available and initialised.
    PFN_xrCreatePassthroughFB       _pfnCreatePassthrough       = nullptr;
    PFN_xrDestroyPassthroughFB      _pfnDestroyPassthrough      = nullptr;
    PFN_xrPassthroughStartFB        _pfnPassthroughStart        = nullptr;
    PFN_xrPassthroughPauseFB        _pfnPassthroughPause        = nullptr;
    PFN_xrCreatePassthroughLayerFB  _pfnCreatePassthroughLayer  = nullptr;
    PFN_xrDestroyPassthroughLayerFB _pfnDestroyPassthroughLayer = nullptr;
    PFN_xrPassthroughLayerResumeFB  _pfnPassthroughLayerResume  = nullptr;
    PFN_xrPassthroughLayerPauseFB   _pfnPassthroughLayerPause   = nullptr;
    PFN_xrPassthroughLayerSetStyleFB _pfnPassthroughLayerSetStyle = nullptr;

    // ── EGL ──────────────────────────────────────────────────────────────────
    EGLDisplay  _eglDisplay  = EGL_NO_DISPLAY;
    EGLConfig   _eglConfig   = nullptr;
    EGLContext  _eglContext  = EGL_NO_CONTEXT;
    EGLSurface  _eglSurface  = EGL_NO_SURFACE;  // tiny pbuffer surface

    // ── Render thread ─────────────────────────────────────────────────────────
    std::thread       _renderThread;
    std::atomic<bool> _running  { false };
    std::atomic<bool> _paused   { true  };

    // ── Viro subsystems ───────────────────────────────────────────────────────
    // _openxrDriver holds the derived type for getOpenXRDisplay(); base class
    // _driver (VRODriverOpenGLAndroid) is also set to the same shared_ptr in the
    // constructor so that VROSceneRenderer methods (setSceneController, etc.) work.
    std::shared_ptr<VRODriverOpenGLAndroidOpenXR> _openxrDriver;
    std::shared_ptr<VROInputControllerOpenXR>     _inputController;
    std::shared_ptr<gvr::AudioApi>                _gvrAudio;
    jobject                                        _activity = nullptr;

    // Quest MR (AR) session — owns XR_EXT_plane_detection and feeds detected
    // planes into the standard VROARScene anchor pipeline. Null when plane
    // detection is unavailable on the device. Driven once per renderFrame().
    std::shared_ptr<VROARSessionOpenXR>           _arSession;

    // Draws the tracked hands depth-only ahead of each eye's scene pass, via
    // the render context's depth prepass. Always present; off until enabled.
    std::shared_ptr<VROHandOcclusionOpenXR>       _handOcclusion;

    // Carries the head position into the scene camera each frame. The head
    // matrix passed to prepareFrame() is rotation-only, and the renderer takes
    // the camera position from this node alone. Same pattern as ARCore/ARKit.
    std::shared_ptr<VRONode>                      _pointOfView;

    // ── Java callback (onDrawFrame) ───────────────────────────────────────────
    JavaVM  *_jvm      = nullptr;
    jobject  _jview    = nullptr;  // global ref to ViroViewOpenXR instance

    // Hand joints for ViroViewOpenXR.onNativeHandUpdate; holds _jview until onDestroy.
    std::shared_ptr<VROHandUpdateOpenXR> _handUpdate;

    // ── Init / teardown helpers ───────────────────────────────────────────────
    bool initOpenXR();           // xrCreateInstance, xrGetSystem
    bool createEGLContext();
    bool createSession();        // xrCreateSession with GLES binding
    bool createReferenceSpace();
    bool createSwapchains();
    bool initPassthrough();
    void queryPassthroughBlendMode();
    void initBoundaryVisibility();
    bool initHandTracking();     // XR_EXT_hand_tracking — no-op if extension unavailable
    void destroySwapchains();
    void destroySession();
    void destroyEGLContext();
    void destroyOpenXR();

    // ── Render thread ─────────────────────────────────────────────────────────
    // Enable passthrough + wire the AR session when sceneController holds a
    // VROARScene. No-op for plain VR scenes. Called from both setSceneController
    // overloads after the base attaches the scene.
    void attachARSceneIfNeeded(std::shared_ptr<VROSceneController> sceneController);

    void renderLoop();
    void pollEvents();
    void handleSessionStateChange(XrEventDataSessionStateChanged *event);
    // ViroViewOpenXR.onNativeInputFocusChanged: Horizon OS took input focus (its
    // menu, a system dialog, sleep) or gave it back.
    void notifyInputFocus(bool focused);
    // ViroViewOpenXR.onNativeRoomMoved, column-major.
    void notifyRoomMoved(const VROMatrix4f &move);
    void renderFrame();
    // Replaces _stageSpace and returns the old one, which the last frame's layers
    // still use; XR_NULL_HANDLE when the recentre failed.
    XrSpace applyRecenter(XrTime time);
    void updateBoundaryVisibility(bool passthroughSubmitted);

    // ── Per-eye render ────────────────────────────────────────────────────────
    void renderEye(int eyeIndex,
                   const XrView &view,
                   VROOpenXRSwapchain &swapchain);
};

#endif  // ANDROID_VROSCENERENDEREROPENBXR_H
