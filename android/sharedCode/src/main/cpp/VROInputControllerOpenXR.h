// VROInputControllerOpenXR.h
// ViroRenderer
//
// OpenXR input controller for Meta Quest Touch / Touch Plus controllers.
// Uses the OpenXR action-based input system:
//   - Actions are declared at session creation time (createActionSet)
//   - Bindings are suggested for /interaction_profiles/oculus/touch_controller
//   - Per-frame: xrSyncActions → query poses, buttons, axes
//
// M2 coverage:
//   Right controller  → ViroOculus::Controller  (primary ray, hover, trigger click)
//   Left controller   → ViroOculus::LeftController (pose + trigger click)
//   Right grip        → ViroOculus::RightGrip   (click on ≥0.5 squeeze)
//   Left grip         → ViroOculus::LeftGrip
//   A button (right)  → ViroOculus::AButton
//   B button (right)  → ViroOculus::BackButton  (back navigation)
//   X button (left)   → ViroOculus::XButton
//   Y button (left)   → ViroOculus::YButton, and back navigation as B
//   Menu (left)       → ViroOculus::MenuButton  (the app's menu, as is the palm menu pinch)
//   Right thumbstick  → ViroOculus::RightThumbstick via onScroll
//   Left thumbstick   → ViroOculus::LeftThumbstick  via onScroll
//   Haptics           → triggerHaptic(session, hand, amplitude, durationSec)
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#ifndef ANDROID_VROINPUTCONTROLLEROPENXR_H
#define ANDROID_VROINPUTCONTROLLEROPENXR_H

#include <functional>
#include <memory>
#include <utility>
#include <vector>
#include <openxr/openxr.h>
#include "VROInputControllerBase.h"
#include "VROHandUpdateOpenXR.h"

class VROInputControllerOpenXR : public VROInputControllerBase {
public:
    explicit VROInputControllerOpenXR(std::shared_ptr<VRODriver> driver)
        : VROInputControllerBase(driver) {}

    virtual ~VROInputControllerOpenXR();

    /*
     * Called once after xrCreateSession. Creates the action set, declares all
     * actions, suggests interaction profile bindings, and calls
     * xrAttachSessionActionSets. Must be called before the session enters
     * XR_SESSION_STATE_READY.
     */
    bool createActionSet(XrInstance instance, XrSession session, bool eyeGazeSupported = false);

    /*
     * Destroy controller action spaces. Call before xrDestroySession.
     */
    void destroySpaces();

    /*
     * Destroy the action set and its actions. Call before xrDestroyInstance:
     * the renderer keeps this controller alive past it, and the loader
     * refuses a destroy once the instance is gone.
     */
    void destroyActionSet();

    /*
     * Initialize XR_EXT_hand_tracking. Loads function pointers, creates left/right
     * hand trackers. No-op (returns false) if the extension was not enabled at
     * instance creation time.
     *
     * @param aimExtAvail  true if XR_FB_hand_tracking_aim was also enabled
     */
    bool initHandTracking(XrInstance instance, XrSession session, bool aimExtAvail);

    /*
     * Destroy hand trackers. Call before xrDestroySession.
     */
    void destroyHandTrackers();

    /*
     * Called every frame after prepareFrame (VRORenderer already set camera).
     * Syncs actions and emits Viro input events.
     *
     * @param session    Active XrSession
     * @param baseSpace  Reference space used for pose location (stage/local)
     * @param time       Predicted display time from XrFrameState
     * @param camera     Current Viro camera (for gaze / forward direction)
     */
    void onProcess(XrSession session, XrSpace baseSpace,
                   XrTime time, const VROCamera &camera);

    /*
     * Trigger haptic feedback on the given hand (0 = left, 1 = right).
     * No-op if the vibration action was not successfully created.
     */
    void triggerHaptic(XrSession session, int hand,
                       float amplitude = 0.5f, float durationSec = 0.05f);

    VROVector3f getDragForwardOffset() override;

    std::string getHeadset()    override { return "quest"; }
    std::string getController() override { return "touch"; }

    /*
     * Set a callback invoked on the render thread when the B or Y button is
     * pressed (ClickDown). Used to dispatch KEYCODE_BACK to the host Activity
     * so React Native's BackHandler fires in VRActivity.
     */
    void setBackButtonCallback(std::function<void()> callback) {
        _backButtonCallback = std::move(callback);
    }

protected:
    std::shared_ptr<VROInputPresenter> createPresenter(
        std::shared_ptr<VRODriver> driver) override;

