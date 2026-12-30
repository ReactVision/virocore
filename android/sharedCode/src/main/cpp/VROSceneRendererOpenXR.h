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
#include <map>
#include <memory>
#include <string>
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
#ifndef XR_USE_TIMESPEC
#define XR_USE_TIMESPEC   // xrConvertTimespecTimeToTimeKHR, for camera frame timestamps
#endif
#include <time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "VROOpenXRBoundaryVisibility.h"
#include "VROOpenXRPanelCompositor.h"
#include "VROOpenXRRenderQuality.h"
#include "VRORivePanel.h"
#include "VROHandOcclusionOpenXR.h"
#include "VROHandJointsOpenXR.h"
#include "VROHandUpdateOpenXR.h"

class VRORendererConfiguration;
class VRODriverOpenGLAndroidOpenXR;
class VROInputControllerOpenXR;
class VRODisplayOpenGLOpenXR;
class VROARSessionOpenXR;
class VROARScene;
class VROSceneController;
class VRONode;
class VROTexture;
struct __attribute__((visibility("hidden"))) VRORiveCompositorLink;

namespace gvr { class AudioApi; }

// Per-eye swapchain state
struct VROOpenXRSwapchain {
    XrSwapchain                          handle   = XR_NULL_HANDLE;
    uint32_t                             width    = 0;
    uint32_t                             height   = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
};

// What the current session can do with compositor panels. Facts from the
// runtime, read on the XR render thread.
struct VROOpenXRCompositorPanelCapabilities {
    // A session exists and its compositor accepts panels.
    bool sessionReady = false;
    // XR_KHR_composition_layer_cylinder was enabled at instance creation.
    bool cylinder = false;
    // Runtime maxLayerCount minus the projection and passthrough slots.
    uint32_t maxPanels = 0;
    // rive-runtime is linked into this ABI (VRORivePanel::isAvailable()).
    bool rive = false;
};

