// VROHandUpdateOpenXR.h
// ViroRenderer
//
// Hand joints for ViroViewOpenXR's HandUpdateListener (ViroReact's
// onHandUpdate). The input controller already locates both hands' joints each
// frame for pinch and grab; while this is enabled it copies them into a
// VROHandJointsFrame, and this class passes some of those frames to Java.
//
// Off until enabled, and then nothing is copied or sent. While on:
//   - at most kRate updates a second, whatever the display rate;
//   - nothing while neither hand is tracked, after one update saying so;
//   - the render thread only copies the frame into a mailbox under a lock and,
//     if no delivery is pending, posts one to the application thread. A frame
//     that arrives while one is pending replaces it, so a busy application
//     thread gets the newest frame and never a backlog;
//   - the application thread builds the Java arrays and calls
//     ViroViewOpenXR.onNativeHandUpdate(float[] left, float[] right).
//
// Each hand is kJointCount joints in XR_EXT_hand_tracking order from the
// wrist (the palm is left out), each x, y, z (metres, scene coordinates) and
// radius: kFloatsPerHand floats. A hand that is not tracked is null.
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#ifndef ANDROID_VROHANDUPDATEOPENXR_H
#define ANDROID_VROHANDUPDATEOPENXR_H

#include <atomic>
#include <memory>
#include <mutex>
#include <jni.h>
#include <openxr/openxr.h>

/*
 One frame of both hands' joints, filled by VROInputControllerOpenXR on the
 render thread.
 */
struct VROHandJointsFrame {
    // XR_HAND_JOINT_WRIST_EXT through XR_HAND_JOINT_LITTLE_TIP_EXT.
    static constexpr int kJointCount     = XR_HAND_JOINT_COUNT_EXT - 1;
    static constexpr int kFloatsPerJoint = 4;  // x, y, z, radius
    static constexpr int kFloatsPerHand  = kJointCount * kFloatsPerJoint;

    bool  tracked[2] = { false, false };       // 0 = left, 1 = right
    float joints[2][kFloatsPerHand] = {};

    void clear() { tracked[0] = tracked[1] = false; }
    void setHand(int hand, const XrHandJointLocationEXT *locations);
};

class VROHandUpdateOpenXR : public std::enable_shared_from_this<VROHandUpdateOpenXR> {
public:
    static constexpr double kRate = 30.0;  // updates a second, at most

    /*
     view is a global reference to the ViroViewOpenXR; it stays owned by the
     caller, who must call detach() before deleting it.
     */
    VROHandUpdateOpenXR(jobject view) : _view(view) {}

    // Any thread.
    void setEnabled(bool enabled) { _enabled.store(enabled); }
    bool isEnabled() const { return _enabled.load(); }

    // Render thread, once a frame after the input controller has run.
    void onFrame(const VROHandJointsFrame &frame, XrTime time);

    // The renderer is going away: drop the view and deliver nothing more.
    void detach();

private:
    void deliver();  // application thread

    std::atomic<bool> _enabled { false };

    // Shared by the render and application threads.
    std::mutex         _mutex;
    jobject            _view = nullptr;
    VROHandJointsFrame _pending;
    bool               _deliveryPosted = false;

    // Render thread only.
    bool   _wasEnabled  = false;
    bool   _sentAnyHand = false;
    XrTime _nextSendAt  = 0;
};

#endif  // ANDROID_VROHANDUPDATEOPENXR_H
