//
//  Copyright © 2017 Viro Media. All rights reserved.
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

#include <memory>
#include <VROPlatformUtil.h>
#include <VRORenderToTextureDelegateAndroid.h>
#include "MediaRecorder_JNI.h"
#include "VRORenderer_JNI.h"
#include "VROChoreographer.h"
#include "VROImageAndroid.h"
#include "VROTexture.h"

#if VRO_PLATFORM_ANDROID
#define VRO_METHOD(return_type, method_name) \
  JNIEXPORT return_type JNICALL              \
      Java_com_viro_core_ViroMediaRecorder_##method_name
#endif

extern "C" {
VRO_METHOD(jlong, nativeCreateNativeRecorder)(VRO_ARGS
                                              jlong renderer_j) {
    std::shared_ptr<MediaRecorder_JNI> recorder = std::make_shared<MediaRecorder_JNI>(obj, env);
    std::weak_ptr<VROSceneRenderer> renderer_w = Renderer::native(renderer_j);

    VROPlatformDispatchAsyncRenderer([renderer_w, recorder] {
        std::shared_ptr<VROSceneRenderer> renderer = renderer_w.lock();
        if (renderer) {
            recorder->nativeCreateRecorder(renderer);
        }
    });
    return MediaRecorder::jptr(recorder);
}

VRO_METHOD(void, nativeDeleteNativeRecorder)(VRO_ARGS
                                             jlong recorder_j) {
    delete reinterpret_cast<PersistentRef<MediaRecorder_JNI> *>(recorder_j);
}

VRO_METHOD(void, nativeEnableFrameRecording)(VRO_ARGS
                                             jlong recorder_j,
                                             jboolean isRecording_j) {
    std::shared_ptr<MediaRecorder_JNI> recorder = MediaRecorder::native(recorder_j);

    VROPlatformDispatchAsyncRenderer([recorder, isRecording_j] {
        recorder->nativeEnableFrameRecording(isRecording_j);
    });
}

VRO_METHOD(void, nativeScheduleScreenCapture)(VRO_ARGS
                                              jlong jRecorderRef) {
    std::shared_ptr<MediaRecorder_JNI> recorder = MediaRecorder::native(jRecorderRef);
    VROPlatformDispatchAsyncRenderer([recorder] {
        recorder->nativeScheduleScreenCapture();
    });
}

VRO_METHOD(void, nativeSetWatermark)(VRO_ARGS
                                     jlong recorder_j,
                                     jobject watermark_j,
                                     jfloat widthFraction_j,
                                     jfloat bottomMarginFraction_j) {
    std::shared_ptr<MediaRecorder_JNI> recorder = MediaRecorder::native(recorder_j);
    // The bitmap must outlive the hop to the render thread, where its pixels are
    // read and uploaded to a GL texture; hold a global ref and release it there.
    jobject watermarkGlobal = env->NewGlobalRef(watermark_j);
    float widthFraction = widthFraction_j;
    float bottomMarginFraction = bottomMarginFraction_j;
    VROPlatformDispatchAsyncRenderer([recorder, watermarkGlobal, widthFraction, bottomMarginFraction] {
        recorder->nativeSetWatermark(watermarkGlobal, widthFraction, bottomMarginFraction);
        VROPlatformGetJNIEnv()->DeleteGlobalRef(watermarkGlobal);
    });
}

VRO_METHOD(void, nativeClearWatermark)(VRO_ARGS
                                       jlong recorder_j) {
    std::shared_ptr<MediaRecorder_JNI> recorder = MediaRecorder::native(recorder_j);
    VROPlatformDispatchAsyncRenderer([recorder] {
        recorder->nativeClearWatermark();
    });
}
// The latest passthrough frame under a headset recording (any thread); a null y clears it.
VRO_METHOD(void, nativeSetPassthroughBackground)(VRO_ARGS
                                                 jlong recorder_j, jbyteArray y_j, jbyteArray uv_j,
                                                 jint width, jint height, jfloatArray H_j) {
    std::shared_ptr<MediaRecorder_JNI> recorder = MediaRecorder::native(recorder_j);
    if (!recorder) return;
    if (!y_j || !uv_j || !H_j || env->GetArrayLength(H_j) < 9
            || env->GetArrayLength(y_j) < (jsize) width * height
            || env->GetArrayLength(uv_j) < (jsize) (width / 2) * (height / 2) * 2) {
        float zero[9] = {0};
        recorder->setPassthroughBackground(nullptr, nullptr, 0, 0, zero);
        return;
    }
    float H[9];
    env->GetFloatArrayRegion(H_j, 0, 9, H);
    jbyte *y = env->GetByteArrayElements(y_j, nullptr);
    jbyte *uv = env->GetByteArrayElements(uv_j, nullptr);
    recorder->setPassthroughBackground((const uint8_t *) y, (const uint8_t *) uv, width, height, H);
    env->ReleaseByteArrayElements(y_j, y, JNI_ABORT);
    env->ReleaseByteArrayElements(uv_j, uv, JNI_ABORT);
}

} // extern "C"


