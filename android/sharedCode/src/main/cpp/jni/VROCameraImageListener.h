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

#ifndef ANDROID_VROCAMERAIMAGELISTENER_H
#define ANDROID_VROCAMERAIMAGELISTENER_H

#include <atomic>
#include <memory>
#include <vector>
#include "VRODefines.h"
#include VRO_C_INCLUDE

#include "VROPlatformUtil.h"
#include "VROFrameListener.h"
#include "VROARScene.h"
#include "arcore/VROYuvImageConverter.h"

class VROSceneRendererARCore;

/*
 The frame being converted and delivered to the Java listener. Shared with the worker
 and main-thread tasks, which can outlive the listener.
 */
struct VROCameraImageDelivery {
    VROCameraImageDelivery(VRO_OBJECT listener_j);
    ~VROCameraImageDelivery();

    VRO_OBJECT listener_w;
    // CameraImageListener.isReadyForCameraImage(), asked before each copy.
    jmethodID readyMethod = nullptr;
    // The ARCore timestamp of the last frame copied: a repeated frame is not converted again.
    double lastTimestamp = -1;
    // Set from the render thread's copy until the Java callback returns; while set,
    // new camera frames are not copied.
    std::atomic<bool> inFlight{false};

    std::vector<uint8_t> yuv;
    VROYuvPlanes planes;
    int rotation = 0; // VROARDisplayRotation
    int width = 0, height = 0;
    float fx = 0, fy = 0, cx = 0, cy = 0;
    int cropLeft = 0, cropTop = 0, cropWidth = 0, cropHeight = 0;

    uint8_t *rgba = nullptr;
    int rgbaCapacity = 0;
    jobject rgbaBuffer = nullptr;

    // Totals logged every 10 s, to see how many frames the listener actually gets.
    double lastLogMs = -1;
    int framesSkipped = 0;
    int framesNotReady = 0;
    int framesDelivered = 0;
    double convertMs = 0;
};

class VROCameraImageFrameListener : public VROFrameListener {
public:
    VROCameraImageFrameListener(VRO_OBJECT listener_j, std::shared_ptr<VROSceneRendererARCore> renderer, VRO_ENV env) :
            _delivery(std::make_shared<VROCameraImageDelivery>(listener_j)),
            _renderer(renderer) {
    }

    virtual ~VROCameraImageFrameListener() {}

    void onFrameWillRender(const VRORenderContext &context);
    void onFrameDidRender(const VRORenderContext &context);

private:
    std::shared_ptr<VROCameraImageDelivery> _delivery;
    std::weak_ptr<VROSceneRendererARCore> _renderer;
};


#endif //ANDROID_VROCAMERAIMAGELISTENER_H