    /*
     * Buttons ride their hand's aim ray: grip / A / thumbstick → Controller,
     * grip / X / Y / thumbstick → LeftController. Menu reaches no hit node (see
     * notifyMenuButton) and maps to LeftController only so its haptic pulse
     * goes to the left hand. BackButton (B) stays unmapped and resolves
     * against the legacy hit.
     */
    int rayForSource(int source) const override;

private:
    /*
     * Buttons and gestures are polled before this frame's hit update, so
     * their edges are queued and flushed at the end of onProcess.
     */
    void queueButtonEvent(int source, VROEventDelegate::ClickState state);
    /*
     * The trigger and the pinch press one source, as do the squeeze and the
     * grab, and a side can have a hand and a controller active at once. So an
     * input's edge is queued only while the other input is up, and the source
     * sees one press however the two overlap.
     */
    void updatePress(int source, bool &state, bool other, bool pressed);
    /*
     * MenuButton opens the app's menu rather than pressing what a ray points
     * at, so the controller's delegates (ViroController) hear it, and the scene
     * root hears its ClickDown and ClickUp (not Clicked, so no scene onClick fires).
     * No other node does: it never clicks or drags one.
     */
    void notifyMenuButton(VROEventDelegate::ClickState state);
    std::vector<std::pair<int, VROEventDelegate::ClickState>> _pendingButtons;

    // ── Action set ────────────────────────────────────────────────────────────
    XrActionSet _actionSet = XR_NULL_HANDLE;

    // ── Aim pose actions (one per hand) ──────────────────────────────────────
    XrAction _leftAimPoseAction  = XR_NULL_HANDLE;
    XrAction _rightAimPoseAction = XR_NULL_HANDLE;

    // ── Trigger (float, per hand — click detected at ≥0.5) ───────────────────
    XrAction _leftTriggerAction  = XR_NULL_HANDLE;
    XrAction _rightTriggerAction = XR_NULL_HANDLE;

    // ── Grip / squeeze (float, per hand — click detected at ≥0.5) ────────────
    XrAction _leftGripAction  = XR_NULL_HANDLE;
    XrAction _rightGripAction = XR_NULL_HANDLE;

    // ── Face buttons ─────────────────────────────────────────────────────────
    XrAction _aButtonAction = XR_NULL_HANDLE;  // right hand A
    XrAction _bButtonAction = XR_NULL_HANDLE;  // right hand B  (→ BackButton)
    XrAction _xButtonAction = XR_NULL_HANDLE;  // left  hand X
    XrAction _yButtonAction = XR_NULL_HANDLE;  // left  hand Y
    XrAction _menuAction    = XR_NULL_HANDLE;  // left  hand Menu (→ MenuButton)

    // ── Thumbstick axes (vector2f, per hand) ─────────────────────────────────
    XrAction _leftThumbstickAction  = XR_NULL_HANDLE;
    XrAction _rightThumbstickAction = XR_NULL_HANDLE;

    // ── Haptic output (one per hand) ─────────────────────────────────────────
    XrAction _leftVibrateAction  = XR_NULL_HANDLE;
    XrAction _rightVibrateAction = XR_NULL_HANDLE;

    // ── Action spaces for aim poses ───────────────────────────────────────────
    XrSpace _leftSpace  = XR_NULL_HANDLE;
    XrSpace _rightSpace = XR_NULL_HANDLE;

    // ── Eye gaze (XR_EXT_eye_gaze_interaction; Quest Pro only) ────────────────
    // Additive input source: when the device reports eye-tracking support, the
    // gaze pose drives an extra ViroOculus::EyeGaze ray that feeds the same
    // hit-test / onHover path as the controllers. Disabled (no-op) otherwise.
    XrAction _eyeGazePoseAction = XR_NULL_HANDLE;
    XrSpace  _eyeGazeSpace      = XR_NULL_HANDLE;
    bool     _eyeGazeEnabled    = false;

    // ── Back button callback ──────────────────────────────────────────────────
    std::function<void()> _backButtonCallback;

    // ── Edge-detection state (previous frame) ────────────────────────────────
    bool _prevTriggerLeft  = false;
    bool _prevTriggerRight = false;
    bool _prevGripLeft     = false;
    bool _prevGripRight    = false;
    bool _prevAButton      = false;
    bool _prevBButton      = false;
    bool _prevXButton      = false;
    bool _prevYButton      = false;
    bool _prevMenuButton   = false;

    // ── Hand tracking (XR_EXT_hand_tracking) ─────────────────────────────────
    PFN_xrCreateHandTrackerEXT  _pfnCreateHandTracker  = nullptr;
    PFN_xrDestroyHandTrackerEXT _pfnDestroyHandTracker = nullptr;
    PFN_xrLocateHandJointsEXT   _pfnLocateHandJoints   = nullptr;

    XrHandTrackerEXT _leftHandTracker  = XR_NULL_HANDLE;
    XrHandTrackerEXT _rightHandTracker = XR_NULL_HANDLE;
    bool             _aimExtEnabled    = false;
    bool             _handTrackingEnabled = true;

    // Per-hand gesture state (edge detection)
    bool _prevPinchLeft  = false;
    bool _prevPinchRight = false;
    bool _prevGrabLeft   = false;
    bool _prevGrabRight  = false;
    // The pinch in progress began as, or became, a system or menu gesture.
    bool _systemPinchLeft  = false;
    bool _systemPinchRight = false;
    // The grab in progress began during, or became part of, a system gesture.
    bool _systemGrabLeft  = false;
    bool _systemGrabRight = false;
    // Palm menu pinch (XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) on either hand.
    bool _prevMenuGesture = false;

