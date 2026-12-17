//  VROGameLoop_JNI.cpp — JNI bridge for VROGameLoopListener
//  Copyright © 2026 ReactVision. All rights reserved.

#include "VROGameLoopListener.h"
#include "PersistentRef.h"
#include "VRODefines.h"
#include "VROPlatformUtil.h"
#include VRO_C_INCLUDE
#include "ViroContextAndroid_JNI.h"

#define VRO_METHOD(return_type, method_name) \
  JNIEXPORT return_type JNICALL              \
      Java_com_viromedia_bridge_component_VRTGameLoopView_##method_name

// The handle keeps the frame synchronizer weakly, so nativeDestroy never reads the ViroContext: when a
// navigator unmounts, its context is disposed before the game loop view is torn down, and its native ref
// then dangles (a SIGSEGV in dynamic_cast).
struct GameLoopHandle {
    std::shared_ptr<VROGameLoopListener> listener;
    std::weak_ptr<VROFrameSynchronizer> synchronizer;
};

static inline GameLoopHandle *fromListenerRef(jlong ref) {
    return reinterpret_cast<GameLoopHandle *>(ref);
}

// Holds the JavaVM + GlobalRef to the VRTGameLoopView for callbacks.
struct GameLoopCallbackCtx {
    JavaVM*  jvm;
    jobject  viewRef; // GlobalRef

    ~GameLoopCallbackCtx() {
        JNIEnv *e = nullptr;
        if (jvm->AttachCurrentThread(&e, nullptr) == 0 && e) {
            e->DeleteGlobalRef(viewRef);
        }
    }

    void emit(const char *method, const char *sig, ...) const {
        JNIEnv *e = nullptr;
        if (jvm->AttachCurrentThread(&e, nullptr) != 0 || !e) return;
        jclass cls = e->GetObjectClass(viewRef);
        jmethodID mid = e->GetMethodID(cls, method, sig);
        if (mid) {
            va_list args; va_start(args, sig);
            e->CallVoidMethodV(viewRef, mid, args);
            va_end(args);
        }
        e->DeleteLocalRef(cls);
    }
};

extern "C" {

VRO_METHOD(jlong, nativeCreate)(VRO_ARGS jlong contextRef) {
    VRO_METHOD_PREAMBLE;
    auto context = VRO_REF_GET(ViroContext, contextRef);
    auto ctxAndroid = std::dynamic_pointer_cast<ViroContextAndroid>(context);
    if (!ctxAndroid) return 0;

    auto frameSynchronizer = ctxAndroid->getFrameSynchronizer();
    if (!frameSynchronizer) return 0;

    auto listener = std::make_shared<VROGameLoopListener>();

    auto ctx = std::make_shared<GameLoopCallbackCtx>();
    env->GetJavaVM(&ctx->jvm);
    ctx->viewRef = env->NewGlobalRef(obj);

    listener->setOnFrameWillRender([ctx](float dt, float elapsed) {
        ctx->emit("notifyUpdate", "(FF)V", (jfloat)dt, (jfloat)elapsed);
    });

    listener->setOnFrameDidRender([ctx](float dt, float elapsed) {
        ctx->emit("notifyLateUpdate", "(FF)V", (jfloat)dt, (jfloat)elapsed);
    });

    listener->setOnFixedStep([ctx](float dt) {
        ctx->emit("notifyFixedUpdate", "(F)V", (jfloat)dt);
    });

    // The render thread iterates the synchronizer's listener list without a lock, so the list is only
    // changed on the render thread.
    std::weak_ptr<VROFrameSynchronizer> synchronizer_w = frameSynchronizer;
    VROPlatformDispatchAsyncRenderer([synchronizer_w, listener] {
        if (auto sync = synchronizer_w.lock()) {
            sync->addFrameListener(listener);
        }
    });
    return reinterpret_cast<jlong>(new GameLoopHandle{listener, frameSynchronizer});
}

VRO_METHOD(void, nativeDestroy)(VRO_ARGS jlong listenerRef, jlong contextRef) {
    VRO_METHOD_PREAMBLE;
    GameLoopHandle *handle = fromListenerRef(listenerRef);
    if (!handle) return;
    std::shared_ptr<VROGameLoopListener> listener = handle->listener;
    std::weak_ptr<VROFrameSynchronizer> synchronizer_w = handle->synchronizer;
    delete handle;
    VROPlatformDispatchAsyncRenderer([synchronizer_w, listener] {
        if (auto sync = synchronizer_w.lock()) {
            sync->removeFrameListener(listener);
        }
    });
}

VRO_METHOD(void, nativeSetFixedHz)(VRO_ARGS jlong listenerRef, jfloat hz) {
    VRO_METHOD_PREAMBLE;
    GameLoopHandle *handle = fromListenerRef(listenerRef);
    if (!handle) return;
    // The accumulator is read and written on the render thread in onFrameWillRender.
    std::shared_ptr<VROGameLoopListener> listener = handle->listener;
    float fixedHz = (float)hz;
    VROPlatformDispatchAsyncRenderer([listener, fixedHz] {
        listener->setFixedHz(fixedHz);
    });
}

} // extern "C"
