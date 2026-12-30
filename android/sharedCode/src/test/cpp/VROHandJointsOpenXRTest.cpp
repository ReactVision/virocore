#include "VROHandJointsOpenXR.h"
#include <cassert>
#include <cstdint>

// Host-only test against the checked-in OpenXR headers, run by the "OpenXR
// binding host tests" step in .github/workflows/pull-request.yml with
// -std=c++14 -Wall -Wextra -Werror. A fake xrLocateHandJointsEXT stands in
// for the runtime.

namespace {

bool gLeftActive  = false;
bool gRightActive = false;
XrResult gResult  = XR_SUCCESS;

XrHandTrackerEXT tracker(uintptr_t value) { return reinterpret_cast<XrHandTrackerEXT>(value); }

XRAPI_ATTR XrResult XRAPI_CALL fakeLocate(XrHandTrackerEXT handTracker,
                                          const XrHandJointsLocateInfoEXT *info,
                                          XrHandJointLocationsEXT *locations) {
    assert(info->type == XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT);
    assert(locations->jointCount == XR_HAND_JOINT_COUNT_EXT);
    const bool left = handTracker == tracker(1);
    locations->isActive = (left ? gLeftActive : gRightActive) ? XR_TRUE : XR_FALSE;
    for (uint32_t j = 0; j < locations->jointCount; ++j) {
        XrHandJointLocationEXT &joint = locations->jointLocations[j];
        const float base = (left ? 100.0f : 200.0f) + (float)j;
        joint.pose.position    = { base, base + 0.25f, base + 0.5f };
        joint.pose.orientation = { 0.0f, 0.0f, 0.0f, 1.0f };
        joint.radius           = 0.01f * (float)(j + 1);
        joint.locationFlags    = XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                 XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                                 XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    }
    return gResult;
}

const float *joint(const float *hand, int j) {
    return hand + 1 + j * VROHandJointsOpenXR::kFloatsPerJoint;
}

}  // namespace

int main() {
    static_assert(VROHandJointsOpenXR::kJointCount == 26, "XR_HAND_JOINT_SET_DEFAULT_EXT has 26 joints");
    static_assert(VROHandJointsOpenXR::kFloatsPerHand == 235, "layout mirrored in ViroViewOpenXR.HandJoints");

    VROHandJointsOpenXR joints;
    joints.init(&fakeLocate, tracker(1), tracker(2));
    const float *left  = joints.data();
    const float *right = joints.data() + VROHandJointsOpenXR::kFloatsPerHand;

    // No hands, never seen: nothing to report.
    assert(!joints.update(XR_NULL_HANDLE, 1));

    // Right hand only: reported, left packed as zeros.
    gRightActive = true;
    assert(joints.update(XR_NULL_HANDLE, 2));
    assert(left[0] == 0.0f && joint(left, XR_HAND_JOINT_WRIST_EXT)[0] == 0.0f);
    assert(right[0] == 1.0f);
    const float *tip = joint(right, XR_HAND_JOINT_INDEX_TIP_EXT);
    assert(tip[0] == 200.0f + XR_HAND_JOINT_INDEX_TIP_EXT);
    assert(tip[1] == 200.25f + XR_HAND_JOINT_INDEX_TIP_EXT);
    assert(tip[2] == 200.5f + XR_HAND_JOINT_INDEX_TIP_EXT);
    assert(tip[6] == 1.0f);
    assert(tip[7] == 0.01f * (float)(XR_HAND_JOINT_INDEX_TIP_EXT + 1));
    assert(tip[8] == (float)(XR_SPACE_LOCATION_POSITION_VALID_BIT |
                             XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                             XR_SPACE_LOCATION_POSITION_TRACKED_BIT));

    // Both hands go: reported once so a listener can clear them, then quiet.
    gRightActive = false;
    assert(joints.update(XR_NULL_HANDLE, 3));
    assert(right[0] == 0.0f && joint(right, XR_HAND_JOINT_INDEX_TIP_EXT)[0] == 0.0f);
    assert(!joints.update(XR_NULL_HANDLE, 4));

    // A failed locate counts as an inactive hand, even if isActive came back set.
    gLeftActive = true;
    gResult = XR_ERROR_TIME_INVALID;
    assert(!joints.update(XR_NULL_HANDLE, 5));
    assert(left[0] == 0.0f);
    gResult = XR_SUCCESS;
    assert(joints.update(XR_NULL_HANDLE, 6));
    assert(left[0] == 1.0f && joint(left, XR_HAND_JOINT_PALM_EXT)[0] == 100.0f);

    // reset() forgets the hands, so going quiet afterwards is not reported.
    joints.reset();
    gLeftActive = false;
    assert(!joints.update(XR_NULL_HANDLE, 7));

    // Without trackers (hand tracking unavailable) both hands stay inactive.
    VROHandJointsOpenXR none;
    none.init(nullptr, XR_NULL_HANDLE, XR_NULL_HANDLE);
    gLeftActive = gRightActive = true;
    assert(!none.update(XR_NULL_HANDLE, 8));
    return 0;
}