class VROSceneRendererOpenXR : public VROSceneRenderer,
                               public std::enable_shared_from_this<VROSceneRendererOpenXR> {
public:

    // renderQuality is read while the constructor creates the session: the
    // eye-buffer scale sizes the swapchains, which live for the whole session,
    // so it cannot change afterwards. See docs/API_RENDER_QUALITY.md.
    VROSceneRendererOpenXR(VRORendererConfiguration config,
                           std::shared_ptr<gvr::AudioApi> gvrAudio,
                           jobject view, jobject activity, JNIEnv *env,
                           VROOpenXRRenderQuality renderQuality = VROOpenXRRenderQuality());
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

    /**
     * Vibrate a controller. hand: 0 = left, 1 = right, 2 = both. amplitude is
     * 0..1, duration is in seconds.
     *
     * The renderer owns both halves the input controller needs — the XrSession
     * and the controller itself — so it is the only place the two meet. No-op
     * when there is no session yet, or when the runtime never bound a haptic
     * output path for that hand.
     */
    void triggerHaptic(int hand, float amplitude, float durationSec);
    void setHandTrackingEnabled(bool enabled);
    /*
     Report hand joints to ViroViewOpenXR.onNativeHandJoints(float[]) once per
     rendered frame while hand tracking is on. Off by default, so frames do no
     joint work until a listener is attached. Callable from any thread.
     */
    void setHandJointsEnabled(bool enabled) { _handJointsEnabled = enabled; }
    void setSpatialStylusEnabled(bool enabled) { _spatialStylusEnabled = enabled; }

    // Render-thread API: native producers can promote a textured panel into a
    // compositor-managed quad/cylinder layer, instead of the scene projection.
    // The producer callback must submit content for every acquired image.
    // Returns SessionUnavailable before the session exists or after teardown.
    VROOpenXRPanelError addCompositorPanel(const VROOpenXRPanelDesc &desc,
                                           VROOpenXRPanelProducer producer);
    bool updateCompositorPanelPose(const std::string &id, const XrPosef &pose);
    bool setCompositorPanelVisible(const std::string &id, bool visible);
    // Dynamic producer content requires explicit invalidation. Only the
    // registered texture producer is called when this flag is set.
    bool invalidateCompositorPanelContent(const std::string &id);
    bool removeCompositorPanel(const std::string &id);

    // Render-thread API: a Rive compositor panel (viro-external ADR 0001 route
    // B2). Creates a VRORivePanel in texture-ring mode whose worker context
    // shares this session's EGL context, and registers a finish-pass producer
    // (VROOpenXRRivePanelProducer) for it. cornerRadiusMeters rounds the panel
    // through the shared coverage function; the Rive content itself is drawn
    // square. Each published Rive frame posts one invalidateCompositorPanelContent
    // to this thread, so the swapchain is redrawn only while the state machine
    // advances or after input, data or lifecycle changes.
    //
    // On success *outPanel is the Rive panel for loading files, view-model
    // writes and pointer input; its hit test already uses the corner radii.
    // removeCompositorPanel(id) tears down the swapchain, then the finish
    // pass; the ring and the shared context go when the last reference to
    // the Rive panel does, never before the swapchain.
    VROOpenXRPanelError addRiveCompositorPanel(const VROOpenXRPanelDesc &desc,
                                               float cornerRadiusMeters,
                                               VRORivePanelOptions options,
                                               VRORivePanel::StatusListener listener,
                                               std::shared_ptr<VRORivePanel> *outPanel);

    // Presentation changes of compositor panels (Compositor <-> Evicted, with
    // the reason). Called on the XR render thread at the start of the frame
    // after the change, outside layer submission, so the listener may add,
    // remove or update panels and change the scene graph. Replaces any
    // previous listener; null removes it.
    void setCompositorPanelPresentationListener(VROOpenXRPanelPresentationListener listener);
    VROOpenXRPanelPresentation getCompositorPanelPresentation(const std::string &id) const;

    // Scene-mesh fallback for a Rive compositor panel: a texture with the same
    // pixels and corners as its layer (VROOpenXRRivePanelFallback), kept
    // current while the panel is Evicted. Null until the panel is first
    // evicted, and for panels not added through addRiveCompositorPanel.
    // Put it on a quad of the panel's size and pose, with a PremultiplyAlpha
    // material, while the panel is Evicted. Render thread.
    std::shared_ptr<VROTexture> getRiveCompositorPanelFallbackTexture(const std::string &id) const;

    // Render thread. sessionReady is false before the session exists and
    // after teardown; the other fields are then zero or false.
    VROOpenXRCompositorPanelCapabilities getCompositorPanelCapabilities() const;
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
     The head (VIEW space) in _appSpace at a CLOCK_MONOTONIC time in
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

    // ── Runtime classification ────────────────────────────────────────────────
    // Populated once, immediately after xrCreateInstance succeeds, from
    // xrGetInstanceProperties + the negotiated extension set. Read-only after init.
    enum class VROOpenXRVendor { UNKNOWN, META, PICO, KHRONOS_OTHER };
    struct VROOpenXRRuntimeInfo {
        bool            valid              = false;
        VROOpenXRVendor vendor             = VROOpenXRVendor::UNKNOWN;
        char            runtimeName[XR_MAX_RUNTIME_NAME_SIZE] = {0};
        uint16_t        apiMajor           = 0;
        uint16_t        apiMinor           = 0;
        uint32_t        apiPatch           = 0;
        bool            androidCreateInstanceEnabled = false;
        bool            passthroughAvailable         = false;  // usable FB layer or environment alpha blending
        bool            displayRefreshRateAvailable  = false;  // XR_FB_display_refresh_rate
        bool            handTrackingAvailable        = false;  // XR_EXT_hand_tracking
        bool            handAimExtAvailable          = false;  // XR_FB_hand_tracking_aim
        bool            eyeGazeExtensionAvailable    = false;  // XR_EXT_eye_gaze_interaction
        bool            eyeGazeSupported             = false;  // XrSystemEyeGazeInteractionPropertiesEXT
        bool            planeDetectionAvailable      = false;  // XR_EXT_plane_detection
        bool            sceneUnderstandingAvailable  = false;  // XR_FB_scene
        bool            foveationAvailable           = false;  // XR_FB_foveation
        bool            eyeTrackedFoveationAvailable = false;  // XR_META_foveation_eye_tracked
        bool            localFloorAvailable          = false;  // XR_EXT_local_floor / OpenXR 1.1
    };
    VROOpenXRRuntimeInfo _runtimeInfo;

    // ── Plane-detection status ────────────────────────────────────────────────
    // Pending/None/Active are the three values the Java and JS layers already
    // know. TornDown is internal: destroySession() used to store Pending, which
    // made a finished session indistinguishable from one that had never started,
    // so the JS poller kept retrying a session that no longer existed.
    static constexpr int kPlaneDetectionPending  = -1;
    static constexpr int kPlaneDetectionNone     =  0;
    static constexpr int kPlaneDetectionActive   =  1;
    static constexpr int kPlaneDetectionTornDown = -2;

    // Thread ownership:
    //   store Active/None — render thread, at the end of initSession()
    //   store TornDown    — JVM main thread, in destroySession()
    //   load              — React Native UI thread, through a Fabric UIBlock
    //                       that calls ViroViewOpenXR.getPlaneDetectionStatus()
    // Three unrelated threads with no other synchronisation between them. The
    // default seq_cst ordering is kept deliberately: this is a lone int with no
    // dependent data, so relaxed would be sound for the value itself, but
    // seq_cst is what puts the render-thread and main-thread stores in one total
    // order that the UI-thread load observes — without it a load could still see
    // Active after destroySession() has run on the other core. The load happens
    // a handful of times per session, never per frame, so the fence costs
    // nothing measurable.
    std::atomic<int> _planeDetectionStatus{kPlaneDetectionPending};

public:
    const VROOpenXRRuntimeInfo &getRuntimeInfo() const { return _runtimeInfo; }

    // ── Foveation (XR_FB_foveation) ────────────────────────────────────────────
    using VROFoveationLevel = VROOpenXRFoveationLevel;
    // Apply a fixed-foveation level to both eye swapchains. dynamic=true lets the
    // runtime scale the level with GPU load. No-op (returns false) when
    // FB_foveation was not negotiated. Safe to call after session start.
    bool setFoveationLevel(VROFoveationLevel level, bool dynamic);
    // Reports the JS-visible status: -1 pending, 0 no plane source, 1 active. A
    // torn-down session reports 0 — a terminal answer the poller stops on —
    // rather than -1, which it would keep retrying. This introduces no new value
    // to the JS side, which only distinguishes <0 (still unknown) from 0 and 1.
    int getPlaneDetectionStatus() const {
        int status = _planeDetectionStatus.load();
        return status == kPlaneDetectionTornDown ? kPlaneDetectionNone : status;
    }

    bool isFoveationAvailable()           const { return _foveationAvailable; }
    bool isEyeTrackedFoveationAvailable() const { return _eyeTrackedFoveationAvailable; }

    // ── Tracking origin (eye-level vs floor-level) ─────────────────────────────
    // Eye:   XR_REFERENCE_SPACE_TYPE_LOCAL, origin at the head pose at session
    //        start. Every other Viro platform's convention; the upstream default.
    // Floor: origin on the physical floor, so a node at y=0 sits on the floor.
    //        Resolved via a ladder (see createReferenceSpace): native LOCAL_FLOOR
    //        when enumerated, else a LOCAL space offset by the STAGE floor height,
    //        else it stays Eye and reports so — never a hardcoded human height.
    enum class VROTrackingOrigin { Eye, Floor };
    // Request a tracking origin. Rebuilds the reference space when the session
    // is live; otherwise the value is cached and applied at session start. Safe
    // to call before the renderer exists (via the pending flag in ViroViewOpenXR)
    // and from any thread — a live-session rebuild is hopped to the render thread.
    void setTrackingOrigin(VROTrackingOrigin origin);
    VROTrackingOrigin getTrackingOrigin() const { return _trackingOrigin; }

private:
    bool initFoveation();   // called once after swapchain creation
    // Build a reference space for `origin`, following the fallback ladder, into
    // `outSpace` and reporting the type actually created via `outType`. Returns
    // false only on an outright xrCreateReferenceSpace failure.
    // `outPose` is the new space's pose in a fresh space of `outType`.
    bool buildReferenceSpace(VROTrackingOrigin origin, XrSpace *outSpace,
                             XrReferenceSpaceType *outType, XrPosef *outPose);
    // Install `space` as _appSpace and point the AR session at it, so room planes
    // are located in the space the frame is drawn in. Render thread only. Returns
    // the space it replaced, which the caller destroys.
    XrSpace installAppSpace(XrSpace space, XrReferenceSpaceType type, const XrPosef &pose);
    // Locate the STAGE floor's Y offset below LOCAL at `time`. Returns false when
    // STAGE is not enumerated or its position is not locatable this frame.
    bool deriveFloorOffset(XrTime time, float *outOffsetY);
    // Swap _appSpace over to `origin`. Render thread only: it destroys the space
    // the frame loop locates against. setTrackingOrigin() is the public entry.
    void applyTrackingOrigin(VROTrackingOrigin origin);
    void resetFloorDiagnostic();   // re-arm after an app-space rebuild

    bool _foveationAvailable            = false;  // XR_FB_foveation present + fns loaded
    bool _eyeTrackedFoveationAvailable  = false;  // XR_META_foveation_eye_tracked present
    bool _swapchainUpdateStateAvailable = false;  // XR_FB_swapchain_update_state present
    bool _foveationConfigurationAvailable = false;  // XR_FB_foveation_configuration present
    PFN_xrCreateFoveationProfileFB  _pfnCreateFoveationProfile  = nullptr;
    PFN_xrDestroyFoveationProfileFB _pfnDestroyFoveationProfile = nullptr;
    PFN_xrUpdateSwapchainFB         _pfnUpdateSwapchain         = nullptr;

    // ── OpenXR core handles ───────────────────────────────────────────────────
    XrInstance      _instance   = XR_NULL_HANDLE;
    XrSystemId      _systemId   = XR_NULL_SYSTEM_ID;
    XrSession       _session    = XR_NULL_HANDLE;
    // The XrApplicationInfo::apiVersion actually requested at xrCreateInstance.
    // Captured so logRuntimeDiagnostics() can report it verbatim (there is no
    // fallback negotiation — it is simply XR_CURRENT_API_VERSION).
    XrVersion       _requestedApiVersion = 0;
    // The reference space every subsystem (input, projection layer, plane
    // sources) resolves against. Its type follows _trackingOrigin: LOCAL for
    // Eye, LOCAL_FLOOR or an offset LOCAL for Floor. _appSpaceType records what
    // was actually created so recenter and the change-pending handler rebuild
    // like-for-like.
    XrSpace              _appSpace     = XR_NULL_HANDLE;
    XrReferenceSpaceType _appSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    VROTrackingOrigin    _trackingOrigin = VROTrackingOrigin::Eye;
    // Carries the head position into VRORenderer::updateCamera. Without a point of
    // view the camera sits at the app-space origin — which is the physical FLOOR
    // once the origin is LOCAL_FLOOR, putting the culling frustum's apex on the
    // ground and the shaders' camera_position 1.6 m below the eye.
    std::shared_ptr<VRONode> _pointOfView;
    // True once JS calls setTrackingOrigin. Until then a PICO runtime defaults
    // to Floor in createReferenceSpace; an explicit JS choice always wins.
    bool                 _trackingOriginExplicit = false;
    // One-shot floor diagnostic, re-armed on every app-space rebuild. _floorDiagFrames
    // counts tracked, renderable frames so the sample is taken from a settled pose.
    bool                 _loggedEyeHeight = false;
    int                  _floorDiagFrames = 0;
    bool                 _localFloorAvailable = false;  // XR_EXT_local_floor negotiated
    // Y offset (metres, >= 0) of the physical floor below the LOCAL origin, used
    // by the STAGE-emulation rung. Re-derived at session start and on recenter.
    float                _floorOffsetY = 0.0f;
    // True when a Floor origin was requested but STAGE wasn't locatable yet, so the
    // app space is a temporary eye-level LOCAL. renderFrame retries the floor build
    // each frame until it lands, then clears this.
    bool                 _floorOriginPending = false;

    // Log the active interaction profiles only on the first entry to FOCUSED;
    // the INTERACTION_PROFILE_CHANGED event handles subsequent rebinds.
    bool            _loggedFocusProfiles      = false;

    XrSessionState  _sessionState             = XR_SESSION_STATE_UNKNOWN;
    XrTime          _lastPredictedDisplayTime = 0;  // updated each frame; the floor probes locate STAGE at it
    bool            _inputFocused             = false;
    bool            _hasBeenFocused           = false;
    std::atomic<bool> _recenterRequested { false };
    // _appSpace's pose in a fresh space of _appSpaceType (LOCAL or LOCAL_FLOOR).
    XrPosef         _spaceOffset = { {0, 0, 0, 1}, {0, 0, 0} };

    // A recentre moves the base space, so a point fixed in the room has new scene
    // coordinates from _roomMoveAt on: _roomMove maps the old ones to the new.
    bool            _roomMovePending = false;
    XrTime          _roomMoveAt      = 0;
    VROMatrix4f     _roomMove;
    bool            _sessionRunning        = false;
    bool            _passthroughEnabled    = false;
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
    bool            _fbSpatialEntityAvailable = false;  // XR_FB_spatial_entity present
    bool            _fbSpatialQueryAvailable  = false;  // XR_FB_spatial_entity_query present
    bool            _fbSceneCaptureAvailable  = false;  // XR_FB_scene_capture present
    bool            _fbSpatialStorageAvailable   = false;  // XR_FB_spatial_entity_storage present
    bool            _fbSpatialSharingAvailable   = false;  // XR_FB_spatial_entity_sharing present
    bool            _metaSpatialSharingAvailable = false;  // XR_META_spatial_entity_sharing present
    bool            _metaGroupSharingAvailable   = false;  // XR_META_spatial_entity_group_sharing present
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
    bool            _handInteractionAvailable = false;  // XR_EXT_hand_interaction present (Android XR)
    bool            _bdControllerAvailable      = false;  // XR_BD_controller_interaction present (PICO)
    bool            _bdUltraControllerAvailable = false;  // XR_BD_ultra_controller_interaction present (PICO 4 Ultra)
    bool            _renderModelAvailable     = false;  // XR_FB_render_model enabled + supportsRenderModelLoading
    bool            _alphaBlendAvailable      = false;  // view config supports ALPHA_BLEND env blend

    // Startup render quality: the eye-buffer scale createSwapchains() sizes the
    // eye swapchains with, and the foveation level it applies afterwards.
    VROOpenXRRenderQuality _renderQuality;

    // Per-eye swapchains (index 0 = left, 1 = right)
    VROOpenXRSwapchain _swapchains[2];

    // One session owns every independent spatial panel swapchain.
    std::unique_ptr<VROOpenXRPanelCompositor> _panelCompositor;
    bool _cylinderLayerAvailable = false;
    uint32_t _maxCompositorLayers = 0;
    int64_t _panelSwapchainFormat = 0;
    // Layer count the runtime last accepted after rejecting a frame with
    // XR_ERROR_LAYER_LIMIT_EXCEEDED; 0 when no such cap applies. Cleared when
    // a panel is removed, since that may be what made room.
    uint32_t _layerLimitCap = 0;
    // Rive compositor panels by id: frame-to-invalidation link and fallback
    // texture. Render thread only.
    std::map<std::string, std::shared_ptr<VRORiveCompositorLink>> _riveLinks;
    // Every texture-ring Rive panel created on _eglContext, so
    // destroyEGLContext() can dispose the ones still alive (held by a host or
    // a fallback texture) before eglTerminate invalidates their shared
    // contexts. Written on the render thread; read in destroyEGLContext()
    // after that thread has been joined.
    std::vector<std::weak_ptr<VRORivePanel>> _ringPanels;
    // Held by shared_ptr so tasks queued for the next frame can skip the
    // call once this renderer is gone (they capture a weak_ptr).
    std::shared_ptr<VROOpenXRPanelPresentationListener> _hostPresentationListener;
    void onCompositorPanelPresentation(const std::string &id,
                                       VROOpenXRPanelPresentation presentation,
                                       VROOpenXRPanelEvictionReason reason);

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
    // The attached AR scene. Session-state changes publish Normal/Unavailable;
    // renderFrame() refines that per frame from xrLocateViews flags (Limited
    // when only valid, not tracked). Weak: the scene controller owns it.
    std::weak_ptr<VROARScene>                     _arScene;

    // Draws the tracked hands depth-only ahead of each eye's scene pass, via
    // the render context's depth prepass. Always present; off until enabled.
    std::shared_ptr<VROHandOcclusionOpenXR>       _handOcclusion;

    // Per-frame joints for ViroViewOpenXR's hand joints listener. The buffer,
    // the Java array (a global ref) and the method id are made once on the
    // render thread and reused, so a reported frame allocates nothing.
    VROHandJointsOpenXR _handJoints;
    bool _logitechStylusAvailable = false;
    std::atomic<bool> _spatialStylusEnabled { false };
    jfloatArray _spatialStylusArray = nullptr;
    jmethodID _onSpatialStylusMethod = nullptr;
    bool _lastSpatialStylusActive = false;
    std::atomic<bool>   _handJointsEnabled { false };
    jfloatArray         _handJointsArray    = nullptr;
    jmethodID           _onHandJointsMethod = nullptr;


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
    // One-shot runtime facts dump (ALOGI, "[XR-DIAG]" prefix). Pure logging, no
    // state change. Called once after createSwapchains() succeeds.
    void logRuntimeDiagnostics();
    // Opt-in XR_FB_display_refresh_rate request from _renderQuality. Called
    // after each successful xrBeginSession. Returns at once, with no OpenXR
    // call, when no rate was requested (the default). Never fails the session:
    // every error is logged and the runtime keeps its rate.
    void applyDisplayRefreshRate();
    bool initPassthrough();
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
    void pushARTrackingState();
    // ViroViewOpenXR.onNativeInputFocusChanged: Horizon OS took input focus (its
    // menu, a system dialog, sleep) or gave it back.
    void notifyInputFocus(bool focused);
    // ViroViewOpenXR.onNativeRoomMoved, column-major.
    void notifyRoomMoved(const VROMatrix4f &move);
    // Locate the hands for the listener and call into Java. Render thread only.
    void reportHandJoints(XrTime time);
    void releaseHandJointsArray(JNIEnv *env);
    void reportSpatialStylus(XrTime time);
    void releaseSpatialStylusArray(JNIEnv *env);
    void renderFrame();
    // Replaces _appSpace and returns the old one, for the caller to destroy once
    // this frame's layers are submitted; XR_NULL_HANDLE when the recentre failed.
    XrSpace applyRecenter(XrTime time);
    void updateBoundaryVisibility(bool passthroughSubmitted);

    // ── Per-eye render ────────────────────────────────────────────────────────
    void renderEye(int eyeIndex,
                   const XrView &view,
                   VROOpenXRSwapchain &swapchain);
};

#endif  // ANDROID_VROSCENERENDEREROPENBXR_H
