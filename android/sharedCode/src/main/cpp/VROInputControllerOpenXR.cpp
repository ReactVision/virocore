// VROInputControllerOpenXR.cpp
// ViroRenderer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#include "VROInputControllerOpenXR.h"
#include "VROOpenXRLogitechStylusBindings.h"
#include "VROInputButtonState.h"
#include "VROOpenXRSimpleControllerBindings.h"
#include <algorithm>
#include <cmath>
#include <string>
#include <cstdio>
#include <cstring>
#include "VROLog.h"
#include "VROInputPresenterOpenXR.h"
#include "VRONode.h"
#include "VROPortal.h"
#include "VROScene.h"
#include "VROVector3f.h"
#include "VROCamera.h"
#include "VROTime.h"
#include "VROInputType.h"

#undef  LOG_TAG
#define LOG_TAG "VROInputOpenXR"
#include "VROOpenXRPlatform.h"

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

// True while the runtime reports this pose action bound to an active device.
static bool isPoseActionActive(XrSession session, XrAction action) {
    if (action == XR_NULL_HANDLE) return false;
    XrActionStateGetInfo info = { XR_TYPE_ACTION_STATE_GET_INFO };
    info.action = action;
    XrActionStatePose state = { XR_TYPE_ACTION_STATE_POSE };
    return XR_SUCCEEDED(xrGetActionStatePose(session, &info, &state)) &&
           state.isActive == XR_TRUE;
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
                                               bool eyeGazeSupported,
                                               bool handInteractionSupported,
                                               bool bdControllerSupported,
                                               bool bdUltraControllerSupported) {
    _eyeGazeEnabled        = eyeGazeSupported;
    _handInteractionEnabled = handInteractionSupported;
    _bdControllerEnabled      = bdControllerSupported;
    _bdUltraControllerEnabled = bdUltraControllerSupported;
    _instance       = instance;  // captured for logActiveInteractionProfiles()
    if (_logitechStylusAvailable) {
        xrStringToPath(instance, kVROOpenXRLogitechStylusProfile, &_logitechStylusProfilePath);
        xrStringToPath(instance, "/user/hand/left", &_logitechStylusHandPaths[0]);
        xrStringToPath(instance, "/user/hand/right", &_logitechStylusHandPaths[1]);
        if (_logitechStylusProfilePath == XR_NULL_PATH ||
            _logitechStylusHandPaths[0] == XR_NULL_PATH ||
            _logitechStylusHandPaths[1] == XR_NULL_PATH) {
            ALOGW("MX Ink profile paths unavailable; disabling stylus input");
            _logitechStylusAvailable = false;
        }
    }

#ifndef NDEBUG
    // Debug builds only: lets the gaze-select branch run on a Quest 3/3S, which
    // has no eye tracker. Read once per session; never compiled into release.
    {
        _fakeGaze = VROOpenXRDebugFlag("debug.viro.fake_gaze");
        if (_fakeGaze) {
            ALOGW("VIRO_DEBUG_FAKE_GAZE active: head pose stands in for eye gaze");
        }
    }
#endif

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

    _leftGripPoseAction  = createAction(_actionSet, XR_ACTION_TYPE_POSE_INPUT,
                                        "left_grip_pose",  "Left Grip Pose");
    _rightGripPoseAction = createAction(_actionSet, XR_ACTION_TYPE_POSE_INPUT,
                                        "right_grip_pose", "Right Grip Pose");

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

    // Pinch select for XR_EXT_hand_interaction. pinch_ext/value is a float
    // component that the spec lets an app bind to a boolean action (the runtime
    // thresholds it). Dedicated boolean actions keep the pinch edge separate
    // from the trigger's and feed the same ClickDown/ClickUp sources.
    if (_handInteractionEnabled) {
        _leftPinchAction  = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                                         "left_pinch",  "Left Pinch Select");
        _rightPinchAction = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                                         "right_pinch", "Right Pinch Select");
        if (!_leftPinchAction || !_rightPinchAction) {
            ALOGW("Pinch actions failed to create; disabling hand interaction");
            _handInteractionEnabled = false;
        }
    }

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
        !_leftGripPoseAction || !_rightGripPoseAction ||
        !_leftTriggerAction  || !_rightTriggerAction ||
        !_leftGripAction     || !_rightGripAction    ||
        !_aButtonAction      || !_bButtonAction      ||
        !_xButtonAction      || !_yButtonAction      || !_menuAction ||
        !_leftThumbstickAction || !_rightThumbstickAction ||
        !_leftVibrateAction  || !_rightVibrateAction) {
        ALOGE("One or more OpenXR actions failed to create");
        return false;
    }

    if (_logitechStylusAvailable) {
        const char *hands[] = {"left", "right"};
        for (int i = 0; i < 2; ++i) {
            const std::string suffix = hands[i];
            _stylusTipPoseActions[i] = createAction(_actionSet, XR_ACTION_TYPE_POSE_INPUT,
                (suffix + "_mx_ink_tip_pose").c_str(), (suffix + " MX Ink Tip Pose").c_str());
            _stylusTipForceActions[i] = createAction(_actionSet, XR_ACTION_TYPE_FLOAT_INPUT,
                (suffix + "_mx_ink_tip_force").c_str(), (suffix + " MX Ink Tip Force").c_str());
            _stylusMiddleForceActions[i] = createAction(_actionSet, XR_ACTION_TYPE_FLOAT_INPUT,
                (suffix + "_mx_ink_middle_force").c_str(), (suffix + " MX Ink Middle Force").c_str());
            _stylusFrontClickActions[i] = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                (suffix + "_mx_ink_front_click").c_str(), (suffix + " MX Ink Front Button").c_str());
            _stylusFrontDoubleTapActions[i] = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                (suffix + "_mx_ink_front_double_tap").c_str(), (suffix + " MX Ink Front Double Tap").c_str());
            _stylusBackClickActions[i] = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                (suffix + "_mx_ink_back_click").c_str(), (suffix + " MX Ink Back Button").c_str());
            _stylusBackDoubleTapActions[i] = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                (suffix + "_mx_ink_back_double_tap").c_str(), (suffix + " MX Ink Back Double Tap").c_str());
            _stylusSystemClickActions[i] = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                (suffix + "_mx_ink_system_click").c_str(), (suffix + " MX Ink System Button").c_str());
            _stylusDockedActions[i] = createAction(_actionSet, XR_ACTION_TYPE_BOOLEAN_INPUT,
                (suffix + "_mx_ink_docked").c_str(), (suffix + " MX Ink Docked").c_str());
        }
    }

    // ── 3. Suggest interaction profile bindings ───────────────────────────────
    // Touch and PICO share these controller components. The Khronos simple
    // profile has its own smaller binding set below; suggesting trigger/value
    // or thumbsticks for it rejects the entire simple-profile suggestion.
    // A path that fails to resolve becomes XR_NULL_PATH and is dropped before
    // the suggestion, so one bad string cannot reject a whole profile.
    auto makePath = [&](const char *str) -> XrPath {
        XrPath p = XR_NULL_PATH;
        const XrResult r = xrStringToPath(instance, str, &p);
        if (XR_FAILED(r)) {
            ALOGE("xrStringToPath failed (%d): %s", r, str);
            return XR_NULL_PATH;
        }
        return p;
    };
    auto resolvedBindings = [](const XrActionSuggestedBinding *list, uint32_t count) {
        std::vector<XrActionSuggestedBinding> usable;
        for (uint32_t i = 0; i < count; ++i) {
            if (list[i].binding != XR_NULL_PATH) usable.push_back(list[i]);
        }
        return usable;
    };
    // Device logs prove which suggestion the runtime accepted.
    auto logSuggest = [&](const char *profile, XrResult r) {
        char name[XR_MAX_RESULT_STRING_SIZE] = {0};
        if (XR_FAILED(xrResultToString(instance, r, name))) {
            snprintf(name, sizeof(name), "%d", (int)r);
        }
        ALOGI("[XR-DIAG] suggest %s -> %s", profile, name);
    };

    const XrActionSuggestedBinding bindings[] = {
        { _leftAimPoseAction,     makePath("/user/hand/left/input/aim/pose")       },
        { _rightAimPoseAction,    makePath("/user/hand/right/input/aim/pose")      },
        { _leftGripPoseAction,    makePath("/user/hand/left/input/grip/pose")      },
        { _rightGripPoseAction,   makePath("/user/hand/right/input/grip/pose")     },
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
    const uint32_t bindingCount =
        (uint32_t)(sizeof(bindings) / sizeof(bindings[0]));

    // Oculus first preserves exact prior behaviour on Meta runtimes. PICO 4 Ultra
    // reports `pico4s_controller` (NOT pico4) and falls through to the simple
    // controller without it. `khr/simple_controller` is the universal fallback.
    static const char *const kInteractionProfiles[] = {
        "/interaction_profiles/oculus/touch_controller",        // Quest 2 / Touch Plus (Quest 3)
        "/interaction_profiles/bytedance/pico_neo3_controller", // PICO Neo3
        "/interaction_profiles/bytedance/pico4_controller",     // PICO 4 / 4 Pro
        "/interaction_profiles/bytedance/pico4s_controller",    // PICO 4 Ultra
        "/interaction_profiles/bytedance/pico_g3_controller",   // PICO G3
        "/interaction_profiles/khr/simple_controller",          // universal fallback
    };

    const auto simpleBindings = VROOpenXRSimpleControllerBindings(
        VROOpenXRSimpleControllerActions{
            {_leftAimPoseAction, _rightAimPoseAction},
            {_leftGripPoseAction, _rightGripPoseAction},
            {_leftTriggerAction, _rightTriggerAction},
            {_leftVibrateAction, _rightVibrateAction},
            _menuAction}, makePath);

    bool anyProfileAccepted = false;
    for (auto *profileStr : kInteractionProfiles) {
        // The bytedance profiles belong to vendor extensions; suggesting them
        // on a runtime that did not enable those extensions is not valid.
        if (strcmp(profileStr, "/interaction_profiles/bytedance/pico4s_controller") == 0) {
            if (!_bdUltraControllerEnabled) continue;
        } else if (strncmp(profileStr, "/interaction_profiles/bytedance/", 32) == 0) {
            if (!_bdControllerEnabled) continue;
        }
        XrInteractionProfileSuggestedBinding suggestion = {
            XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING
        };
        suggestion.interactionProfile     = makePath(profileStr);
        if (suggestion.interactionProfile == XR_NULL_PATH) continue;
        const auto selectedBindings = VROOpenXRBindingsForControllerProfile(
            profileStr, bindings, bindingCount, simpleBindings);
        const auto usable = resolvedBindings(selectedBindings.data, selectedBindings.count);
        suggestion.suggestedBindings      = usable.data();
        suggestion.countSuggestedBindings = static_cast<uint32_t>(usable.size());

        XrResult sresult = xrSuggestInteractionProfileBindings(instance, &suggestion);
        logSuggest(profileStr, sresult);
        if (XR_SUCCEEDED(sresult)) {
            anyProfileAccepted = true;
            ALOGV("Suggested interaction profile: %s", profileStr);
        } else if (sresult != XR_ERROR_PATH_UNSUPPORTED) {
            // PATH_UNSUPPORTED means the runtime does not implement this
            // profile. It happens every session for each non-matching vendor
            // (Quest v209 rejects khr/simple_controller and pico4s_controller)
            // and logSuggest already records it at info, so only warn on
            // other failures.
            ALOGW("Interaction profile not accepted (%d): %s", sresult, profileStr);
        }
    }

    if (!anyProfileAccepted) {
        ALOGE("No interaction profile accepted by the OpenXR runtime — "
              "controller input will be unavailable");
        return false;
    }
    result = XR_SUCCESS;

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
        logSuggest("/interaction_profiles/ext/eye_gaze_interaction", eyeResult);
        if (!XR_SUCCEEDED(eyeResult)) {
            ALOGW("Eye gaze suggested bindings failed: %d; disabling eye gaze", eyeResult);
            _eyeGazeEnabled = false;
        }
    }

    // XR_EXT_hand_interaction (Meta VR Glasses, Quest hands, Android XR) uses
    // different component paths than the controller profiles: pinch_ext/value
    // (float, bound to a boolean action) is the select, grasp_ext/value (float)
    // the grip, and there are no face buttons, thumbsticks, or haptics. It
    // needs its own binding set — any mismatched path would reject the whole
    // suggestion, so keep it separate. The profile path carries an `_ext`
    // suffix (xr.xml, XR_EXT_hand_interaction rev 2); without it the runtime
    // rejects the suggestion and no hand input binds.
    static const char *const kHandProfile = "/interaction_profiles/ext/hand_interaction_ext";
    if (_handInteractionEnabled) {
        XrPath handProfile;
        if (XR_SUCCEEDED(xrStringToPath(instance, kHandProfile, &handProfile))) {
            const XrActionSuggestedBinding handBindings[] = {
                { _leftAimPoseAction,     makePath("/user/hand/left/input/aim/pose")            },
                { _rightAimPoseAction,    makePath("/user/hand/right/input/aim/pose")           },
                { _leftGripPoseAction,    makePath("/user/hand/left/input/grip/pose")           },
                { _rightGripPoseAction,   makePath("/user/hand/right/input/grip/pose")          },
                { _leftPinchAction,       makePath("/user/hand/left/input/pinch_ext/value")     },
                { _rightPinchAction,      makePath("/user/hand/right/input/pinch_ext/value")    },
                { _leftGripAction,        makePath("/user/hand/left/input/grasp_ext/value")     },
                { _rightGripAction,       makePath("/user/hand/right/input/grasp_ext/value")    },
            };
            XrInteractionProfileSuggestedBinding handSuggestion = {
                XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING
            };
            handSuggestion.interactionProfile     = handProfile;
            const auto usableHand = resolvedBindings(handBindings,
                (uint32_t)(sizeof(handBindings) / sizeof(handBindings[0])));
            handSuggestion.suggestedBindings      = usableHand.data();
            handSuggestion.countSuggestedBindings = static_cast<uint32_t>(usableHand.size());

            XrResult hr = xrSuggestInteractionProfileBindings(instance, &handSuggestion);
            logSuggest(kHandProfile, hr);
            if (XR_FAILED(hr)) {
                ALOGW("hand_interaction_ext bindings rejected (%d); disabling", hr);
                _handInteractionEnabled = false;
            }
        } else {
            ALOGW("hand_interaction_ext profile path unavailable; disabling");
            _handInteractionEnabled = false;
        }
    }

    if (_logitechStylusAvailable) {
        const VROOpenXRLogitechStylusActions stylusActions{
            {_leftAimPoseAction, _rightAimPoseAction},
            {_leftGripPoseAction, _rightGripPoseAction},
            {_leftTriggerAction, _rightTriggerAction},
            {_stylusTipPoseActions[0], _stylusTipPoseActions[1]},
            {_stylusTipForceActions[0], _stylusTipForceActions[1]},
            {_stylusMiddleForceActions[0], _stylusMiddleForceActions[1]},
            {_stylusFrontClickActions[0], _stylusFrontClickActions[1]},
            {_stylusFrontDoubleTapActions[0], _stylusFrontDoubleTapActions[1]},
            {_stylusBackClickActions[0], _stylusBackClickActions[1]},
            {_stylusBackDoubleTapActions[0], _stylusBackDoubleTapActions[1]},
            {_stylusSystemClickActions[0], _stylusSystemClickActions[1]},
            {_stylusDockedActions[0], _stylusDockedActions[1]},
            {_leftVibrateAction, _rightVibrateAction}
        };
        const auto stylusBindings = VROOpenXRLogitechStylusBindings(true, stylusActions, makePath);
        const auto usableStylusBindings = resolvedBindings(stylusBindings.data(),
            static_cast<uint32_t>(stylusBindings.size()));
        if (!usableStylusBindings.empty()) {
            XrInteractionProfileSuggestedBinding stylusInfo = {XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            stylusInfo.interactionProfile = _logitechStylusProfilePath;
            stylusInfo.countSuggestedBindings = static_cast<uint32_t>(usableStylusBindings.size());
            stylusInfo.suggestedBindings = usableStylusBindings.data();
            const XrResult stylusResult = xrSuggestInteractionProfileBindings(instance, &stylusInfo);
            if (XR_FAILED(stylusResult)) {
                ALOGW("MX Ink interaction profile suggestion rejected: %d", stylusResult);
            } else {
                ALOGI("MX Ink interaction profile bindings suggested (%u paths)",
                      stylusInfo.countSuggestedBindings);
            }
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

void VROInputControllerOpenXR::updateSpatialStylusSample(
        XrSession session, XrSpace baseSpace, XrTime time) {
    VROSpatialStylusSample sample{};
    if (!_logitechStylusAvailable || _logitechStylusProfilePath == XR_NULL_PATH) {
        _spatialStylusSample = sample;
        return;
    }

    auto readFloat = [&](XrAction action) -> float {
        if (action == XR_NULL_HANDLE) return 0.0f;
        XrActionStateGetInfo get = {XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = action;
        XrActionStateFloat state = {XR_TYPE_ACTION_STATE_FLOAT};
        if (XR_FAILED(xrGetActionStateFloat(session, &get, &state)) || !state.isActive) return 0.0f;
        return std::max(0.0f, std::min(1.0f, state.currentState));
    };
    auto readBool = [&](XrAction action) -> bool {
        if (action == XR_NULL_HANDLE) return false;
        XrActionStateGetInfo get = {XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = action;
        XrActionStateBoolean state = {XR_TYPE_ACTION_STATE_BOOLEAN};
        return XR_SUCCEEDED(xrGetActionStateBoolean(session, &get, &state)) &&
               state.isActive && state.currentState;
    };
    auto locatePose = [&](XrAction action, XrSpace space, float *position, float *orientation) -> bool {
        if (action == XR_NULL_HANDLE || space == XR_NULL_HANDLE) return false;
        XrActionStateGetInfo get = {XR_TYPE_ACTION_STATE_GET_INFO};
        get.action = action;
        XrActionStatePose state = {XR_TYPE_ACTION_STATE_POSE};
        if (XR_FAILED(xrGetActionStatePose(session, &get, &state)) || !state.isActive) return false;
        XrSpaceLocation location = {XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(xrLocateSpace(space, baseSpace, time, &location))) return false;
        const XrSpaceLocationFlags required =
            XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if ((location.locationFlags & required) != required) return false;
        position[0] = location.pose.position.x;
        position[1] = location.pose.position.y;
        position[2] = location.pose.position.z;
        orientation[0] = location.pose.orientation.x;
        orientation[1] = location.pose.orientation.y;
        orientation[2] = location.pose.orientation.z;
        orientation[3] = location.pose.orientation.w;
        return true;
    };

    for (int hand = 0; hand < 2; ++hand) {
        XrInteractionProfileState current = {XR_TYPE_INTERACTION_PROFILE_STATE};
        if (XR_FAILED(xrGetCurrentInteractionProfile(session, _logitechStylusHandPaths[hand], &current)) ||
            current.interactionProfile != _logitechStylusProfilePath) {
            continue;
        }

        sample.active = true;
        sample.hand = hand;
        sample.time = time;
        sample.tipPressure = readFloat(_stylusTipForceActions[hand]);
        sample.middlePressure = readFloat(_stylusMiddleForceActions[hand]);
        sample.frontPressed = readBool(_stylusFrontClickActions[hand]);
        sample.frontDoubleTap = readBool(_stylusFrontDoubleTapActions[hand]);
        sample.backPressed = readBool(_stylusBackClickActions[hand]);
        sample.backDoubleTap = readBool(_stylusBackDoubleTapActions[hand]);
        sample.systemPressed = readBool(_stylusSystemClickActions[hand]);
        sample.docked = readBool(_stylusDockedActions[hand]);

        const XrAction aimAction = hand == 0 ? _leftAimPoseAction : _rightAimPoseAction;
        const XrAction gripAction = hand == 0 ? _leftGripPoseAction : _rightGripPoseAction;
        const XrSpace aimSpace = hand == 0 ? _leftSpace : _rightSpace;
        const XrSpace gripSpace = hand == 0 ? _leftGripSpace : _rightGripSpace;
        const bool tipTracked = locatePose(_stylusTipPoseActions[hand], _stylusTipSpaces[hand],
                                           sample.tipPosition, sample.tipOrientation);
        locatePose(aimAction, aimSpace, sample.aimPosition, sample.aimOrientation);
        locatePose(gripAction, gripSpace, sample.gripPosition, sample.gripOrientation);
        sample.tracked = tipTracked;
        break;
    }
    _spatialStylusSample = sample;
}

void VROInputControllerOpenXR::logActiveInteractionProfiles(XrSession session) {
    if (_instance == XR_NULL_HANDLE) {
        return;  // createActionSet not yet run — nothing to query against
    }
    static const char *const kHands[] = { "/user/hand/left", "/user/hand/right" };
    for (const char *hand : kHands) {
        XrPath handPath = XR_NULL_PATH;
        if (XR_FAILED(xrStringToPath(_instance, hand, &handPath))) {
            continue;
        }
        const int handIndex = (hand == kHands[0]) ? 0 : 1;
        // A rebind can mean a different controller (Touch → Touch Plus) or a
        // reconnect after the model was unavailable: query the key again.
        _controllerModel[handIndex]->recheck          = true;
        _controllerModel[handIndex]->nextAttemptFrame = 0;

        _handProfileBound[handIndex] = false;  // never left stale by a failed query
        XrInteractionProfileState state = { XR_TYPE_INTERACTION_PROFILE_STATE };
        if (XR_FAILED(xrGetCurrentInteractionProfile(session, handPath, &state))) {
            continue;
        }
        if (state.interactionProfile == XR_NULL_PATH) {
            ALOGI("[XR-DIAG] active profile %s: none bound yet", hand);
            continue;
        }
        char     buf[XR_MAX_PATH_LENGTH] = {0};
        uint32_t len = 0;
        if (XR_SUCCEEDED(xrPathToString(_instance, state.interactionProfile,
                                        sizeof(buf), &len, buf))) {
            _handProfileBound[handIndex] = strstr(buf, "/hand_interaction") != nullptr;
            ALOGI("[XR-DIAG] active profile %s: %s", hand, buf);
        }
    }
}

void VROInputControllerOpenXR::destroySpaces() {
    for (auto &space : _stylusTipSpaces) {
        if (space != XR_NULL_HANDLE) xrDestroySpace(space);
        space = XR_NULL_HANDLE;
    }
    if (_leftSpace     != XR_NULL_HANDLE) { xrDestroySpace(_leftSpace);     _leftSpace     = XR_NULL_HANDLE; }
    if (_rightSpace    != XR_NULL_HANDLE) { xrDestroySpace(_rightSpace);    _rightSpace    = XR_NULL_HANDLE; }
    if (_leftGripSpace  != XR_NULL_HANDLE) { xrDestroySpace(_leftGripSpace);  _leftGripSpace  = XR_NULL_HANDLE; }
    if (_rightGripSpace != XR_NULL_HANDLE) { xrDestroySpace(_rightGripSpace); _rightGripSpace = XR_NULL_HANDLE; }
    if (_eyeGazeSpace != XR_NULL_HANDLE) { xrDestroySpace(_eyeGazeSpace); _eyeGazeSpace = XR_NULL_HANDLE; }
}

bool VROInputControllerOpenXR::createActionSpaces(XrSession session) {
    XrActionSpaceCreateInfo spaceInfo = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
    spaceInfo.poseInActionSpace = { {0, 0, 0, 1}, {0, 0, 0} };  // identity

    for (int i = 0; i < 2; ++i) {
        if (_stylusTipPoseActions[i] == XR_NULL_HANDLE) continue;
        spaceInfo.action = _stylusTipPoseActions[i];
        if (XR_FAILED(xrCreateActionSpace(session, &spaceInfo, &_stylusTipSpaces[i]))) {
            _stylusTipSpaces[i] = XR_NULL_HANDLE;
            ALOGW("MX Ink tip pose space unavailable for hand %d", i);
        }
    }

    spaceInfo.action = _leftAimPoseAction;
    XrResult r = xrCreateActionSpace(session, &spaceInfo, &_leftSpace);
    if (!XR_SUCCEEDED(r)) { ALOGE("xrCreateActionSpace left failed: %d", r); return false; }

    spaceInfo.action = _rightAimPoseAction;
    r = xrCreateActionSpace(session, &spaceInfo, &_rightSpace);
    if (!XR_SUCCEEDED(r)) { ALOGE("xrCreateActionSpace right failed: %d", r); return false; }

    // Grip pose spaces drive the controller mesh. Non-fatal if they fail: the
    // beam/hit path uses the aim spaces above and keeps working; only the mesh
    // is lost.
    spaceInfo.action = _leftGripPoseAction;
    if (XR_FAILED(xrCreateActionSpace(session, &spaceInfo, &_leftGripSpace))) {
        ALOGW("xrCreateActionSpace left grip failed; controller mesh disabled on left");
        _leftGripSpace = XR_NULL_HANDLE;
    }
    spaceInfo.action = _rightGripPoseAction;
    if (XR_FAILED(xrCreateActionSpace(session, &spaceInfo, &_rightGripSpace))) {
        ALOGW("xrCreateActionSpace right grip failed; controller mesh disabled on right");
        _rightGripSpace = XR_NULL_HANDLE;
    }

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
    const XrResult syncResult = xrSyncActions(session, &syncInfo);
    if (XR_SUCCEEDED(syncResult)) updateSpatialStylusSample(session, baseSpace, time);
    else _spatialStylusSample = VROSpatialStylusSample{};

    // The head pose, to JS — throttled to 10 Hz. Every other input controller
    // (AR, Cardboard, Daydream, OVR) calls this from its own onProcess and
    // OpenXR never did — so `ViroARScene.onCameraTransformUpdate` was silent on
    // a headset, which is the one platform whose content has to be placed
    // relative to a head. But the event crosses JNI and the React bridge on
    // every emit: at display rate that is 72–90 bridge crossings a second for
    // data JS only ever uses as a first-pose latch and a liveness heartbeat.
    const double cameraNowMs = VROTimeCurrentMillis();
    if (cameraNowMs - _lastCameraNotifyMs >= 100.0) {
        _lastCameraNotifyMs = cameraNowMs;
        notifyCameraTransform(camera);
    }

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

    // A side bound to ext/hand_interaction_ext has a hand, not a controller, on
    // the aim action. With skeletal tracking for that hand, drop the action
    // pose so processHands drives it exactly as before the profile bound (menu
    // pinch, system-gesture filter, gaze routing). Without skeletal tracking
    // (hands-only runtimes) the action pose and pinch action are the hand.
    auto skeletalHand = [this](int hand) {
        return _handTrackingEnabled && _pfnLocateHandJoints &&
               (hand == 0 ? _leftHandTracker : _rightHandTracker) != XR_NULL_HANDLE;
    };
    const bool actionHand[2] = { _handProfileBound[0] && !skeletalHand(0),
                                 _handProfileBound[1] && !skeletalHand(1) };
    if (_handProfileBound[0] && !actionHand[0]) leftValid  = false;
    if (_handProfileBound[1] && !actionHand[1]) rightValid = false;

    // Controller actions own a side only while its controller aim is valid.
    // Inactivity must cancel an existing press; ignoring it loses release edges.
    auto pollFloatButton = [this, session](XrAction action, int source, float threshold,
                                          bool poseValid, bool &previous) {
        XrActionStateFloat state = { XR_TYPE_ACTION_STATE_FLOAT };
        XrActionStateGetInfo info = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = action;
        const XrResult result = xrGetActionStateFloat(session, &info, &state);
        const bool active = XR_SUCCEEDED(result) && state.isActive && poseValid;
        switch (updateInputButton(active, state.currentState >= threshold, previous)) {
            case VROInputButtonEdge::Down:
                queueButtonEvent(source, VROEventDelegate::ClickDown); break;
            case VROInputButtonEdge::Up:
                queueButtonEvent(source, VROEventDelegate::ClickUp); break;
            case VROInputButtonEdge::Cancel:
                VROInputControllerBase::cancelSource(source); break;
            case VROInputButtonEdge::None: break;
        }
    };
    pollFloatButton(_rightTriggerAction, ViroOculus::Controller, kTriggerThreshold,
                    rightValid, _prevTriggerRight);
    pollFloatButton(_leftTriggerAction, ViroOculus::LeftController, kTriggerThreshold,
                    leftValid, _prevTriggerLeft);
    pollFloatButton(_rightGripAction, ViroOculus::RightGrip, kGripThreshold,
                    rightValid, _prevGripRight);
    pollFloatButton(_leftGripAction, ViroOculus::LeftGrip, kGripThreshold,
                    leftValid, _prevGripLeft);

    // Face buttons need the same cancellation as trigger/grip actions.
    auto pollBooleanButton = [this, session](XrAction action, int source,
                                            bool poseValid, bool &previous,
                                            bool backButton = false) {
        XrActionStateBoolean state = { XR_TYPE_ACTION_STATE_BOOLEAN };
        XrActionStateGetInfo info = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = action;
        const XrResult result = xrGetActionStateBoolean(session, &info, &state);
        const bool active = XR_SUCCEEDED(result) && state.isActive && poseValid;
        switch (updateInputButton(active, state.currentState == XR_TRUE, previous)) {
            case VROInputButtonEdge::Down:
                queueButtonEvent(source, VROEventDelegate::ClickDown);
                // B and Y both go back; pressing both at once sends one back.
                if (backButton && _backButtonCallback && !(_prevBButton && _prevYButton)) {
                    _backButtonCallback();
                }
                break;
            case VROInputButtonEdge::Up:
                queueButtonEvent(source, VROEventDelegate::ClickUp); break;
            case VROInputButtonEdge::Cancel:
                // Menu reaches no node, so ending it cancels nothing on the left ray.
                if (source == ViroOculus::MenuButton) {
                    notifyMenuButton(VROEventDelegate::ClickUp, /*completed=*/false);
                } else {
                    VROInputControllerBase::cancelSource(source);
                }
                break;
            case VROInputButtonEdge::None: break;
        }
    };
    pollBooleanButton(_aButtonAction, ViroOculus::AButton, rightValid, _prevAButton);
    pollBooleanButton(_bButtonAction, ViroOculus::BackButton, rightValid, _prevBButton, true);
    pollBooleanButton(_xButtonAction, ViroOculus::XButton, leftValid, _prevXButton);
    // Meta's platform treats Y as a back button, as it does B. The Menu button
    // is the app's own menu (MenuButton), not back.
    pollBooleanButton(_yButtonAction, ViroOculus::YButton, leftValid, _prevYButton, true);
    pollBooleanButton(_menuAction, ViroOculus::MenuButton, leftValid, _prevMenuButton);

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

    // A hand bound through hand_interaction_ext also activates the aim action;
    // only a controller-profile binding counts as a controller in hand.
    const bool controllerAimActive =
        (!_handProfileBound[1] && isPoseActionActive(session, _rightAimPoseAction)) ||
        (!_handProfileBound[0] && isPoseActionActive(session, _leftAimPoseAction));

    // ── Eye gaze pose — located here because it decides who owns select ─────
    bool          gazeLocated = false;
    VROVector3f   gazePos;
    VROQuaternion gazeRot;
    VROVector3f   gazeForward;
    if (_eyeGazeEnabled && _eyeGazeSpace != XR_NULL_HANDLE) {
        XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
        XrResult r = xrLocateSpace(_eyeGazeSpace, baseSpace, time, &loc);
        if (XR_SUCCEEDED(r) &&
            (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            gazePos     = xrVec3ToVRO(loc.pose.position);
            gazeRot     = xrQuatToVRO(loc.pose.orientation);
            gazeForward = xrAimForward(loc.pose);
            gazeLocated = true;
        }
        gazeLocated = stickyPose(_eyeGazeAim, gazeLocated, gazePos, gazeRot, gazeForward);
    }
#ifndef NDEBUG
    // Not with a controller in hand: onMove(EyeGaze) on the head pose every
    // frame would steer fuse and the shared last-known pose to the head.
    if (!gazeLocated && _fakeGaze && !controllerAimActive) {
        gazePos     = camera.getPosition();
        gazeRot     = camera.getRotation();
        gazeForward = camera.getForward();
        gazeLocated = true;
    }
#endif

    // ── Select owner ─────────────────────────────────────────────────────────
    // An active controller aim keeps today's behaviour. Otherwise a located
    // gaze takes select (glasses: look, then pinch). A press in flight keeps
    // its owner until release, so a blink or a gaze reacquire mid-pinch can't
    // move one press onto a second pointer.
    bool gazeOwnsSelect;
    if (controllerAimActive) {
        gazeOwnsSelect = false;
    } else if (_prevPinchGaze) {
        gazeOwnsSelect = true;
    } else if (_prevPinchLeft || _prevPinchRight ||
               _prevHandPinchLeft || _prevHandPinchRight) {
        gazeOwnsSelect = false;
    } else {
        gazeOwnsSelect = gazeLocated;
    }
    const SelectOwner owner = controllerAimActive ? SelectOwner::Controller
                            : gazeOwnsSelect      ? SelectOwner::Gaze
                                                  : SelectOwner::Hand;
    if (owner != _selectOwner) {
        _selectOwner = owner;
        ALOGI("Select pointer: %s",
              owner == SelectOwner::Controller ? "controller"
              : owner == SelectOwner::Gaze     ? "gaze" : "hand");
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
    bool          gazePinch[2]       = { false, false };
    bool          gazeHandTracked[2] = { false, false };
    processHands(baseSpace, time, camera,
                 /*skipRight=*/rightValid, /*skipLeft=*/leftValid,
                 gazeOwnsSelect, gazePinch, gazeHandTracked,
                 rightHandValid, rightHandPos, rightHandRot, rightHandForward,
                 leftHandValid,  leftHandPos,  leftHandRot,  leftHandForward);

    // XR_EXT_hand_interaction pinch, only on sides where the runtime's hand
    // profile is the hand source (processHands skipped them). Same contract as
    // the skeletal pinch: under gaze it feeds the merged EyeGaze edge, else it
    // clicks on that hand's ray, and a pinch held across the handback stays
    // disarmed until released.
    auto pollHandPinch = [&](XrAction action, int hand, int source, bool sideValid) {
        bool &prev  = (hand == 0) ? _prevHandPinchLeft : _prevHandPinchRight;
        bool &armed = (hand == 0) ? _pinchArmedLeft    : _pinchArmedRight;
        // Skeletal or controller sides own `armed`; only end a stale press here.
        if (!actionHand[hand]) {
            if (updateInputButton(false, false, prev) == VROInputButtonEdge::Cancel) {
                VROInputControllerBase::cancelSource(source);
            }
            return;
        }
        XrActionStateBoolean state = { XR_TYPE_ACTION_STATE_BOOLEAN };
        XrActionStateGetInfo info  = { XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = action;
        const bool active = sideValid &&
                            XR_SUCCEEDED(xrGetActionStateBoolean(session, &info, &state)) &&
                            state.isActive == XR_TRUE;
        bool pinched = active && state.currentState == XR_TRUE;
        if (gazeOwnsSelect) {
            if (updateInputButton(false, false, prev) == VROInputButtonEdge::Cancel) {
                VROInputControllerBase::cancelSource(source);
            }
            if (active) {
                gazeHandTracked[hand] = true;
                gazePinch[hand]       = pinched;
            }
            armed = !pinched;
            return;
        }
        if (!armed) {
            armed   = !pinched;
            pinched = false;
        }
        switch (updateInputButton(active, pinched, prev)) {
            case VROInputButtonEdge::Down:
                queueButtonEvent(source, VROEventDelegate::ClickDown); break;
            case VROInputButtonEdge::Up:
                queueButtonEvent(source, VROEventDelegate::ClickUp); break;
            case VROInputButtonEdge::Cancel:
                VROInputControllerBase::cancelSource(source); break;
            case VROInputButtonEdge::None: break;
        }
    };
    if (_handInteractionEnabled) {
        pollHandPinch(_leftPinchAction,  0, ViroOculus::LeftController,
                      actionHand[0] && leftValid);
        pollHandPinch(_rightPinchAction, 1, ViroOculus::Controller,
                      actionHand[1] && rightValid);
    }

    // One edge for both hands. A press is cancelled, never completed, when a
    // hand in it stops tracking, the gaze is lost past the blink window, or a
    // controller takes select.
    const bool pressHandLost = (_gazePressHand[0] && !gazeHandTracked[0]) ||
                               (_gazePressHand[1] && !gazeHandTracked[1]);
    const bool gazeSelectActive = gazeOwnsSelect && gazeLocated && !pressHandLost &&
                                  (gazeHandTracked[0] || gazeHandTracked[1]);
    const bool anyGazePinch = gazePinch[0] || gazePinch[1];
    const VROInputButtonEdge gazeEdge =
        updateInputButton(gazeSelectActive, anyGazePinch, _prevPinchGaze);
    if (_prevPinchGaze) {
        // A hand joining mid-press counts as part of it.
        _gazePressHand[0] = _gazePressHand[0] || gazePinch[0];
        _gazePressHand[1] = _gazePressHand[1] || gazePinch[1];
    } else {
        _gazePressHand[0] = _gazePressHand[1] = false;
    }
    switch (gazeEdge) {
        case VROInputButtonEdge::Down:
            queueButtonEvent(ViroOculus::EyeGaze, VROEventDelegate::ClickDown); break;
        case VROInputButtonEdge::Up:
            queueButtonEvent(ViroOculus::EyeGaze, VROEventDelegate::ClickUp); break;
        case VROInputButtonEdge::Cancel:
            VROInputControllerBase::cancelSource(ViroOculus::EyeGaze); break;
        case VROInputButtonEdge::None: break;
    }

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
    // While gaze owns select the hand ray selects nothing, so its laser would
    // point at the wrong target; the reticle stays on the gaze hit.
    auto dispatchSide = [this, &camera, gazeOwnsSelect](
        bool valid, int source,
        const VROVector3f &pos, const VROQuaternion &rot, const VROVector3f &fwd) {
        if (valid) {
            VROInputControllerBase::updateHitNode(source, camera, pos, fwd);
            VROInputControllerBase::onMove(source, pos, rot, fwd);
            VROInputControllerBase::processGazeEvent(source);
            updateLaserViz(source, pos, fwd, /*visible=*/!gazeOwnsSelect);
        } else {
            VROInputControllerBase::cancelSource(source);
            updateLaserViz(source, {}, {}, /*visible=*/false);
        }
    };
    dispatchSide(rightValid, ViroOculus::Controller,     rightPos, rightRot, rightForward);
    dispatchSide(leftValid,  ViroOculus::LeftController, leftPos,  leftRot,  leftForward);

    // Controller meshes follow the grip pose (independent of the aim/beam path
    // above). Hidden automatically when the grip pose action is inactive — i.e.
    // the controller is set down and the hand takes over.
    ++_meshFrame;
    updateControllerMeshViz(ViroOculus::Controller, session, baseSpace, time,
                            _rightGripPoseAction, _rightGripSpace);
    updateControllerMeshViz(ViroOculus::LeftController, session, baseSpace, time,
                            _leftGripPoseAction, _leftGripSpace);

    // ── Gaze — eye tracking where available, head pose everywhere else ─────
    // Eye gaze (located above) feeds the same hit-test/onHover path as the
    // controllers under its own source id, with no laser. onMove here is what
    // seeds and moves an EyeGaze drag when gaze owns select.
    if (gazeLocated) {
        VROInputControllerBase::updateHitNode(ViroOculus::EyeGaze, camera, gazePos, gazeForward);
        VROInputControllerBase::onMove(ViroOculus::EyeGaze, gazePos, gazeRot, gazeForward);
        VROInputControllerBase::processGazeEvent(ViroOculus::EyeGaze);
    } else {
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
            // The palm pinch may come from either hand, so it is not dropped
            // with the left ray.
            notifyMenuButton(edge.second);
        } else {
            const int ray = rayForSource(edge.first);
            if ((ray == ViroOculus::Controller && !rightValid) ||
                (ray == ViroOculus::LeftController && !leftValid)) continue;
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
        // is gone. EyeGaze is excluded too: gaze owns select only with no
        // controller in hand.
        if (edge.second == VROEventDelegate::ClickState::ClickDown &&
            edge.first != ViroOculus::BackButton &&
            edge.first != ViroOculus::YButton &&
            edge.first != ViroOculus::EyeGaze) {
            const bool leftHand = rayForSource(edge.first) == ViroOculus::LeftController;
            triggerHaptic(session, leftHand ? 0 : 1);
        }
    }
    _pendingButtons.clear();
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
                                              bool gazeOwnsSelect, bool (&gazePinchOut)[2],
                                              bool (&gazeHandTrackedOut)[2],
                                              bool &rightAimValidOut,
                                              VROVector3f &rightAimPosOut,
                                              VROQuaternion &rightAimRotOut,
                                              VROVector3f &rightAimForwardOut,
                                              bool &leftAimValidOut,
                                              VROVector3f &leftAimPosOut,
                                              VROQuaternion &leftAimRotOut,
                                              VROVector3f &leftAimForwardOut) {
    rightAimValidOut   = false;
    leftAimValidOut    = false;
    gazePinchOut[0]       = gazePinchOut[1]       = false;
    gazeHandTrackedOut[0] = gazeHandTrackedOut[1] = false;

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

    _handJoints.clear();
    bool menuGesture = false;
    for (int hand = 0; hand < 2; ++hand) {
        const int source = (hand == 0) ? ViroOculus::LeftController : ViroOculus::Controller;
        const int gripSource = (hand == 0) ? ViroOculus::LeftGrip : ViroOculus::RightGrip;
        bool &prevPinch = (hand == 0) ? _prevPinchLeft : _prevPinchRight;
        bool &prevGrab = (hand == 0) ? _prevGrabLeft : _prevGrabRight;
        auto cancelHand = [&]() {
            const auto pinch = updateInputButton(false, false, prevPinch);
            const auto grab = updateInputButton(false, false, prevGrab);
            if (pinch == VROInputButtonEdge::Cancel || grab == VROInputButtonEdge::Cancel) {
                VROInputControllerBase::cancelSource(source);
            }
        };
        XrHandTrackerEXT tracker = (hand == 0) ? _leftHandTracker : _rightHandTracker;
        // Suppress ALL hand input, not just its aim, while this controller owns
        // the side. Holding a controller can otherwise look like a hand pinch
        // and emit a second ClickDown on the same source after trigger release.
        if ((hand == 0 ? skipLeft : skipRight) || !_pfnLocateHandJoints ||
            !_handTrackingEnabled || tracker == XR_NULL_HANDLE) {
            cancelHand();
            continue;
        }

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
            cancelHand();
            continue;
        }

        if (_aimExtEnabled && (aimState.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB)) {
            menuGesture = true;
        }

        // For onHandUpdate: the joints located above, not located again.
        if (_captureHandJoints) {
            _handJoints.setHand(hand, jointLocs);
        }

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

        if (!handAimValid) {
            cancelHand();
            continue;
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
        // Gaze owns select: this hand's pinch feeds the merged EyeGaze edge in
        // onProcess. prevPinch stays false, as the owner rule there requires.
        // A pinch held across the handback to the hand ray stays disarmed
        // until released, so it cannot click a second target.
        bool &pinchArmed = (hand == 0) ? _pinchArmedLeft : _pinchArmedRight;
        if (gazeOwnsSelect) {
            gazeHandTrackedOut[hand] = true;
            gazePinchOut[hand] = pinched;
            pinchArmed = !pinched;
        } else {
            if (!pinchArmed) {
                pinchArmed = !pinched;
                pinched = false;
            }
            if (pinched && !prevPinch)
                queueButtonEvent(source, VROEventDelegate::ClickState::ClickDown);
            else if (!pinched && prevPinch)
                queueButtonEvent(source, VROEventDelegate::ClickState::ClickUp);
            prevPinch = pinched;
        }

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
        if (grabbed && !prevGrab)
            queueButtonEvent(gripSource, VROEventDelegate::ClickState::ClickDown);
        else if (!grabbed && prevGrab)
            queueButtonEvent(gripSource, VROEventDelegate::ClickState::ClickUp);
        prevGrab = grabbed;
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

void VROInputControllerOpenXR::notifyMenuButton(VROEventDelegate::ClickState state,
                                                bool completed) {
    const std::vector<float> noPosition;
    const bool released = state == VROEventDelegate::ClickState::ClickUp;
    for (std::shared_ptr<VROEventDelegate> delegate : _delegates) {
        delegate->onClick(ViroOculus::MenuButton, nullptr, state, noPosition);
        if (completed && released) {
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
    auto presenter = std::make_shared<VROInputPresenterOpenXR>();
    // Nodes only; which GLB fills each one is decided per hand in
    // resolveControllerModel() once that hand's grip pose is active.
    presenter->createControllerMeshNodes(driver);
    return presenter;
}

void VROInputControllerOpenXR::updateControllerMeshViz(int source, XrSession session,
                                                       XrSpace baseSpace, XrTime time,
                                                       XrAction gripPoseAction,
                                                       XrSpace gripSpace) {
    auto presenter = std::dynamic_pointer_cast<VROInputPresenterOpenXR>(getPresenter());
    if (!presenter) return;

    if (!_controllerMeshEnabled ||
        gripSpace == XR_NULL_HANDLE || gripPoseAction == XR_NULL_HANDLE) {
        presenter->updateControllerMesh(source, {}, {}, false);
        return;
    }

    // A controller that is set down (or replaced by hand tracking) reports its
    // grip pose action inactive — hide the mesh within the frame.
    XrActionStateGetInfo getInfo = { XR_TYPE_ACTION_STATE_GET_INFO };
    getInfo.action = gripPoseAction;
    XrActionStatePose poseState = { XR_TYPE_ACTION_STATE_POSE };
    if (XR_FAILED(xrGetActionStatePose(session, &getInfo, &poseState)) ||
        poseState.isActive == XR_FALSE) {
        presenter->updateControllerMesh(source, {}, {}, false);
        return;
    }

    // A hand-tracking profile can drive the grip pose too; no controller is in
    // that hand, so draw none.
    const int hand = (source == ViroOculus::LeftController) ? 0 : 1;
    if (_handProfileBound[hand]) {
        presenter->updateControllerMesh(source, {}, {}, false);
        return;
    }

    // Hidden until this hand has a model: never flash the fallback mesh while
    // the runtime model is still being fetched.
    resolveControllerModel(hand, source, presenter);
    if (!_controllerModel[hand]->hasModel) {
        presenter->updateControllerMesh(source, {}, {}, false);
        return;
    }

    // XR_FB_render_model controller models have their origin at the grip pose,
    // as does the fallback GLB, so the grip pose places either one directly.
    XrSpaceLocation loc = { XR_TYPE_SPACE_LOCATION };
    if (XR_FAILED(xrLocateSpace(gripSpace, baseSpace, time, &loc)) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
        presenter->updateControllerMesh(source, {}, {}, false);
        return;
    }

    presenter->updateControllerMesh(source, xrVec3ToVRO(loc.pose.position),
                                    xrQuatToVRO(loc.pose.orientation), true);
}

// ──────────────────────────────────────────────────────────────────────────────
// Controller models (XR_FB_render_model → fallback GLB)
// ──────────────────────────────────────────────────────────────────────────────

namespace {
// ~1 s at 72-90 Hz between attempts while a model is unavailable or failing.
constexpr uint64_t kModelRetryFrames = 90;
// Hard failures (not "unavailable") before a hand gives up on the runtime model.
constexpr uint8_t  kMaxModelFailures = 3;
// ~8 s at 72-90 Hz of "unavailable" with an active grip pose before the hand
// shows the fallback mesh (it keeps polling for the runtime model).
constexpr uint64_t kMaxUnavailableFrames = 640;

const char *handName(int hand) { return hand == 0 ? "left" : "right"; }
}  // namespace

bool VROInputControllerOpenXR::initRenderModels(XrInstance instance, XrSession session) {
    auto models = std::unique_ptr<VROOpenXRRenderModels>(new VROOpenXRRenderModels());
    if (!models->init(instance, session)) {
        return false;
    }
    _renderModels = std::move(models);
    ALOGI("XR_FB_render_model enabled; controller models come from the runtime");
    return true;
}

void VROInputControllerOpenXR::destroyRenderModels() {
    if (_renderModels) {
        _renderModels->invalidate();
    }
}

void VROInputControllerOpenXR::applyFallbackModel(
        const std::shared_ptr<ControllerModelState> &state, int hand, int source,
        const char *reason, const std::shared_ptr<VROInputPresenterOpenXR> &presenter) {
    state->phase    = ControllerModelState::Phase::Fallback;
    state->recheck  = false;
    state->fallbackUpgradable = false;
    state->hasModel = true;
    const std::string path = VROInputPresenterOpenXR::fallbackControllerGlbPath(source);
    ALOGI("[XR-DIAG] controller model: neutral fallback %s for %s (%s)", path.c_str(),
          handName(hand), reason);
    presenter->loadControllerMeshFile(source, path, nullptr);
}

void VROInputControllerOpenXR::onRuntimeModelFailure(
        const std::shared_ptr<ControllerModelState> &state, int hand, int source,
        const char *reason, const std::shared_ptr<VROInputPresenterOpenXR> &presenter) {
    ++state->loadFailures;
    ALOGW("controller model: %s runtime model failed (%s), attempt %u/%u", handName(hand),
          reason, (unsigned)state->loadFailures, (unsigned)kMaxModelFailures);
    if (state->loadFailures >= kMaxModelFailures && presenter) {
        applyFallbackModel(state, hand, source, "runtime model kept failing", presenter);
        return;
    }
    state->phase      = ControllerModelState::Phase::Unresolved;
    state->key        = XR_NULL_RENDER_MODEL_KEY_FB;
    state->hasModel   = false;
    state->retryLater = true;
}

void VROInputControllerOpenXR::resolveControllerModel(
        int hand, int source, const std::shared_ptr<VROInputPresenterOpenXR> &presenter) {
    using Phase = ControllerModelState::Phase;
    std::shared_ptr<ControllerModelState> statePtr = _controllerModel[hand];
    ControllerModelState &state = *statePtr;

    if (state.retryLater) {
        state.retryLater       = false;
        state.nextAttemptFrame = _meshFrame + kModelRetryFrames;
    }
    if (state.phase == Phase::Loading) return;
    if (state.phase == Phase::Fallback && !state.fallbackUpgradable) return;
    if (state.phase == Phase::Runtime && !state.recheck) return;
    if (_meshFrame < state.nextAttemptFrame) return;

    if (!_renderModels) {
        applyFallbackModel(statePtr, hand, source, "XR_FB_render_model not enabled", presenter);
        return;
    }
    const auto rmHand = (hand == 0) ? VROOpenXRRenderModels::Hand::Left
                                    : VROOpenXRRenderModels::Hand::Right;
    switch (_renderModels->pathState(rmHand)) {
        case VROOpenXRRenderModels::PathState::Unknown:
            state.nextAttemptFrame = _meshFrame + kModelRetryFrames;  // enumeration failed; retry
            return;
        case VROOpenXRRenderModels::PathState::NotListed:
            applyFallbackModel(statePtr, hand, source,
                               "runtime lists no controller render model (Quest: is com.oculus.permission.RENDER_MODEL declared?)",
                               presenter);
            return;
        case VROOpenXRRenderModels::PathState::Listed:
            break;
    }

    const VROOpenXRRenderModels::Properties props = _renderModels->getProperties(rmHand);
    if (props.result == XR_RENDER_MODEL_UNAVAILABLE_FB ||
        (props.result == XR_SUCCESS && props.key == XR_NULL_RENDER_MODEL_KEY_FB)) {
        // No device behind the path yet. Keep what is shown (nothing, or the
        // model of the controller that was there) and ask again later.
        state.nextAttemptFrame = _meshFrame + kModelRetryFrames;
        if (!state.loggedUnavailable) {
            state.loggedUnavailable     = true;
            state.unavailableSinceFrame = _meshFrame;
            ALOGI("[XR-DIAG] controller model: %s unavailable from runtime, retrying",
                  VROOpenXRRenderModels::pathString(rmHand));
        }
        if (state.phase == Phase::Unresolved && !state.hasModel &&
            _meshFrame - state.unavailableSinceFrame >= kMaxUnavailableFrames) {
            ALOGW("controller model: %s still unavailable with the controller tracked. "
                  "Quest apps need com.oculus.permission.RENDER_MODEL and the "
                  "com.oculus.feature.RENDER_MODEL feature in their manifest for "
                  "XR_FB_render_model; using the fallback mesh and polling on",
                  VROOpenXRRenderModels::pathString(rmHand));
            applyFallbackModel(statePtr, hand, source,
                               "runtime model unavailable; RENDER_MODEL permission declared?",
                               presenter);
            state.fallbackUpgradable = true;
            state.nextAttemptFrame   = _meshFrame + kModelRetryFrames;
        }
        return;
    }
    if (XR_FAILED(props.result)) {
        if (state.phase == Phase::Runtime) {
            state.recheck = false;  // keep the model already loaded
            return;
        }
        if (state.phase == Phase::Fallback) {
            state.fallbackUpgradable = false;  // keep the fallback; stop polling
            return;
        }
        char reason[64];
        snprintf(reason, sizeof(reason), "xrGetRenderModelPropertiesFB: %d", (int)props.result);
        if (props.result == XR_ERROR_PATH_INVALID || props.result == XR_ERROR_PATH_UNSUPPORTED) {
            applyFallbackModel(statePtr, hand, source, reason, presenter);  // no model for this path
        } else {
            onRuntimeModelFailure(statePtr, hand, source, reason, presenter);  // maybe transient
        }
        return;
    }

    state.recheck            = false;
    state.loggedUnavailable  = false;
    state.fallbackUpgradable = false;
    if (state.phase == Phase::Runtime && props.key == state.key) return;

    if (_renderModelCacheDir.empty()) {
        _renderModelCacheDir = VROOpenXRCacheDirectory();
    }

    // Load off the render thread (the spec allows xrLoadRenderModelFB to be
    // slow), then hand the file to the presenter back on the render thread. The
    // hand keeps showing its current model, if any, until the new one arrives.
    state.phase = Phase::Loading;
    state.key   = props.key;
    const uint32_t generation = ++state.generation;
    const char *rmPath = VROOpenXRRenderModels::pathString(rmHand);
    ALOGI("controller model: loading %s \"%s\" (key %llu, v%u, flags 0x%llx)", rmPath,
          props.modelName.c_str(), (unsigned long long)props.key, (unsigned)props.version,
          (unsigned long long)props.flags);

    std::shared_ptr<VROOpenXRRenderModelLoader> loader = _renderModels->loader();
    std::weak_ptr<VROInputPresenterOpenXR> weakPresenter = presenter;
    const std::string cacheDir = _renderModelCacheDir;
    const XrRenderModelKeyFB key = props.key;
    const uint32_t version = props.version;
    VROPlatformDispatchAsyncBackground(
        [loader, weakPresenter, statePtr, cacheDir, key, version, generation, hand, source,
         rmPath] {
        XrResult result = XR_SUCCESS;
        const std::vector<uint8_t> glb = loader->load(key, &result);
        const bool basisu = VROOpenXRRenderModels::usesBasisuTextures(glb);
        const std::string file = glb.empty()
            ? std::string()
            : VROOpenXRRenderModels::writeModelFile(cacheDir, key, version, glb);

        VROPlatformDispatchAsyncRenderer(
            [weakPresenter, statePtr, file, key, generation, hand, source, rmPath, result,
             basisu] {
            if (statePtr->generation != generation) return;  // superseded by a newer load
            std::shared_ptr<VROInputPresenterOpenXR> p = weakPresenter.lock();
            if (file.empty()) {
                if (result == XR_RENDER_MODEL_UNAVAILABLE_FB) {
                    // Controller went away between properties and load: not a failure.
                    statePtr->phase      = ControllerModelState::Phase::Unresolved;
                    statePtr->key        = XR_NULL_RENDER_MODEL_KEY_FB;
                    statePtr->retryLater = true;
                    return;
                }
                char reason[64];
                snprintf(reason, sizeof(reason),
                         result == XR_SUCCESS ? "cache write failed" : "xrLoadRenderModelFB: %d",
                         (int)result);
                onRuntimeModelFailure(statePtr, hand, source, reason, p);
                return;
            }
            if (!p) return;
            statePtr->phase    = ControllerModelState::Phase::Runtime;
            statePtr->hasModel = true;
            p->loadControllerMeshFile(source, file,
                [weakPresenter, statePtr, generation, hand, source](bool ok) {
                    if (ok || statePtr->generation != generation) {
                        if (ok) statePtr->loadFailures = 0;
                        return;
                    }
                    onRuntimeModelFailure(statePtr, hand, source, "glTF parse failed",
                                          weakPresenter.lock());
                });
            ALOGI("[XR-DIAG] controller model: runtime render model %s (key %llu)%s", rmPath,
                  (unsigned long long)key,
                  basisu ? " [KHR_texture_basisu: per-image decode result in the glTF loader log]" : "");
        });
    });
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
    presenter->updateAimRay(source, origin, hitPoint, true /* visible */,
                            hit && !hit->isBackgroundHit());
}