MediaRecorder_JNI::MediaRecorder_JNI(VRO_OBJECT recorderJavaObject, JNIEnv *env) {
    _javaMediaRecorder = reinterpret_cast<jclass>(VROPlatformGetJNIEnv()->NewWeakGlobalRef(recorderJavaObject));
}

MediaRecorder_JNI::~MediaRecorder_JNI() {
    JNIEnv *env = VROPlatformGetJNIEnv();
    env->DeleteWeakGlobalRef(_javaMediaRecorder);
}

/*
 * Calls from Java to Native
 */
void MediaRecorder_JNI::nativeCreateRecorder(std::shared_ptr<VROSceneRenderer> renderer) {
    // Create the VROAndroidRecorder representing this Media Jni Recorder through which all calls are routed to.
    _nativeMediaRecorder = std::make_shared<VROAVRecorderAndroid>(shared_from_this());
    _choreographer = renderer->getRenderer()->getChoreographer();
    _driver = renderer->getDriver();
}

void MediaRecorder_JNI::nativeEnableFrameRecording(bool isRecording) {
    std::shared_ptr<VROChoreographer> choreographer = _choreographer.lock();
    std::shared_ptr<VRODriver> driver = _driver.lock();
    if (!choreographer || !driver) {
        return;
    }

    if (isRecording) {
        // Needs to be re-initialized at the start of each recording
        _nativeMediaRecorder->init(driver);
        std::shared_ptr<VRORenderToTextureDelegateAndroid> delegate = _nativeMediaRecorder->getRenderToTextureDelegate();
        choreographer->setRenderToTextureDelegate(delegate);
    } else {
        choreographer->setRenderToTextureDelegate(nullptr);
    }
    _nativeMediaRecorder->setEnableVideoFrameRecording(isRecording);
}

void MediaRecorder_JNI::nativeScheduleScreenCapture() {
    std::shared_ptr<VROChoreographer> choreographer = _choreographer.lock();
    if (!choreographer) {
        return;
    }

    std::shared_ptr<VRORenderToTextureDelegateAndroid> delegate = _nativeMediaRecorder->getRenderToTextureDelegate();
    choreographer->setRenderToTextureDelegate(delegate);
    _nativeMediaRecorder->scheduleScreenCapture();
}

void MediaRecorder_JNI::nativeSetWatermark(jobject watermark_j, float widthFraction,
                                           float bottomMarginFraction) {
    if (!_nativeMediaRecorder) {
        return;
    }
    // Decode the bitmap into a CPU image, then wrap it in a 2D texture. sRGB is false:
    // the watermark is drawn on top of the already-encoded recorder surface with a
    // passthrough shader, so its stored bytes should be written through unmodified.
    std::shared_ptr<VROImage> image = std::make_shared<VROImageAndroid>(
            watermark_j, VROTextureInternalFormat::RGBA8);
    int imageWidth = image->getWidth();
    int imageHeight = image->getHeight();
    std::shared_ptr<VROTexture> texture = std::make_shared<VROTexture>(
            false, VROMipmapMode::None, image);
    _nativeMediaRecorder->setWatermark(texture, imageWidth, imageHeight,
                                       widthFraction, bottomMarginFraction);
}

void MediaRecorder_JNI::nativeClearWatermark() {
    if (!_nativeMediaRecorder) {
        return;
    }
    _nativeMediaRecorder->clearWatermark();
}

/*
 * Native to Java calls.
 */
void MediaRecorder_JNI::onBindToEGLSurface() {
    VROPlatformCallHostFunction(_javaMediaRecorder, "onNativeBindToEGLSurface","()V");
}

void MediaRecorder_JNI::onUnbindFromEGLSurface() {
    VROPlatformCallHostFunction(_javaMediaRecorder, "onNativeUnbindEGLSurface","()V");
}

void MediaRecorder_JNI::onEnableFrameRecording(bool enabled) {
    VROPlatformCallHostFunction(_javaMediaRecorder, "onNativeEnableFrameRecording","(Z)V", enabled);
}

void MediaRecorder_JNI::onEglSwap() {
    VROPlatformCallHostFunction(_javaMediaRecorder, "onNativeSwapEGLSurface","()V");
}

void MediaRecorder_JNI::onTakeScreenshot() {
    VROPlatformCallHostFunction(_javaMediaRecorder, "onNativeTakeScreenshot","()V");

    // If we're not recording video, then go ahead and remove the delegate. There's a
    // performance penalty for leaving the RTT delegate in place in the choreographer.
    std::shared_ptr<VROChoreographer> choreographer = _choreographer.lock();
    if (!choreographer) {
        return;
    }
    if (!_nativeMediaRecorder->isRecordingVideo()) {
        choreographer->setRenderToTextureDelegate(nullptr);
    }
}