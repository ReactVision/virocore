// VROInputControllerOpenXR.cpp
// ViroRenderer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#include "VROInputControllerOpenXR.h"
#include <android/log.h>
#include <cmath>
#include "VROLog.h"
#include "VROInputPresenterOpenXR.h"
#include "VRONode.h"
#include "VROPortal.h"
#include "VROScene.h"
#include "VROVector3f.h"
#include "VROCamera.h"
#include "VROInputType.h"

#undef  LOG_TAG
#define LOG_TAG "VROInputOpenXR"
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR,   LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN,    LOG_TAG, __VA_ARGS__)
#define ALOGV(...) __android_log_print(ANDROID_LOG_VERBOSE, LOG_TAG, __VA_ARGS__)

static constexpr float kTriggerThreshold   = 0.5f;
static constexpr float kGripThreshold      = 0.5f;
static constexpr float kThumbstickDeadZone = 0.15f;

// ──────────────────────────────────────────────────────────────────────────────
// Helpers
// ──────────────────────────────────────────────────────────────────────────────

static VROVector3f xrVec3ToVRO(XrVector3f v) {
    return VROVector3f(v.x, v.y, v.z);
}

static VROQuaternion xrQuatToVRO(XrQuaternionf q) {
    return VROQuaternion(q.x, q.y, q.z, q.w);
}

static VROMatrix4f xrPoseToMatrix(const XrPosef &pose) {
    VROQuaternion q(pose.orientation.x, pose.orientation.y,
                    pose.orientation.z, pose.orientation.w);
    VROMatrix4f rot = q.getMatrix();
    rot[12] = pose.position.x;
    rot[13] = pose.position.y;
    rot[14] = pose.position.z;
    return rot;
}

// Derive the aim-forward direction (-Z column of the pose rotation matrix).
// OpenXR right-handed: -Z is the "look" direction.
static VROVector3f xrAimForward(const XrPosef &pose) {
    VROMatrix4f m = xrPoseToMatrix(pose);
    VROVector3f fwd(-m[8], -m[9], -m[10]);
    fwd.normalize();
    return fwd;
}

// ──────────────────────────────────────────────────────────────────────────────
// Lifecycle
// ──────────────────────────────────────────────────────────────────────────────

VROInputControllerOpenXR::~VROInputControllerOpenXR() {
    destroySpaces();
    destroyActionSet();
}

void VROInputControllerOpenXR::destroyActionSet() {
    if (_actionSet != XR_NULL_HANDLE) {
        xrDestroyActionSet(_actionSet);
        _actionSet = XR_NULL_HANDLE;
    }
}

