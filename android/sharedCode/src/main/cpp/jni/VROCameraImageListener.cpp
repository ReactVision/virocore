//
//  Created by Raj Advani on 7/7/18.
//  Copyright © 2018 Viro Media. All rights reserved.
//
//  Permission is hereby granted, free of charge, to any person obtaining
//  a copy of this software and associated documentation files (the
//  "Software"), to deal in the Software without restriction, including
//  without limitation the rights to use, copy, modify, merge, publish,
//  distribute, sublicense, and/or sell copies of the Software, and to
//  permit persons to whom the Software is furnished to do so, subject to
//  the following conditions:
//
//  The above copyright notice and this permission notice shall be included
//  in all copies or substantial portions of the Software.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
//  CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
//  TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//  SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

#include "VROCameraImageListener.h"
#include "arcore/VROARCameraARCore.h"
#include "VROPlatformUtil.h"
#include "VROSceneRendererARCore.h"
#include "VROSceneController.h"
#include "VROTime.h"
#include <algorithm>
#include <cstring>

// The render thread only copies the camera planes (a few MB of memcpy) and only when
// the previous frame has reached the Java listener; the conversion to rotated RGBA runs
// on a background thread and the listener is still called on the application thread.

static const double kCameraImageLogIntervalMs = 10000;

VROCameraImageDelivery::VROCameraImageDelivery(VRO_OBJECT listener_j) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    listener_w = VRO_NEW_WEAK_GLOBAL_REF(listener_j);
    jclass cls = env->GetObjectClass(listener_j);
    readyMethod = env->GetMethodID(cls, "isReadyForCameraImage", "()Z");
    if (!readyMethod) {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
}

static bool isListenerReady(VROCameraImageDelivery &d) {
    if (!d.readyMethod) {
        return true;
    }
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_OBJECT listener = VRO_NEW_LOCAL_REF(d.listener_w);
    if (VRO_IS_OBJECT_NULL(listener)) {
        return false;
    }
    bool ready = env->CallBooleanMethod(listener, d.readyMethod);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        ready = true;
    }
    VRO_DELETE_LOCAL_REF(listener);
    return ready;
}

VROCameraImageDelivery::~VROCameraImageDelivery() {
    VRO_ENV env = VROPlatformGetJNIEnv();
    VRO_DELETE_WEAK_GLOBAL_REF(listener_w);
    if (rgbaBuffer) {
        VRO_DELETE_GLOBAL_REF(rgbaBuffer);
    }
    free(rgba);
}

static void convertAndDeliver(std::shared_ptr<VROCameraImageDelivery> d) {
    VRO_ENV env = VROPlatformGetJNIEnv();
    int length = d->width * d->height * 4;
    if (!d->rgbaBuffer || d->rgbaCapacity < length) {
        if (d->rgbaBuffer) {
            VRO_DELETE_GLOBAL_REF(d->rgbaBuffer);
        }
        free(d->rgba);
        d->rgbaBuffer = nullptr;
        d->rgbaCapacity = 0;
        d->rgba = (uint8_t *) malloc(length);
        jobject buffer = d->rgba ? env->NewDirectByteBuffer(d->rgba, length) : nullptr;
        if (!buffer) {
            env->ExceptionClear();
            free(d->rgba);
            d->rgba = nullptr;
            d->inFlight = false;
            return;
        }
        d->rgbaCapacity = length;
        d->rgbaBuffer = VRO_NEW_GLOBAL_REF(buffer);
        VRO_DELETE_LOCAL_REF(buffer);
    }

    double start = VROTimeCurrentMillis();
    switch ((VROARDisplayRotation) d->rotation) {
        case VROARDisplayRotation::R0:
            VROYuvImageConverter::convertImage90(d->planes, d->rgba);
            break;
        case VROARDisplayRotation::R90:
            VROYuvImageConverter::convertImage(d->planes, d->rgba);
            break;
        case VROARDisplayRotation::R180:
            VROYuvImageConverter::convertImage270(d->planes, d->rgba);
            break;
        case VROARDisplayRotation::R270:
            VROYuvImageConverter::convertImage180(d->planes, d->rgba);
            break;
    }
    d->convertMs += VROTimeCurrentMillis() - start;

    VROPlatformDispatchAsyncApplication([d] {
        VRO_ENV env = VROPlatformGetJNIEnv();
        VRO_OBJECT listener = VRO_NEW_LOCAL_REF(d->listener_w);
        if (VRO_IS_OBJECT_NULL(listener)) {
            d->inFlight = false;
            return;
        }
        VRO_OBJECT intrinsics = VROPlatformConstructHostObject("com/viro/core/CameraIntrinsics", "(FFFF)V",
                                                               d->fx, d->fy, d->cx, d->cy);
        VROPlatformCallHostObjectFunction(d->rgbaBuffer, "rewind", "()Ljava/nio/Buffer;");
        VROPlatformCallHostObjectFunction(d->rgbaBuffer, "limit", "(I)Ljava/nio/Buffer;", d->width * d->height * 4);
        VROPlatformCallHostFunction(listener, "onCameraImageUpdated",
                                    "(Ljava/nio/ByteBuffer;IILcom/viro/core/CameraIntrinsics;IIII)V",
                                    d->rgbaBuffer, d->width, d->height, intrinsics,
                                    d->cropLeft, d->cropTop, d->cropWidth, d->cropHeight);
        VRO_DELETE_LOCAL_REF(intrinsics);
        VRO_DELETE_LOCAL_REF(listener);

        d->framesDelivered++;
        double now = VROTimeCurrentMillis();
        if (d->lastLogMs < 0) {
            d->lastLogMs = now;
        } else if (now - d->lastLogMs >= kCameraImageLogIntervalMs) {
            d->lastLogMs = now;
            pinfo("Camera image listener: %d frames delivered, %d skipped while one was in flight, "
                  "%d while the listener was not ready, %.1f ms a conversion",
                  d->framesDelivered, d->framesSkipped, d->framesNotReady, d->convertMs / d->framesDelivered);
        }
        d->inFlight = false;
    });
}

