// VROHandJointsFrame.h
// ViroRenderer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#ifndef VROHANDJOINTSFRAME_H
#define VROHANDJOINTSFRAME_H

#include <openxr/openxr.h>

/*
 One frame of both hands' joints, filled by VROInputControllerOpenXR on the
 render thread. Used on Android by VROHandUpdateOpenXR; the input controller
 also builds on hosts without JNI.
 */
struct VROHandJointsFrame {
    // XR_HAND_JOINT_WRIST_EXT through XR_HAND_JOINT_LITTLE_TIP_EXT.
    static constexpr int kJointCount     = XR_HAND_JOINT_COUNT_EXT - 1;
    static constexpr int kFloatsPerJoint = 4;  // x, y, z, radius
    static constexpr int kFloatsPerHand  = kJointCount * kFloatsPerJoint;

    bool  tracked[2] = { false, false };       // 0 = left, 1 = right
    float joints[2][kFloatsPerHand] = {};

    void clear() { tracked[0] = tracked[1] = false; }

    void setHand(int hand, const XrHandJointLocationEXT *locations) {
        float *out = joints[hand];
        for (int j = 0; j < kJointCount; ++j) {
            const XrHandJointLocationEXT &location = locations[XR_HAND_JOINT_WRIST_EXT + j];
            out[0] = location.pose.position.x;
            out[1] = location.pose.position.y;
            out[2] = location.pose.position.z;
            out[3] = location.radius;
            out += kFloatsPerJoint;
        }
        tracked[hand] = true;
    }
};

#endif  // VROHANDJOINTSFRAME_H