bool VROInputControllerOpenXR::createActionSet(XrInstance instance, XrSession session,
                                               bool eyeGazeSupported) {
    _eyeGazeEnabled = eyeGazeSupported;

    // ── 1. Create action set ──────────────────────────────────────────────────
    XrActionSetCreateInfo asInfo = { XR_TYPE_ACTION_SET_CREATE_INFO };
    strncpy(asInfo.actionSetName,          "viro_gameplay", XR_MAX_ACTION_SET_NAME_SIZE);
    strncpy(asInfo.localizedActionSetName, "Viro Gameplay", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE);
    asInfo.priority = 0;

    XrResult result = xrCreateActionSet(instance, &asInfo, &_actionSet);
    if (!XR_SUCCEEDED(result)) {
        ALOGE("xrCreateActionSet failed: %d", result);
        return false;
    }

    // ── 2. Declare all actions ────────────────────────────────────────────────
    _leftAimPoseAction  = createAction(_actionSet, XR_ACTION_TYPE_POSE_INPUT,
                                       "left_aim",  "Left Aim Pose");
    _rightAimPoseAction = createAction(_actionSet, XR_ACTION_TYPE_POSE_INPUT,
                                       "right_aim", "Right Aim Pose");

    _leftTriggerAction  = createAction(_actionSet, XR_ACTION_TYPE_FLOAT_INPUT,
                                       "left_trigger",  "Left Trigger");
    _rightTriggerAction = createAction(_actionSet, XR_ACTION_TYPE_FLOAT_INPUT,
                                       "right_trigger", "Right Trigger");

    _leftGripAction  = createAction(_actionSet, XR_ACTION_TYPE_FLOAT_INPUT,
                                    "left_grip",  "Left Grip");
    _rightGripAction = createAction(_actionSet, XR_ACTION_TYPE_FLOAT_INPUT,
                                    "right_grip", "Right Grip");

    _aButtonAction = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                                  "a_button", "A Button");
    _bButtonAction = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                                  "b_button", "B Button");
    _xButtonAction = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                                  "x_button", "X Button");
    _yButtonAction = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                                  "y_button", "Y Button");
    _menuAction    = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                                  "menu",     "Menu");

    _leftThumbstickAction  = createAction(_actionSet, XR_ACTION_TYPE_VECTOR2F_INPUT,
                                          "left_thumbstick",  "Left Thumbstick");
    _rightThumbstickAction = createAction(_actionSet, XR_ACTION_TYPE_VECTOR2F_INPUT,
                                          "right_thumbstick", "Right Thumbstick");

    _leftVibrateAction  = createAction(_actionSet, XR_ACTION_TYPE_VIBRATION_OUTPUT,
                                       "vibrate_left",  "Vibrate Left");
    _rightVibrateAction = createAction(_actionSet, XR_ACTION_TYPE_VIBRATION_OUTPUT,
                                       "vibrate_right", "Vibrate Right");

    // Eye gaze pose (only when the device reports eye-tracking support).
    if (_eyeGazeEnabled) {
        _eyeGazePoseAction = createAction(_actionSet, XR_ACTION_TYPE_POSE_INPUT,
                                          "eye_gaze", "Eye Gaze Pose");
        if (!_eyeGazePoseAction) {
            ALOGW("Eye gaze pose action failed to create; disabling eye gaze");
            _eyeGazeEnabled = false;
        }
    }

    if (!_leftAimPoseAction  || !_rightAimPoseAction ||
        !_leftTriggerAction  || !_rightTriggerAction ||
        !_leftGripAction     || !_rightGripAction    ||
        !_aButtonAction      || !_bButtonAction      ||
        !_xButtonAction      || !_yButtonAction      || !_menuAction ||
        !_leftThumbstickAction || !_rightThumbstickAction ||
        !_leftVibrateAction  || !_rightVibrateAction) {
        ALOGE("One or more OpenXR actions failed to create");
        return false;
    }

    // ── 3. Suggest interaction profile bindings ───────────────────────────────
    // Covers Touch controllers (Quest 2) and Touch Plus (Quest 3 default).
    XrPath touchProfile;
    xrStringToPath(instance, "/interaction_profiles/oculus/touch_controller", &touchProfile);

    auto makePath = [&](const char *str) -> XrPath {
        XrPath p;
        xrStringToPath(instance, str, &p);
        return p;
    };

    const XrActionSuggestedBinding bindings[] = {
        { _leftAimPoseAction,     makePath("/user/hand/left/input/aim/pose")       },
        { _rightAimPoseAction,    makePath("/user/hand/right/input/aim/pose")      },
        { _leftTriggerAction,     makePath("/user/hand/left/input/trigger/value")  },
        { _rightTriggerAction,    makePath("/user/hand/right/input/trigger/value") },
        { _leftGripAction,        makePath("/user/hand/left/input/squeeze/value")  },
        { _rightGripAction,       makePath("/user/hand/right/input/squeeze/value") },
        { _aButtonAction,         makePath("/user/hand/right/input/a/click")       },
        { _bButtonAction,         makePath("/user/hand/right/input/b/click")       },
        { _xButtonAction,         makePath("/user/hand/left/input/x/click")        },
        { _yButtonAction,         makePath("/user/hand/left/input/y/click")        },
        { _menuAction,            makePath("/user/hand/left/input/menu/click")     },
        { _leftThumbstickAction,  makePath("/user/hand/left/input/thumbstick")     },
        { _rightThumbstickAction, makePath("/user/hand/right/input/thumbstick")    },
        { _leftVibrateAction,     makePath("/user/hand/left/output/haptic")        },
        { _rightVibrateAction,    makePath("/user/hand/right/output/haptic")       },
    };

    XrInteractionProfileSuggestedBinding suggestion = {
        XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING
    };
    suggestion.interactionProfile     = touchProfile;
    suggestion.suggestedBindings      = bindings;
    suggestion.countSuggestedBindings = (uint32_t)(sizeof(bindings) / sizeof(bindings[0]));

    // A runtime refuses a profile it does not know (XR_ERROR_PATH_UNSUPPORTED), and
    // Android XR does not know Meta's Touch profile. That must not end the set-up:
    // the generic profile below is suggested too, and only when neither is accepted
    // is there nothing to bind.
    result = xrSuggestInteractionProfileBindings(instance, &suggestion);
    const bool touchAccepted = XR_SUCCEEDED(result);
    if (!touchAccepted) {
        ALOGW("Touch controller bindings not accepted: %d", result);
    }

    // Khronos simple controller: one select and one menu button plus grip and aim
    // poses, supported by every runtime. A boolean binding on a float action reads
    // as 0 or 1, so select drives the trigger and the grip pose is not needed.
    XrPath simpleProfile;
    xrStringToPath(instance, "/interaction_profiles/khr/simple_controller", &simpleProfile);
    const XrActionSuggestedBinding simpleBindings[] = {
        { _leftAimPoseAction,  makePath("/user/hand/left/input/aim/pose")    },
        { _rightAimPoseAction, makePath("/user/hand/right/input/aim/pose")   },
        { _leftTriggerAction,  makePath("/user/hand/left/input/select/click")  },
        { _rightTriggerAction, makePath("/user/hand/right/input/select/click") },
        { _menuAction,         makePath("/user/hand/left/input/menu/click")  },
        { _leftVibrateAction,  makePath("/user/hand/left/output/haptic")     },
        { _rightVibrateAction, makePath("/user/hand/right/output/haptic")    },
    };
    XrInteractionProfileSuggestedBinding simpleSuggestion = {
        XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING
    };
    simpleSuggestion.interactionProfile     = simpleProfile;
    simpleSuggestion.suggestedBindings      = simpleBindings;
    simpleSuggestion.countSuggestedBindings =
        (uint32_t)(sizeof(simpleBindings) / sizeof(simpleBindings[0]));
    XrResult simpleResult = xrSuggestInteractionProfileBindings(instance, &simpleSuggestion);
    if (XR_FAILED(simpleResult)) {
        ALOGW("Simple controller bindings not accepted: %d", simpleResult);
    }

    if (!touchAccepted && XR_FAILED(simpleResult)) {
        ALOGE("xrSuggestInteractionProfileBindings failed for every profile");
        return false;
    }

    // Eye gaze lives under its own interaction profile, so suggest it separately.
    // A failure here only disables eye gaze — it must not fail the whole set-up.
    if (_eyeGazeEnabled && _eyeGazePoseAction != XR_NULL_HANDLE) {
        XrPath eyeGazeProfile;
        xrStringToPath(instance, "/interaction_profiles/ext/eye_gaze_interaction", &eyeGazeProfile);

        const XrActionSuggestedBinding eyeBindings[] = {
            { _eyeGazePoseAction, makePath("/user/eyes_ext/input/gaze_ext/pose") },
        };
        XrInteractionProfileSuggestedBinding eyeSuggestion = {
            XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING
        };
        eyeSuggestion.interactionProfile     = eyeGazeProfile;
        eyeSuggestion.suggestedBindings      = eyeBindings;
        eyeSuggestion.countSuggestedBindings = 1;

        XrResult eyeResult = xrSuggestInteractionProfileBindings(instance, &eyeSuggestion);
        if (!XR_SUCCEEDED(eyeResult)) {
            ALOGW("Eye gaze suggested bindings failed: %d; disabling eye gaze", eyeResult);
            _eyeGazeEnabled = false;
        }
    }

    // ── 4. Attach action set to session ───────────────────────────────────────
    XrSessionActionSetsAttachInfo attachInfo = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
    attachInfo.actionSets      = &_actionSet;
    attachInfo.countActionSets = 1;

    result = xrAttachSessionActionSets(session, &attachInfo);
    if (!XR_SUCCEEDED(result)) {
        ALOGE("xrAttachSessionActionSets failed: %d", result);
        return false;
    }

    // ── 5. Create action spaces for aim poses ─────────────────────────────────
    if (!createActionSpaces(session)) {
        return false;
    }

    ALOGV("OpenXR action set created and attached (M2 — full dual-controller)");
    return true;
}

void VROInputControllerOpenXR::destroySpaces() {
    if (_leftSpace    != XR_NULL_HANDLE) { xrDestroySpace(_leftSpace);    _leftSpace    = XR_NULL_HANDLE; }
    if (_rightSpace   != XR_NULL_HANDLE) { xrDestroySpace(_rightSpace);   _rightSpace   = XR_NULL_HANDLE; }
    if (_eyeGazeSpace != XR_NULL_HANDLE) { xrDestroySpace(_eyeGazeSpace); _eyeGazeSpace = XR_NULL_HANDLE; }
}