// +---------------------------------------------------------------------------+
// | Camera Image Frame Listener
// +---------------------------------------------------------------------------+

void VROCameraImageFrameListener::onFrameWillRender(const VRORenderContext &context) {
    std::shared_ptr<VROSceneRendererARCore> renderer = _renderer.lock();
    if (!renderer) {
        return;
    }
    std::shared_ptr<VROSceneController> sceneController = renderer->getSceneController();
    if (!sceneController) {
        return;
    }
    std::shared_ptr<VROARScene> scene = std::dynamic_pointer_cast<VROARScene>(sceneController->getScene());
    if (!scene) {
        return;
    }
    std::shared_ptr<VROARSessionARCore> session = std::dynamic_pointer_cast<VROARSessionARCore>(scene->getARSession());
    if (!session || !session->isReady()) {
        return;
    }
    std::unique_ptr<VROARFrame> &frame = session->getLastFrame();
    if (!frame) {
        return;
    }
    std::shared_ptr<VROARCameraARCore> camera = std::dynamic_pointer_cast<VROARCameraARCore>(frame->getCamera());
    if (!camera || camera->getTrackingState() != VROARTrackingState::Normal) {
        return;
    }

    std::shared_ptr<VROCameraImageDelivery> d = _delivery;
    if (d->inFlight) {
        d->framesSkipped++;
        return;
    }
    double timestamp = frame->getTimestamp();
    if (timestamp == d->lastTimestamp) {
        return;
    }
    if (!isListenerReady(*d)) {
        d->framesNotReady++;
        return;
    }

    // Deliver the full rotated frame (uncropped) so on-device ML sees the whole field of view,
    // plus the viewport crop rectangle so consumers can map detections back onto the view.
    VROARDisplayRotation rotation = session->getDisplayRotation();
    bool copied = camera->withCameraImage([&](arcore::Image *image) {
        VROYuvPlanes src;
        if (!VROYuvImageConverter::getPlanes(image, &src)) {
            return;
        }
        int imageWidth = image->getWidth();
        int imageHeight = image->getHeight();
        const uint8_t *data[3];
        int lengths[3];
        for (int i = 0; i < 3; i++) {
            image->getPlaneData(i, &data[i], &lengths[i]);
        }
        if (!data[0] || !data[1] || !data[2] || imageWidth <= 0 || imageHeight <= 0) {
            return;
        }

        // Copy Y, then the chroma: once when the two planes interleave in one block.
        const uint8_t *chroma = nullptr;
        size_t chromaLength = 0;
        if (data[2] == data[1] + 1 || data[1] == data[2] + 1) {
            chroma = std::min(data[1], data[2]);
            chromaLength = std::max(data[1] + lengths[1], data[2] + lengths[2]) - chroma;
        }
        size_t total = lengths[0] + (chroma ? chromaLength : (size_t) lengths[1] + lengths[2]);
        if (d->yuv.size() < total) {
            d->yuv.resize(total);
        }
        uint8_t *dst = d->yuv.data();
        memcpy(dst, data[0], lengths[0]);
        d->planes = src;
        d->planes.y = dst;
        if (chroma) {
            memcpy(dst + lengths[0], chroma, chromaLength);
            d->planes.plane1 = dst + lengths[0] + (data[1] - chroma);
            d->planes.plane2 = dst + lengths[0] + (data[2] - chroma);
        } else {
            memcpy(dst + lengths[0], data[1], lengths[1]);
            memcpy(dst + lengths[0] + lengths[1], data[2], lengths[2]);
            d->planes.plane1 = dst + lengths[0];
            d->planes.plane2 = dst + lengths[0] + lengths[1];
        }

        bool portrait = rotation == VROARDisplayRotation::R0 || rotation == VROARDisplayRotation::R180;
        d->width = portrait ? imageHeight : imageWidth;
        d->height = portrait ? imageWidth : imageHeight;
        d->rotation = (int) rotation;
        camera->getViewportCropRectangle(imageWidth, imageHeight,
                                         &d->cropLeft, &d->cropTop, &d->cropWidth, &d->cropHeight);
        d->lastTimestamp = timestamp;
        d->inFlight = true;
    });
    if (!copied || !d->inFlight) {
        return;
    }
    camera->getImageIntrinsics(&d->fx, &d->fy, &d->cx, &d->cy);

    VROPlatformDispatchAsyncBackground([d] {
        convertAndDeliver(d);
    });
}

void VROCameraImageFrameListener::onFrameDidRender(const VRORenderContext &context) {

}
