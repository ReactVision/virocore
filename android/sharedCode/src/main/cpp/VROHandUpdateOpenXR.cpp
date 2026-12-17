// VROHandUpdateOpenXR.cpp
// ViroRenderer
//
// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

#include "VROHandUpdateOpenXR.h"
#include <android/log.h>
#include "VROPlatformUtil.h"

#define LOG_TAG "VROHandUpdateOpenXR"
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

static constexpr XrTime kSendIntervalNs = (XrTime) (1e9 / VROHandUpdateOpenXR::kRate);

void VROHandJointsFrame::setHand(int hand, const XrHandJointLocationEXT *locations) {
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

void VROHandUpdateOpenXR::onFrame(const VROHandJointsFrame &frame, XrTime time) {
    if (!_enabled.load()) {
        _wasEnabled = false;
        return;
    }
    if (!_wasEnabled) {
        _wasEnabled  = true;
        _sentAnyHand = false;
        _nextSendAt  = time;
    }

    // Once the hands are gone and an update has said so, nothing until one is back.
    bool anyHand = frame.tracked[0] || frame.tracked[1];
    if (!anyHand && !_sentAnyHand) {
        return;
    }
    if (time < _nextSendAt) {
        return;
    }
    // Steps of the interval, not of the frame that crossed it, so the rate
    // averages kRate at 72, 90 or 120 Hz. After a gap it restarts from now.
    _nextSendAt += kSendIntervalNs;
    if (_nextSendAt <= time) {
        _nextSendAt = time + kSendIntervalNs;
    }
    _sentAnyHand = anyHand;

    bool post = false;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_view == nullptr) {
            return;
        }
        _pending = frame;
        post = !_deliveryPosted;
        _deliveryPosted = true;
    }
    if (post) {
        std::weak_ptr<VROHandUpdateOpenXR> self_w = shared_from_this();
        VROPlatformDispatchAsyncApplication([self_w]() {
            std::shared_ptr<VROHandUpdateOpenXR> self = self_w.lock();
            if (self) {
                self->deliver();
            }
        });
    }
}

void VROHandUpdateOpenXR::deliver() {
    JNIEnv *env = VROPlatformGetJNIEnv();
    if (env == nullptr) {
        return;
    }

    VROHandJointsFrame frame;
    jobject view = nullptr;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _deliveryPosted = false;
        if (_view == nullptr || !_enabled.load()) {
            return;
        }
        frame = _pending;
        view  = env->NewLocalRef(_view);
    }
    if (view == nullptr) {
        return;
    }

    jclass cls = env->GetObjectClass(view);
    jmethodID method = env->GetMethodID(cls, "onNativeHandUpdate", "([F[F)V");
    env->DeleteLocalRef(cls);
    if (method == nullptr) {
        env->ExceptionClear();
        ALOGW("ViroViewOpenXR.onNativeHandUpdate not found; hand updates are not delivered");
        env->DeleteLocalRef(view);
        return;
    }

    jfloatArray hands[2] = { nullptr, nullptr };
    bool built = true;
    for (int hand = 0; hand < 2 && built; ++hand) {
        if (!frame.tracked[hand]) {
            continue;
        }
        hands[hand] = env->NewFloatArray(VROHandJointsFrame::kFloatsPerHand);
        if (hands[hand] == nullptr) {
            env->ExceptionClear();  // out of memory: skip this update
            built = false;
            break;
        }
        env->SetFloatArrayRegion(hands[hand], 0, VROHandJointsFrame::kFloatsPerHand,
                                 frame.joints[hand]);
    }
    if (built) {
        env->CallVoidMethod(view, method, hands[0], hands[1]);
    }

    for (jfloatArray array : hands) {
        if (array != nullptr) {
            env->DeleteLocalRef(array);
        }
    }
    env->DeleteLocalRef(view);
}

void VROHandUpdateOpenXR::detach() {
    std::lock_guard<std::mutex> lock(_mutex);
    _view = nullptr;
}