bool VROInputControllerOpenXR::createActionSpaces(XrSession session) {
    XrActionSpaceCreateInfo spaceInfo = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
    spaceInfo.poseInActionSpace = { {0, 0, 0, 1}, {0, 0, 0} };  // identity

    spaceInfo.action = _leftAimPoseAction;
    XrResult r = xrCreateActionSpace(session, &spaceInfo, &_leftSpace);
    if (!XR_SUCCEEDED(r)) { ALOGE("xrCreateActionSpace left failed: %d", r); return false; }

    spaceInfo.action = _rightAimPoseAction;
    r = xrCreateActionSpace(session, &spaceInfo, &_rightSpace);
    if (!XR_SUCCEEDED(r)) { ALOGE("xrCreateActionSpace right failed: %d", r); return false; }

    if (_eyeGazeEnabled && _eyeGazePoseAction != XR_NULL_HANDLE) {
        spaceInfo.action = _eyeGazePoseAction;
        XrResult re = xrCreateActionSpace(session, &spaceInfo, &_eyeGazeSpace);
        if (!XR_SUCCEEDED(re)) {
            // Non-fatal: just disable eye gaze, keep controllers/hands working.
            ALOGW("xrCreateActionSpace eye gaze failed: %d; disabling eye gaze", re);
            _eyeGazeSpace   = XR_NULL_HANDLE;
            _eyeGazeEnabled = false;
        }
    }

    return true;
}

XrAction VROInputControllerOpenXR::createAction(XrActionSet actionSet,
                                                  XrActionType type,
                                                  const char *name,
                                                  const char *localizedName) {
    XrActionCreateInfo info = { XR_TYPE_ACTION_CREATE_INFO };
    info.actionType = type;
    strncpy(info.actionName,          name,          XR_MAX_ACTION_NAME_SIZE);
    strncpy(info.localizedActionName, localizedName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE);
    info.countSubactionPaths = 0;

    XrAction action = XR_NULL_HANDLE;
    XrResult r = xrCreateAction(actionSet, &info, &action);
    if (!XR_SUCCEEDED(r)) {
        ALOGE("xrCreateAction '%s' failed: %d", name, r);
        return XR_NULL_HANDLE;
    }
    return action;
}

// ──────────────────────────────────────────────────────────────────────────────
// Per-frame processing
// ──────────────────────────────────────────────────────────────────────────────