    bool               _captureHandJoints = false;
    VROHandJointsFrame _handJoints;

    // ── Pose hysteresis (B18) ─────────────────────────────────────────────────
    // OpenXR pose probes (`xrLocateSpace`, FB hand-aim) routinely report
    // invalid for one or two frames during normal use (occlusion, IMU
    // settling, controller-hand handoff). Without smoothing, the aim source
    // flips between controller and synthesized hand pose every other frame,
    // producing rapid hover ENTER/EXIT oscillation and missed clicks. We
    // cache each side+source's last known good pose and re-use it for up
    // to `kMaxStaleFrames` frames before declaring the source unavailable.
    struct PersistentAim {
        bool          haveCached    = false;
        VROVector3f   pos;
        VROQuaternion rot;
        VROVector3f   forward;
        int           framesStale   = 0;
    };
    static constexpr int kMaxStaleFrames = 5;
    PersistentAim _rightCtrlAim;
    PersistentAim _leftCtrlAim;
    PersistentAim _rightHandAim;
    PersistentAim _leftHandAim;

    /**
     * Apply hysteresis to a single source's pose. If `currentValid`, refreshes
     * the cache and returns true. Otherwise returns the cached pose for up to
     * `kMaxStaleFrames` frames so the aim doesn't flip to a different source
     * on a single bad probe. Returns false (and leaves out-params untouched)
     * once the cache has aged out.
     */
    static bool stickyPose(PersistentAim &state, bool currentValid,
                           VROVector3f &pos, VROQuaternion &rot,
                           VROVector3f &forward);

    // ── Private helpers ───────────────────────────────────────────────────────
    XrAction createAction(XrActionSet actionSet, XrActionType type,
                          const char *name, const char *localizedName);
    bool createActionSpaces(XrSession session);

    /**
     * Process hand-tracking joints: fire pinch/grab gesture events and emit
     * the per-hand aim pose via out-params. Hit-testing, processGazeEvent and
     * the laser update are dispatched in `onProcess` (once per source, for
     * both right and left independently). This method only collects state.
     *
     * `skipRight` / `skipLeft` are true when the matching controller already
     * produced a valid aim this frame — in that case we still run gesture
     * detection (pinch, grab) but do not collect the hand's aim pose.
     */
    void processHands(XrSpace baseSpace, XrTime time, const VROCamera &camera,
                      bool skipRight, bool skipLeft,
                      bool &rightAimValidOut,
                      VROVector3f &rightAimPosOut,
                      VROQuaternion &rightAimRotOut,
                      VROVector3f &rightAimForwardOut,
                      bool &leftAimValidOut,
                      VROVector3f &leftAimPosOut,
                      VROQuaternion &leftAimRotOut,
                      VROVector3f &leftAimForwardOut);

    /**
     * Push the aim ray for one source to the input presenter so it can render
     * (or hide) that source's laser line. Each source keeps its own polyline,
     * so left and right can be visible simultaneously.
     *
     * @param source   ViroOculus source ID (Controller for right, LeftController for left)
     * @param origin   World-space origin (ignored when !visible).
     * @param forward  Unit forward direction (ignored when !visible).
     *                 Hidden if magnitude < epsilon.
     * @param visible  False hides; true uses this source's `_hitResultsBySource`
     *                 entry as the endpoint, falling back to a fixed forward
     *                 distance when the source has no hit.
     */
    void updateLaserViz(int source, const VROVector3f &origin,
                        const VROVector3f &forward, bool visible);

public:
    /** Enable or disable hand tracking gesture processing. Thread-safe (atomic store). */
    void setHandTrackingEnabled(bool enabled) { _handTrackingEnabled = enabled; }
    bool isHandTrackingEnabled() const { return _handTrackingEnabled; }

    /*
     While on, each frame's located hand joints are copied into the frame
     getHandJoints() returns (both hands untracked otherwise). Set from the
     render thread, before onProcess.
     */
    void setCaptureHandJoints(bool capture) { _captureHandJoints = capture; }
    /* The joints onProcess located this frame. Render thread. */
    const VROHandJointsFrame &getHandJoints() const { return _handJoints; }

    /*
     The hand trackers and joint locator, shared with hand occlusion so the
     hands are not tracked twice. Null until initHandTracking() succeeds.
     0 = left, 1 = right.
     */
    XrHandTrackerEXT getHandTracker(int hand) const {
        return hand == 0 ? _leftHandTracker : _rightHandTracker;
    }
    PFN_xrLocateHandJointsEXT getLocateHandJointsFn() const { return _pfnLocateHandJoints; }
};

#endif  // ANDROID_VROINPUTCONTROLLEROPENXR_H
