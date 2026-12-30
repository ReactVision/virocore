// VROHandJointsOpenXR.h
// ViroRenderer
//
// Per-frame hand joint poses for the app, read through XR_EXT_hand_tracking.
//
// The renderer calls update() once per rendered frame, after input, with the
// frame's base space and predicted display time. It locates both hands with
// xrLocateHandJointsEXT using the trackers VROInputControllerOpenXR already
// created with xrCreateHandTrackerEXT (XR_HAND_JOINT_SET_DEFAULT_EXT). Both
// are in the OpenXR 1.1 specification, extension XR_EXT_hand_tracking:
//   https://registry.khronos.org/OpenXR/specs/1.1/html/xrspec.html#XR_EXT_hand_tracking
//   anchors #xrLocateHandJointsEXT, #XrHandJointLocationsEXT, #XrHandJointEXT
// It packs the result into a fixed float buffer that is
// reused every frame. Nothing here allocates after construction, and nothing
// here touches JNI, so the packing runs in a host test.
//
// Buffer layout, kFloatsPerHand floats per hand, left hand first:
//   [0]                     1 when XrHandJointLocationsEXT::isActive, else 0
//   [1 + j * 9 + 0..2]      joint j position x, y, z (metres, base space)
//   [1 + j * 9 + 3..6]      joint j orientation x, y, z, w
//   [1 + j * 9 + 7]         joint j radius (metres)
//   [1 + j * 9 + 8]         joint j XrSpaceLocationFlags (exact as a float)
// for j in 0 .. XR_HAND_JOINT_COUNT_EXT - 1, in XrHandJointEXT order (palm,
// wrist, thumb metacarpal ... little tip). An inactive hand has every joint
// zeroed. com.viro.core.ViroViewOpenXR.HandJoints mirrors these constants.

#pragma once

#include <openxr/openxr.h>

class VROHandJointsOpenXR {
public:
    static constexpr int kFloatsPerJoint = 9;
    static constexpr int kJointCount     = XR_HAND_JOINT_COUNT_EXT;  // 26, XR_HAND_JOINT_SET_DEFAULT_EXT
    static constexpr int kFloatsPerHand  = 1 + kJointCount * kFloatsPerJoint;
    static constexpr int kFloatCount     = 2 * kFloatsPerHand;

    /*
     Copy one hand's located joints into out[0 .. kFloatsPerHand). An inactive
     hand, or a jointCount other than kJointCount, packs as all zeros.
     */
    static void packHand(const XrHandJointLocationsEXT &locations, float *out);

    /*
     The trackers belong to VROInputControllerOpenXR, which destroys them; this
     only reads joints through them. Either may be XR_NULL_HANDLE, in which
     case that hand always reports inactive.
     */
    void init(PFN_xrLocateHandJointsEXT locateHandJoints,
              XrHandTrackerEXT leftTracker, XrHandTrackerEXT rightTracker);

    /*
     Locate both hands at `time` in `baseSpace` and repack the buffer. Returns
     true when the frame should be reported: at least one hand is active, or
     both just became inactive (reported once, so a listener sees the hands
     go). Returns false while both hands stay inactive.
     */
    bool update(XrSpace baseSpace, XrTime time);

    /* Forget the last state, so the next update() with no hands is not reported. */
    void reset() { _wasActive = false; }

    const float *data() const { return _buffer; }

private:
    void locateHand(XrHandTrackerEXT tracker, XrSpace baseSpace, XrTime time, float *out);

    PFN_xrLocateHandJointsEXT _pfnLocateHandJoints = nullptr;
    XrHandTrackerEXT _trackers[2] = { XR_NULL_HANDLE, XR_NULL_HANDLE };
    XrHandJointLocationEXT _joints[kJointCount];
    float _buffer[kFloatCount] = {};
    bool _wasActive = false;
};