void VROInputControllerOpenXR::onProcess(XrSession session, XrSpace baseSpace,
                                          XrTime time, const VROCamera &camera) {
    // ── Sync active action set ────────────────────────────────────────────────
    XrActiveActionSet activeSet = { _actionSet, XR_NULL_PATH };
    XrActionsSyncInfo syncInfo  = { XR_TYPE_ACTIONS_SYNC_INFO };
    syncInfo.activeActionSets      = &activeSet;
    syncInfo.countActiveActionSets = 1;
    xrSyncActions(session, &syncInfo);

    // ── Capture poses for both hands (no dispatch yet) ───────────────────────
    // Each hand can be supplied by either a held controller or by tracked
    // hand joints. We probe controllers first, and the hand-tracking step
    // below fills in any side that didn't get a controller pose. All
    // hit-test / processGazeEvent / laser-viz dispatches happen in a single
    // pass at end-of-frame, once per source — preventing the dual-dispatch
    // hover oscillation that the previous single-aim implementation hit.
    bool          rightValid   = false;
    VROVector3f   rightPos;
    VROQuaternion rightRot;
    VROVector3f   rightForward;
    if (_rightSpace != XR_NULL_HANDLE) {
        XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
        XrResult r = xrLocateSpace(_rightSpace, baseSpace, time, &loc);
        if (XR_SUCCEEDED(r) &&
            (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            rightPos     = xrVec3ToVRO(loc.pose.position);
            rightRot     = xrQuatToVRO(loc.pose.orientation);
            rightForward = xrAimForward(loc.pose);
            rightValid   = true;
        }
    }

    bool          leftValid   = false;
    VROVector3f   leftPos;
    VROQuaternion leftRot;
    VROVector3f   leftForward;
    if (_leftSpace != XR_NULL_HANDLE) {
        XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
        XrResult r = xrLocateSpace(_leftSpace, baseSpace, time, &loc);
        if (XR_SUCCEEDED(r) &&
            (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            leftPos     = xrVec3ToVRO(loc.pose.position);
            leftRot     = xrQuatToVRO(loc.pose.orientation);
            leftForward = xrAimForward(loc.pose);
            leftValid   = true;
        }
    }

    // Apply per-source hysteresis (B18) so a single bad probe doesn't flip
    // the aim source over to hand tracking and back, which previously caused
    // hover ENTER/EXIT oscillation.
    rightValid = stickyPose(_rightCtrlAim, rightValid, rightPos, rightRot, rightForward);
    leftValid  = stickyPose(_leftCtrlAim,  leftValid,  leftPos,  leftRot,  leftForward);

    // ── Right trigger ─────────────────────────────────────────────────────────
    {
        XrActionStateFloat state   = { XR_TYPE_ACTION_STATE_FLOAT };
        XrActionStateGetInfo info  = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _rightTriggerAction;
        xrGetActionStateFloat(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState >= kTriggerThreshold);
            updatePress(ViroOculus::Controller, _prevTriggerRight, _prevPinchRight, pressed);
        } else if (_prevTriggerRight) {
            // The action went inactive while held (controller set down or
            // switched off, profile handed to hand tracking): release it, or
            // a drag this press started would stay open and keep that hand's
            // ray frozen until the controller came back.
            updatePress(ViroOculus::Controller, _prevTriggerRight, _prevPinchRight, false);
        }
    }

    // ── Left trigger ──────────────────────────────────────────────────────────
    {
        XrActionStateFloat state   = { XR_TYPE_ACTION_STATE_FLOAT };
        XrActionStateGetInfo info  = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _leftTriggerAction;
        xrGetActionStateFloat(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState >= kTriggerThreshold);
            updatePress(ViroOculus::LeftController, _prevTriggerLeft, _prevPinchLeft, pressed);
        } else if (_prevTriggerLeft) {
            // Inactive while held: release (see right trigger).
            updatePress(ViroOculus::LeftController, _prevTriggerLeft, _prevPinchLeft, false);
        }
    }

    // ── Right grip ────────────────────────────────────────────────────────────
    {
        XrActionStateFloat state   = { XR_TYPE_ACTION_STATE_FLOAT };
        XrActionStateGetInfo info  = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _rightGripAction;
        xrGetActionStateFloat(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState >= kGripThreshold);
            updatePress(ViroOculus::RightGrip, _prevGripRight, _prevGrabRight, pressed);
        } else if (_prevGripRight) {
            // Inactive while held: release (see right trigger).
            updatePress(ViroOculus::RightGrip, _prevGripRight, _prevGrabRight, false);
        }
    }

    // ── Left grip ─────────────────────────────────────────────────────────────
    {
        XrActionStateFloat state   = { XR_TYPE_ACTION_STATE_FLOAT };
        XrActionStateGetInfo info  = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _leftGripAction;
        xrGetActionStateFloat(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState >= kGripThreshold);
            updatePress(ViroOculus::LeftGrip, _prevGripLeft, _prevGrabLeft, pressed);
        } else if (_prevGripLeft) {
            // Inactive while held: release (see right trigger).
            updatePress(ViroOculus::LeftGrip, _prevGripLeft, _prevGrabLeft, false);
        }
    }

    // ── A button (right hand) ─────────────────────────────────────────────────
    {
        XrActionStateBoolean state  = { XR_TYPE_ACTION_STATE_BOOLEAN };
        XrActionStateGetInfo info   = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _aButtonAction;
        xrGetActionStateBoolean(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState == XR_TRUE);
            if (pressed && !_prevAButton)
                queueButtonEvent(ViroOculus::AButton, VROEventDelegate::ClickState::ClickDown);
            else if (!pressed && _prevAButton)
                queueButtonEvent(ViroOculus::AButton, VROEventDelegate::ClickState::ClickUp);
            _prevAButton = pressed;
        }
    }

    // ── B button (right hand → BackButton) ───────────────────────────────────
    {
        XrActionStateBoolean state  = { XR_TYPE_ACTION_STATE_BOOLEAN };
        XrActionStateGetInfo info   = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _bButtonAction;
        xrGetActionStateBoolean(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState == XR_TRUE);
            if (pressed && !_prevBButton) {
                queueButtonEvent(ViroOculus::BackButton, VROEventDelegate::ClickState::ClickDown);
                if (_backButtonCallback && !_prevYButton) _backButtonCallback();
            } else if (!pressed && _prevBButton) {
                queueButtonEvent(ViroOculus::BackButton, VROEventDelegate::ClickState::ClickUp);
            }
            _prevBButton = pressed;
        }
    }

    // ── X button (left hand) ─────────────────────────────────────────────────
    {
        XrActionStateBoolean state  = { XR_TYPE_ACTION_STATE_BOOLEAN };
        XrActionStateGetInfo info   = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _xButtonAction;
        xrGetActionStateBoolean(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState == XR_TRUE);
            if (pressed && !_prevXButton)
                queueButtonEvent(ViroOculus::XButton, VROEventDelegate::ClickState::ClickDown);
            else if (!pressed && _prevXButton)
                queueButtonEvent(ViroOculus::XButton, VROEventDelegate::ClickState::ClickUp);
            _prevXButton = pressed;
        }
    }

    // ── Y button (left hand, also back) ──────────────────────────────────────
    // Meta's platform treats Y as a back button, as it does B. Pressing both
    // at once sends one back, not two.
    {
        XrActionStateBoolean state  = { XR_TYPE_ACTION_STATE_BOOLEAN };
        XrActionStateGetInfo info   = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _yButtonAction;
        xrGetActionStateBoolean(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState == XR_TRUE);
            if (pressed && !_prevYButton) {
                queueButtonEvent(ViroOculus::YButton, VROEventDelegate::ClickState::ClickDown);
                if (_backButtonCallback && !_prevBButton) _backButtonCallback();
            } else if (!pressed && _prevYButton)
                queueButtonEvent(ViroOculus::YButton, VROEventDelegate::ClickState::ClickUp);
            _prevYButton = pressed;
        }
    }

    // ── Menu button (left hand → MenuButton) ─────────────────────────────────
    {
        XrActionStateBoolean state  = { XR_TYPE_ACTION_STATE_BOOLEAN };
        XrActionStateGetInfo info   = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _menuAction;
        xrGetActionStateBoolean(session, &info, &state);
        if (state.isActive) {
            bool pressed = (state.currentState == XR_TRUE);
            if (pressed && !_prevMenuButton)
                queueButtonEvent(ViroOculus::MenuButton, VROEventDelegate::ClickState::ClickDown);
            else if (!pressed && _prevMenuButton)
                queueButtonEvent(ViroOculus::MenuButton, VROEventDelegate::ClickState::ClickUp);
            _prevMenuButton = pressed;
        }
    }

    // ── Right thumbstick → scroll events ─────────────────────────────────────
    {
        XrActionStateVector2f state  = { XR_TYPE_ACTION_STATE_VECTOR2F };
        XrActionStateGetInfo  info   = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _rightThumbstickAction;
        xrGetActionStateVector2f(session, &info, &state);
        if (state.isActive) {
            float x = state.currentState.x;
            float y = state.currentState.y;
            if (sqrtf(x * x + y * y) > kThumbstickDeadZone) {
                VROInputControllerBase::onScroll(ViroOculus::RightThumbstick, x, y);
            }
        }
    }

    // ── Left thumbstick → scroll events ──────────────────────────────────────
    {
        XrActionStateVector2f state  = { XR_TYPE_ACTION_STATE_VECTOR2F };
        XrActionStateGetInfo  info   = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = _leftThumbstickAction;
        xrGetActionStateVector2f(session, &info, &state);
        if (state.isActive) {
            float x = state.currentState.x;
            float y = state.currentState.y;
            if (sqrtf(x * x + y * y) > kThumbstickDeadZone) {
                VROInputControllerBase::onScroll(ViroOculus::LeftThumbstick, x, y);
            }
        }
    }

    // ── Hand tracking — gestures + fill missing-side aim from joints ────────
    bool          rightHandValid = false;
    VROVector3f   rightHandPos;
    VROQuaternion rightHandRot;
    VROVector3f   rightHandForward;
    bool          leftHandValid  = false;
    VROVector3f   leftHandPos;
    VROQuaternion leftHandRot;
    VROVector3f   leftHandForward;
    processHands(baseSpace, time, camera,
                 /*skipRight=*/rightValid, /*skipLeft=*/leftValid,
                 rightHandValid, rightHandPos, rightHandRot, rightHandForward,
                 leftHandValid,  leftHandPos,  leftHandRot,  leftHandForward);

    // Hysteresis on hand-tracking poses too — they flicker more than
    // controllers (joint visibility depends on hand orientation).
    rightHandValid = stickyPose(_rightHandAim, rightHandValid,
                                rightHandPos, rightHandRot, rightHandForward);
    leftHandValid  = stickyPose(_leftHandAim,  leftHandValid,
                                leftHandPos,  leftHandRot,  leftHandForward);

    // Fill in any side that controller didn't provide, from hand tracking.
    if (!rightValid && rightHandValid) {
        rightPos     = rightHandPos;
        rightRot     = rightHandRot;
        rightForward = rightHandForward;
        rightValid   = true;
    }
    if (!leftValid && leftHandValid) {
        leftPos     = leftHandPos;
        leftRot     = leftHandRot;
        leftForward = leftHandForward;
        leftValid   = true;
    }

    // ── Per-source dispatch — both hands handled independently ──────────────
    // Each side calls the source-aware updateHitNode so its hit/hover/click
    // state is tracked separately in VROInputControllerBase. Button edges
    // polled earlier this frame are flushed after this, so they resolve
    // against these hits rather than the previous frame's.
    auto dispatchSide = [this, &camera](
        bool valid, int source,
        const VROVector3f &pos, const VROQuaternion &rot, const VROVector3f &fwd) {
        if (valid) {
            VROInputControllerBase::updateHitNode(source, camera, pos, fwd);
            VROInputControllerBase::onMove(source, pos, rot, fwd);
            VROInputControllerBase::processGazeEvent(source);
            updateLaserViz(source, pos, fwd, /*visible=*/true);
        } else {
            updateLaserViz(source, {}, {}, /*visible=*/false);
        }
    };
    dispatchSide(rightValid, ViroOculus::Controller,     rightPos, rightRot, rightForward);
    dispatchSide(leftValid,  ViroOculus::LeftController, leftPos,  leftRot,  leftForward);

    // ── Gaze — additive onHover source ──────────────────────────────────────
    // Feed a gaze pose through the same hit-test/onHover path as the controllers,
    // under its own source id. No laser line is drawn (a gaze ray shouldn't render
    // a beam); the reticle still follows via processGazeEvent.
    //
    // Eye gaze where the headset tracks eyes, head pose where it does not. Only the
    // Quest Pro reports supportsEyeGazeInteraction, so before the fallback On Gaze
    // was inert on every Quest actually being sold: an author who bound a gaze
    // trigger and tested it on a Quest 3 saw nothing happen, and no error either.
    // Head pose is the coarser signal, but it is the one every headset has, and it
    // is what "look at the object" means to the person wearing it. It is also what
    // the Cardboard and Daydream controllers in this renderer have always done.
    bool eyeGazeLocated = false;
    if (_eyeGazeEnabled && _eyeGazeSpace != XR_NULL_HANDLE) {
        XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
        XrResult r = xrLocateSpace(_eyeGazeSpace, baseSpace, time, &loc);
        if (XR_SUCCEEDED(r) &&
            (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            VROVector3f   gazePos     = xrVec3ToVRO(loc.pose.position);
            VROQuaternion gazeRot     = xrQuatToVRO(loc.pose.orientation);
            VROVector3f   gazeForward = xrAimForward(loc.pose);
            VROInputControllerBase::updateHitNode(ViroOculus::EyeGaze, camera, gazePos, gazeForward);
            VROInputControllerBase::onMove(ViroOculus::EyeGaze, gazePos, gazeRot, gazeForward);
            VROInputControllerBase::processGazeEvent(ViroOculus::EyeGaze);
            eyeGazeLocated = true;
        }
    }
    if (!eyeGazeLocated) {
        // Head pose, when there is no eye tracker or it lost the eyes this frame.
        // The camera holds this frame's HMD pose, already in the reference space
        // the controller rays above were located in.
        //
        // Hover and the reticle only. The hit is kept under EyeGaze alone rather
        // than mirrored into the shared slot, and onMove is not called: this runs
        // on every frame of every scene, and either would hand fuse, pinch, rotate
        // and drag to wherever the head points instead of the controller in use.
        VROInputControllerBase::updateHitNode(ViroOculus::EyeGaze, camera,
                                              camera.getPosition(), camera.getForward(),
                                              /*mirrorToLegacy=*/false);
        VROInputControllerBase::processGazeEvent(ViroOculus::EyeGaze);
    }

    for (const auto &edge : _pendingButtons) {
        pinput("OpenXR button edge source=%d state=%d (%zu controller delegates)",
               edge.first, (int) edge.second, _delegates.size());
        if (edge.first == ViroOculus::MenuButton) {
            notifyMenuButton(edge.second);
        } else {
            VROInputControllerBase::onButtonEvent(edge.first, edge.second);
        }

        // A short pulse on press, so a click reads as having landed. It follows the
        // press being detected, not its delivery: the pulse says nothing about
        // whether any handler heard the click. The left and
        // right vibration output actions have been bound since this controller was
        // written but had no caller anywhere, which is why every click, drag and
        // collision in a Quest scene was silent.
        //
        // Only on the ClickDown edge: buzzing on release would read as a second
        // press. B and Y are excluded: both run the back callback, which can finish
        // the VR activity, so the pulse would be cut off or land after the scene
        // is gone.
        if (edge.second == VROEventDelegate::ClickState::ClickDown &&
            edge.first != ViroOculus::BackButton && edge.first != ViroOculus::YButton) {
            const bool leftHand = rayForSource(edge.first) == ViroOculus::LeftController;
            triggerHaptic(session, leftHand ? 0 : 1);
        }
    }
    _pendingButtons.clear();

    // Per-frame camera transform for onCameraTransformUpdate, as the other
    // input controllers do. Runs after prepareFrame(), so `camera` is current.
    notifyCameraTransform(camera);
}

