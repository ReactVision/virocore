// VROHandJointsOpenXR.cpp
// ViroRenderer

#include "VROHandJointsOpenXR.h"

#include <cstring>

void VROHandJointsOpenXR::packHand(const XrHandJointLocationsEXT &locations, float *out) {
    std::memset(out, 0, sizeof(float) * kFloatsPerHand);
    if (!locations.isActive || locations.jointCount != (uint32_t)kJointCount ||
        locations.jointLocations == nullptr) {
        return;
    }
    out[0] = 1.0f;
    for (int j = 0; j < kJointCount; ++j) {
        const XrHandJointLocationEXT &joint = locations.jointLocations[j];
        float *o = out + 1 + j * kFloatsPerJoint;
        o[0] = joint.pose.position.x;
        o[1] = joint.pose.position.y;
        o[2] = joint.pose.position.z;
        o[3] = joint.pose.orientation.x;
        o[4] = joint.pose.orientation.y;
        o[5] = joint.pose.orientation.z;
        o[6] = joint.pose.orientation.w;
        o[7] = joint.radius;
        // The four defined XrSpaceLocationFlags bits fit a float exactly.
        o[8] = (float)(joint.locationFlags & 0xF);
    }
}

void VROHandJointsOpenXR::init(PFN_xrLocateHandJointsEXT locateHandJoints,
                               XrHandTrackerEXT leftTracker, XrHandTrackerEXT rightTracker) {
    _pfnLocateHandJoints = locateHandJoints;
    _trackers[0] = leftTracker;
    _trackers[1] = rightTracker;
    _wasActive = false;
}

void VROHandJointsOpenXR::locateHand(XrHandTrackerEXT tracker, XrSpace baseSpace,
                                     XrTime time, float *out) {
    XrHandJointLocationsEXT locations{};
    locations.type           = XR_TYPE_HAND_JOINT_LOCATIONS_EXT;
    locations.jointCount     = kJointCount;
    locations.jointLocations = _joints;

    if (_pfnLocateHandJoints == nullptr || tracker == XR_NULL_HANDLE) {
        packHand(locations, out);  // isActive is XR_FALSE: packs zeros
        return;
    }

    XrHandJointsLocateInfoEXT info{};
    info.type      = XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT;
    info.baseSpace = baseSpace;
    info.time      = time;
    if (XR_FAILED(_pfnLocateHandJoints(tracker, &info, &locations))) {
        locations.isActive = XR_FALSE;
    }
    packHand(locations, out);
}

bool VROHandJointsOpenXR::update(XrSpace baseSpace, XrTime time) {
    locateHand(_trackers[0], baseSpace, time, _buffer);
    locateHand(_trackers[1], baseSpace, time, _buffer + kFloatsPerHand);
    const bool active = _buffer[0] != 0.0f || _buffer[kFloatsPerHand] != 0.0f;
    const bool report = active || _wasActive;
    _wasActive = active;
    return report;
}