// ──────────────────────────────────────────────────────────────────────────────
// Haptic feedback
// ──────────────────────────────────────────────────────────────────────────────

void VROInputControllerOpenXR::triggerHaptic(XrSession session, int hand,
                                               float amplitude, float durationSec) {
    XrAction vibrateAction = (hand == 0) ? _leftVibrateAction : _rightVibrateAction;
    if (vibrateAction == XR_NULL_HANDLE) return;

    XrHapticVibration vibration = { XR_TYPE_HAPTIC_VIBRATION };
    vibration.amplitude  = amplitude;
    vibration.duration   = (XrDuration)(durationSec * 1e9f);  // seconds → nanoseconds
    vibration.frequency  = XR_FREQUENCY_UNSPECIFIED;

    XrHapticActionInfo info = { XR_TYPE_HAPTIC_ACTION_INFO };
    info.action = vibrateAction;
    xrApplyHapticFeedback(session, &info, (const XrHapticBaseHeader *)&vibration);
}

// ──────────────────────────────────────────────────────────────────────────────
// Hand tracking  (XR_EXT_hand_tracking + XR_FB_hand_tracking_aim)
// ──────────────────────────────────────────────────────────────────────────────

bool VROInputControllerOpenXR::initHandTracking(XrInstance instance, XrSession session,
                                                 bool aimExtAvail) {
    auto loadFn = [&](const char *name, void **fn) -> bool {
        XrResult r = xrGetInstanceProcAddr(instance, name, (PFN_xrVoidFunction *)fn);
        return XR_SUCCEEDED(r) && (*fn != nullptr);
    };

    if (!loadFn("xrCreateHandTrackerEXT",  (void **)&_pfnCreateHandTracker)  ||
        !loadFn("xrDestroyHandTrackerEXT", (void **)&_pfnDestroyHandTracker) ||
        !loadFn("xrLocateHandJointsEXT",   (void **)&_pfnLocateHandJoints)) {
        ALOGW("XR_EXT_hand_tracking functions not found — hand tracking disabled");
        return false;
    }

    XrHandTrackerCreateInfoEXT info = { XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT };
    info.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;

    info.hand = XR_HAND_LEFT_EXT;
    XrResult r = _pfnCreateHandTracker(session, &info, &_leftHandTracker);
    if (XR_FAILED(r)) {
        ALOGE("xrCreateHandTrackerEXT (left) failed: %d", r);
        return false;
    }

    info.hand = XR_HAND_RIGHT_EXT;
    r = _pfnCreateHandTracker(session, &info, &_rightHandTracker);
    if (XR_FAILED(r)) {
        ALOGE("xrCreateHandTrackerEXT (right) failed: %d", r);
        _pfnDestroyHandTracker(_leftHandTracker);
        _leftHandTracker = XR_NULL_HANDLE;
        return false;
    }

    _aimExtEnabled = aimExtAvail;
    ALOGV("Hand trackers created (aim ext: %s)", _aimExtEnabled ? "yes" : "no");
    return true;
}

void VROInputControllerOpenXR::destroyHandTrackers() {
    if (_pfnDestroyHandTracker) {
        if (_leftHandTracker  != XR_NULL_HANDLE) {
            _pfnDestroyHandTracker(_leftHandTracker);
            _leftHandTracker = XR_NULL_HANDLE;
        }
        if (_rightHandTracker != XR_NULL_HANDLE) {
            _pfnDestroyHandTracker(_rightHandTracker);
            _rightHandTracker = XR_NULL_HANDLE;
        }
    }
}

void VROInputControllerOpenXR::processHands(XrSpace baseSpace, XrTime time,
                                              const VROCamera &camera,
                                              bool skipRight, bool skipLeft,
                                              bool &rightAimValidOut,
                                              VROVector3f &rightAimPosOut,
                                              VROQuaternion &rightAimRotOut,
                                              VROVector3f &rightAimForwardOut,
                                              bool &leftAimValidOut,
                                              VROVector3f &leftAimPosOut,
                                              VROQuaternion &leftAimRotOut,
                                              VROVector3f &leftAimForwardOut) {
    rightAimValidOut = false;
    leftAimValidOut  = false;

    // The palm menu pinch (XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB) is the
    // hands-only Menu button, so it is reported as MenuButton too. The runtime
    // sets the bit on the non-dominant hand, which is the right one for a
    // left-handed wearer; the dominant hand's palm pinch is the system gesture
    // and never reaches the app. If the hand stops being located (tracking
    // lost, hand tracking disabled) while the gesture is held, the ClickUp is
    // still sent so the next gesture sees a rising edge.
    auto updateMenuGesture = [this](bool pressed) {
        if (pressed && !_prevMenuGesture)
            queueButtonEvent(ViroOculus::MenuButton, VROEventDelegate::ClickState::ClickDown);
        else if (!pressed && _prevMenuGesture)
            queueButtonEvent(ViroOculus::MenuButton, VROEventDelegate::ClickState::ClickUp);
        _prevMenuGesture = pressed;
    };

    // A hand that stops being located mid-pinch or mid-grab is released too, as
    // a trigger is when its action goes inactive, or a drag it started would
    // stay open.
    auto releaseHand = [this](int hand) {
        if (hand == 0) {
            updatePress(ViroOculus::LeftController, _prevPinchLeft, _prevTriggerLeft, false);
            updatePress(ViroOculus::LeftGrip,       _prevGrabLeft,  _prevGripLeft,    false);
        } else {
            updatePress(ViroOculus::Controller, _prevPinchRight, _prevTriggerRight, false);
            updatePress(ViroOculus::RightGrip,  _prevGrabRight,  _prevGripRight,    false);
        }
    };

    _handJoints.clear();

    if (!_pfnLocateHandJoints || !_handTrackingEnabled) {
        releaseHand(0);
        releaseHand(1);
        updateMenuGesture(false);
        return;
    }

    bool menuGesture = false;
    for (int hand = 0; hand < 2; ++hand) {
        XrHandTrackerEXT tracker = (hand == 0) ? _leftHandTracker : _rightHandTracker;
        if (tracker == XR_NULL_HANDLE) continue;

        // ── Locate all 26 joints ──────────────────────────────────────────────
        XrHandJointLocationEXT jointLocs[XR_HAND_JOINT_COUNT_EXT];
        memset(jointLocs, 0, sizeof(jointLocs));

        XrHandJointLocationsEXT locations = { XR_TYPE_HAND_JOINT_LOCATIONS_EXT };
        locations.jointCount     = XR_HAND_JOINT_COUNT_EXT;
        locations.jointLocations = jointLocs;

        // Optionally chain FB aim state for pinch strength + aim pose
        XrHandTrackingAimStateFB aimState = { XR_TYPE_HAND_TRACKING_AIM_STATE_FB };
        if (_aimExtEnabled) {
            locations.next = &aimState;
        }

        XrHandJointsLocateInfoEXT locateInfo = { XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT };
        locateInfo.baseSpace = baseSpace;
        locateInfo.time      = time;

        XrResult r = _pfnLocateHandJoints(tracker, &locateInfo, &locations);
        if (!XR_SUCCEEDED(r) || !locations.isActive) {
            releaseHand(hand);
            continue;
        }

        if (_aimExtEnabled && (aimState.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB)) {
            menuGesture = true;
        }

        // For onHandUpdate: the joints located above, not located again.
        if (_captureHandJoints) {
            _handJoints.setHand(hand, jointLocs);
        }

        // ── Source IDs for this hand ──────────────────────────────────────────
        int  source     = (hand == 0) ? ViroOculus::LeftController : ViroOculus::Controller;
        int  gripSource = (hand == 0) ? ViroOculus::LeftGrip       : ViroOculus::RightGrip;
        bool &prevPinch = (hand == 0) ? _prevPinchLeft  : _prevPinchRight;
        bool &prevGrab  = (hand == 0) ? _prevGrabLeft   : _prevGrabRight;
        bool  trigger   = (hand == 0) ? _prevTriggerLeft : _prevTriggerRight;
        bool  squeeze   = (hand == 0) ? _prevGripLeft    : _prevGripRight;

        // ── Aim pose extraction (FB aim ext preferred, joint-derived fallback)
        // Hit-test, processGazeEvent, laser update and onMove are NOT done
        // here — `onProcess` consolidates them after this method returns,
        // dispatching once per side (right + left) so each hand has
        // independent hover/click/laser state. We only stash this hand's
        // aim pose in the matching out-params for the caller to use.
        bool aimComputed = _aimExtEnabled &&
                           (aimState.status & XR_HAND_TRACKING_AIM_COMPUTED_BIT_FB);
        bool          handAimValid   = false;
        VROVector3f   handAimPos;
        VROQuaternion handAimRot;
        VROVector3f   handAimForward;
        if (aimComputed) {
            handAimPos     = xrVec3ToVRO(aimState.aimPose.position);
            handAimRot     = xrQuatToVRO(aimState.aimPose.orientation);
            handAimForward = xrAimForward(aimState.aimPose);
            handAimValid   = true;
        } else {
            // Fallback: derive aim from index proximal → tip direction,
            // use wrist joint for position/orientation.
            auto &indexTip  = jointLocs[XR_HAND_JOINT_INDEX_TIP_EXT];
            auto &indexProx = jointLocs[XR_HAND_JOINT_INDEX_PROXIMAL_EXT];
            auto &wrist     = jointLocs[XR_HAND_JOINT_WRIST_EXT];

            bool tipValid   = (indexTip.locationFlags  & XR_SPACE_LOCATION_POSITION_VALID_BIT);
            bool proxValid  = (indexProx.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
            bool wristValid = (wrist.locationFlags     & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);

            if (tipValid && proxValid && wristValid) {
                VROVector3f tipPos  = xrVec3ToVRO(indexTip.pose.position);
                VROVector3f proxPos = xrVec3ToVRO(indexProx.pose.position);
                handAimForward = (tipPos - proxPos);
                handAimForward.normalize();
                handAimPos     = xrVec3ToVRO(wrist.pose.position);
                handAimRot     = xrQuatToVRO(wrist.pose.orientation);
                handAimValid   = true;
            }
        }

        if (handAimValid) {
            if (hand == 0 && !skipLeft) {
                // Left hand: only relevant when the left controller didn't
                // provide an aim. Caller will dispatch via LeftController source.
                leftAimValidOut    = true;
                leftAimPosOut      = handAimPos;
                leftAimRotOut      = handAimRot;
                leftAimForwardOut  = handAimForward;
            } else if (hand == 1 && !skipRight) {
                rightAimValidOut   = true;
                rightAimPosOut     = handAimPos;
                rightAimRotOut     = handAimRot;
                rightAimForwardOut = handAimForward;
            }
        }

        // ── Pinch detection ───────────────────────────────────────────────────
        // Prefer FB pinch strength (continuous 0-1) over raw tip distance.
        bool pinched = false;
        bool parted  = true;
        if (aimComputed) {
            pinched = (aimState.pinchStrengthIndex >= 0.7f);
            parted  = (aimState.pinchStrengthIndex < 0.5f);
        } else {
            auto &thumbTip = jointLocs[XR_HAND_JOINT_THUMB_TIP_EXT];
            auto &indexTip = jointLocs[XR_HAND_JOINT_INDEX_TIP_EXT];
            if ((thumbTip.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                (indexTip.locationFlags  & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
                float dx = thumbTip.pose.position.x - indexTip.pose.position.x;
                float dy = thumbTip.pose.position.y - indexTip.pose.position.y;
                float dz = thumbTip.pose.position.z - indexTip.pose.position.z;
                float distance = sqrtf(dx*dx + dy*dy + dz*dz);
                // Made under 2 cm and released over 3 cm, so tips held near
                // the threshold cannot click repeatedly.
                pinched = (distance < (prevPinch ? 0.03f : 0.02f));
                parted  = (distance >= 0.03f);
            }
        }
        // A pinch made with the palm turned toward the user is a system gesture
        // (the non-dominant hand's is the menu pinch above), not a select, and
        // stays one until the fingers part. The bits can clear while the pinch
        // is still held: on a Quest 3 the rest of a menu pinch landed as a
        // select about 0.1 s after the menu event. Parting is read well below
        // the pinch threshold, so a release hovering at it cannot start a select.
        bool &systemPinch = (hand == 0) ? _systemPinchLeft : _systemPinchRight;
        const bool systemGesture =
            _aimExtEnabled &&
            (aimState.status & (XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB |
                                XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB));
        if (systemGesture) {
            systemPinch = true;
        } else if (parted) {
            systemPinch = false;
        }
        if (systemPinch) {
            pinched = false;
        }
        updatePress(source, prevPinch, trigger, pinched);

        // ── Grab detection (middle tip to palm distance) ──────────────────────
        // A fist made with the palm turned toward the user, or during a palm
        // pinch, belongs to that system gesture and stays so until the hand
        // opens, which is read 1 cm past the grab threshold.
        auto &palm      = jointLocs[XR_HAND_JOINT_PALM_EXT];
        auto &middleTip = jointLocs[XR_HAND_JOINT_MIDDLE_TIP_EXT];
        bool grabbed = false;
        bool opened  = true;
        if ((palm.locationFlags      & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            (middleTip.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
            float dx = middleTip.pose.position.x - palm.pose.position.x;
            float dy = middleTip.pose.position.y - palm.pose.position.y;
            float dz = middleTip.pose.position.z - palm.pose.position.z;
            float distance = sqrtf(dx*dx + dy*dy + dz*dz);
            grabbed = (distance < 0.06f);
            opened  = (distance >= 0.07f);
        }
        bool &systemGrab = (hand == 0) ? _systemGrabLeft : _systemGrabRight;
        if (systemGesture || systemPinch) {
            systemGrab = true;
        } else if (opened) {
            systemGrab = false;
        }
        if (systemGrab) {
            grabbed = false;
        }
        updatePress(gripSource, prevGrab, squeeze, grabbed);
    }
    updateMenuGesture(menuGesture);
}

// ──────────────────────────────────────────────────────────────────────────────
// VROInputControllerBase overrides
// ──────────────────────────────────────────────────────────────────────────────

VROVector3f VROInputControllerOpenXR::getDragForwardOffset() {
    return VROVector3f(0, 0, 0);
}

void VROInputControllerOpenXR::queueButtonEvent(int source, VROEventDelegate::ClickState state) {
    _pendingButtons.emplace_back(source, state);
}

void VROInputControllerOpenXR::updatePress(int source, bool &state, bool other, bool pressed) {
    if (pressed != state && !other) {
        queueButtonEvent(source, pressed ? VROEventDelegate::ClickState::ClickDown
                                         : VROEventDelegate::ClickState::ClickUp);
    }
    state = pressed;
}

void VROInputControllerOpenXR::notifyMenuButton(VROEventDelegate::ClickState state) {
    const std::vector<float> noPosition;
    const bool released = state == VROEventDelegate::ClickState::ClickUp;
    for (std::shared_ptr<VROEventDelegate> delegate : _delegates) {
        delegate->onClick(ViroOculus::MenuButton, nullptr, state, noPosition);
        if (released) {
            delegate->onClick(ViroOculus::MenuButton, nullptr,
                              VROEventDelegate::ClickState::Clicked, noPosition);
        }
    }

    // The scene root hears it too, so an application has a second route to the menu
    // button besides ViroController. No other node does: the button is not aimed at
    // anything. ClickDown and ClickUp only, never Clicked: a scene's onClick (placing
    // an object where the wearer points, say) must not fire for the menu button, and
    // onClickState still sees the press and the release.
    std::shared_ptr<VRONode> root = _scene ? _scene->getRootNode() : nullptr;
    std::shared_ptr<VROEventDelegate> rootDelegate = root ? root->getEventDelegate() : nullptr;
    if (rootDelegate && rootDelegate->isEventEnabled(VROEventDelegate::EventAction::OnClick)) {
        rootDelegate->onClick(ViroOculus::MenuButton, root, state, noPosition);
    }
}

int VROInputControllerOpenXR::rayForSource(int source) const {
    switch (source) {
        case ViroOculus::AButton:
        case ViroOculus::RightGrip:
        case ViroOculus::RightThumbstick:
            return ViroOculus::Controller;
        case ViroOculus::XButton:
        case ViroOculus::YButton:
        case ViroOculus::MenuButton:
        case ViroOculus::LeftGrip:
        case ViroOculus::LeftThumbstick:
            return ViroOculus::LeftController;
        default:
            return source;
    }
}

bool VROInputControllerOpenXR::stickyPose(PersistentAim &state, bool currentValid,
                                          VROVector3f &pos, VROQuaternion &rot,
                                          VROVector3f &forward) {
    if (currentValid) {
        state.haveCached  = true;
        state.pos         = pos;
        state.rot         = rot;
        state.forward     = forward;
        state.framesStale = 0;
        return true;
    }
    if (state.haveCached && state.framesStale < kMaxStaleFrames) {
        state.framesStale++;
        pos     = state.pos;
        rot     = state.rot;
        forward = state.forward;
        return true;
    }
    // Aged out — drop the cache so a long absence doesn't leave stale data
    // hanging around.
    if (state.framesStale >= kMaxStaleFrames) {
        state.haveCached = false;
    }
    state.framesStale++;
    return false;
}

std::shared_ptr<VROInputPresenter>
VROInputControllerOpenXR::createPresenter(std::shared_ptr<VRODriver> driver) {
    return std::make_shared<VROInputPresenterOpenXR>();
}

void VROInputControllerOpenXR::updateLaserViz(int source,
                                              const VROVector3f &origin,
                                              const VROVector3f &forward,
                                              bool visible) {
    auto presenter = std::dynamic_pointer_cast<VROInputPresenterOpenXR>(getPresenter());
    if (!presenter) return;

    if (!visible) {
        presenter->updateAimRay(source, {}, {}, false);
        return;
    }

    // Hide on degenerate forward — happens transiently if a pose is reported
    // valid but the orientation hasn't been computed yet (zero quaternion),
    // which would produce an invisible zero-length polyline anyway.
    if (forward.magnitude() < 0.001f) {
        presenter->updateAimRay(source, {}, {}, false);
        return;
    }

    // Use this source's hit result (per-source via base class) if any;
    // otherwise extend a fixed forward distance so the user always sees
    // where they're aiming.
    constexpr float kNoHitRange = 4.0f;  // meters
    VROVector3f hitPoint;
    auto hit = getHitResultForSource(source);
    // While this source drags, its hit is frozen on purpose (it anchors the drag), so ending
    // the laser there pinned it to where the drag began while the hand moved on. Follow the
    // grab point on the dragged node instead: a node grabbed away from its origin (a large
    // drawing surface) would otherwise pull the laser to its origin. A ReportOnly node, or a
    // FixedToPlane node with no plane (a blocker that holds a node still), never moves, and the
    // plane case also swaps its grab point for its origin, so for those the laser follows the
    // ray at the press's reach.
    auto drag = getDraggedObject(source);
    bool nodeStays = false;
    if (drag && drag->_draggedNode) {
        VRODragType type = drag->_draggedNode->getDragType();
        nodeStays = type == VRODragType::ReportOnly
                 || (type == VRODragType::FixedToPlane && drag->_draggedNode->getDragPlaneNormal().isZero());
    }
    if (drag && drag->_draggedNode && !nodeStays) {
        hitPoint = drag->_draggedNode->getWorldPosition()
                 + (drag->_originalHitLocation - drag->_originalDraggedNodePosition);
    } else if (drag) {
        hitPoint = origin + forward.scale(drag->_draggedDistanceFromController);
    } else if (hit) {
        hitPoint = hit->getLocation();
    } else {
        hitPoint = origin + forward.scale(kNoHitRange);
    }
    presenter->updateAimRay(source, origin, hitPoint, true /* visible */);
}
