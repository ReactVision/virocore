//
//  Copyright (c) 2017-present, ViroMedia, Inc.
//  All rights reserved.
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

/*
 * This class is a convenience wrapper around:
 *
 * Cpp JNI wrapper      : VRORenderer_JNI.cpp
 * Cpp Object           : VROSceneRendererGVR.cpp
 */
package com.viro.core;

import android.app.Activity;
import android.content.Context;
import android.content.res.AssetManager;
import android.view.Surface;

import com.viro.core.internal.PlatformUtil;

import java.lang.ref.WeakReference;

/**
 * @hide
 */
public class Renderer {

    static {
        // Engine ABI queries are valid before a ViroView exists, so Renderer
        // must make its own JNI library availability guarantee.
        System.loadLibrary("viro_renderer");
    }

    /*
     Volatile because this handle is read and written from several threads: the
     GL/render thread (drawFrame, initializeGL), the Android main thread
     (lifecycle, ViroView.dispose), and the finalizer thread (ViroView.finalize).
     JLS 17.7 exempts non-volatile long from atomic access, so a plain read
     racing the destroy() store could observe a half-written word that is
     neither the old pointer nor 0 and would pass every != 0 guard below.
     Stays protected: RendererARCore extends Renderer and uses this field.
     */
    protected volatile long mNativeRef;
    private CameraListener mCameraListener;
    private FrameListener mFrameListener;
    protected NativeFrameListenerImpl mNativeFrameListener;

    protected static class NativeFrameListenerImpl extends NativeFrameListener {
        WeakReference<Renderer> mWeakRenderer;

        public NativeFrameListenerImpl(Renderer renderer) {
            mWeakRenderer = new WeakReference<Renderer>(renderer);
            mNativeRef = renderer.nativeCreateFrameListener(renderer.mNativeRef);
        }

        @Override
        public void destroy() {
            if (mNativeRef != 0) {
                Renderer renderer = mWeakRenderer.get();
                if (renderer != null) {
                    renderer.nativeDestroyFrameListener(mNativeRef);
                }
            }
            mNativeRef = 0;
        }
    }

    protected Renderer() {

    }

    /* ----------     Scene view only methods    ---------- */

    public Renderer(ClassLoader appClassLoader, Context context, ViroViewScene view, AssetManager assets,
                    PlatformUtil platformUtil, RendererConfiguration config) {
        mNativeRef = nativeCreateRendererSceneView(appClassLoader, context, view, assets, platformUtil,
                config.isShadowsEnabled(), config.isHDREnabled(), config.isPBREnabled(), config.isBloomEnabled());
    }

    /* ----------     GVR only methods    ---------- */

    public Renderer(ClassLoader appClassLoader, Context context,
                    AssetManager assets, PlatformUtil platformUtil, long nativeGvrContext,
                    RendererConfiguration config) {
        mNativeRef = nativeCreateRendererGVR(appClassLoader, context, assets, platformUtil, nativeGvrContext,
                config.isShadowsEnabled(), config.isHDREnabled(), config.isPBREnabled(), config.isBloomEnabled());
    }

    public void drawFrame() {
        if (mNativeRef != 0) {
            nativeDrawFrame(mNativeRef);
        }
    }
    public void setVRModeEnabled(boolean enabled) { nativeSetVRModeEnabled(mNativeRef, enabled); }

    /* ----------     OVR only methods (deprecated 2.57.3 — VrApi removed, see viro#491)    ---------- */
    @Deprecated
    public Renderer(ClassLoader appClassLoader, Context context,
                    ViroViewOVR view, Activity activity, AssetManager assets, PlatformUtil platformUtil,
                    RendererConfiguration config) {
        mNativeRef = nativeCreateRendererOVR(appClassLoader, context, view, activity, assets, platformUtil,
                config.isShadowsEnabled(), config.isHDREnabled(), config.isPBREnabled(), config.isBloomEnabled());
    }

    public void onSurfaceDestroyed(Surface surface) { nativeOnSurfaceDestroyed(mNativeRef); }

    /* ----------     OpenXR (Meta Quest) methods    ---------- */
    public Renderer(ClassLoader appClassLoader, Context context,
                    ViroViewOpenXR view, Activity activity, AssetManager assets, PlatformUtil platformUtil,
                    RendererConfiguration config) {
        this(appClassLoader, context, view, activity, assets, platformUtil, config,
                OpenXRRenderQuality.DEFAULT);
    }

    /**
     * Create the OpenXR renderer. The session and its eye swapchains are created
     * inside this call, so {@code renderQuality} is the only point where the
     * eye-buffer scale can be chosen.
     */
    public Renderer(ClassLoader appClassLoader, Context context,
                    ViroViewOpenXR view, Activity activity, AssetManager assets, PlatformUtil platformUtil,
                    RendererConfiguration config, OpenXRRenderQuality renderQuality) {
        mNativeRef = nativeCreateRendererOpenXR(appClassLoader, context, view, activity, assets, platformUtil,
                config.isShadowsEnabled(), config.isHDREnabled(), config.isPBREnabled(), config.isBloomEnabled(),
                renderQuality.getEyeBufferScale(), renderQuality.getFoveationLevel().getCode(),
                renderQuality.isFoveationDynamic(),
                renderQuality.getDisplayRefreshRateModeCode(),
                renderQuality.getDisplayRefreshRate() == null ? 0.0f : renderQuality.getDisplayRefreshRate().getHz());
    }

    public void recenterTracking() { nativeRecenterTracking(mNativeRef); }

    /**
     * Quest: ask Horizon OS to run Space Setup (XR_FB_scene_capture). The listener is
     * answered once, on the renderer thread; {@link SpaceSetupListener#STATUS_UNSUPPORTED}
     * on other renderers.
     */
    public void requestSpaceSetup(SpaceSetupListener listener) {
        nativeRequestSpaceSetup(mNativeRef, listener);
    }

    /** Enable or disable XR_FB_passthrough mixed-reality mode (Quest 3 / Quest Pro only). */
    public void setPassthroughEnabled(boolean enabled) {
        nativeSetPassthroughEnabled(mNativeRef, enabled);
    }

    /**
     * Style the XR_FB_passthrough layer. opacity is the texture opacity factor
     * [0,1]; edge[RGBA] is the edge-highlight colour (alpha 0 disables the edge).
     */
    public void setPassthroughStyle(float opacity, float edgeR, float edgeG,
                                    float edgeB, float edgeA) {
        nativeSetPassthroughStyle(mNativeRef, opacity, edgeR, edgeG, edgeB, edgeA);
    }

    /**
     * Vibrate a controller. hand is 0 for left, 1 for right and 2 for both;
     * amplitude is [0,1], duration is in seconds.
     *
     * <p>Does nothing when no immersive session exists yet, or when the runtime
     * bound no haptic output path for that hand. Both are ordinary states on a
     * device whose controllers are asleep or absent, so neither throws.
     */
    public void triggerHaptic(int hand, float amplitude, float durationSec) {
        final long ref = mNativeRef;
        if (ref == 0) {
            return;
        }
        nativeTriggerHaptic(ref, hand, amplitude, durationSec);
    }

    /** Enable or disable XR_EXT_hand_tracking gesture processing (Quest only). */
    public void setHandTrackingEnabled(boolean enabled) {
        nativeSetHandTrackingEnabled(mNativeRef, enabled);
    }

    /**
     * Enable or disable the per-frame hand joints report to
     * the view's {@link ViroViewOpenXR.HandJointsListener} (Quest only).
     */
    public void setHandJointsEnabled(boolean enabled) {
        nativeSetHandJointsEnabled(mNativeRef, enabled);
    }

    /** Enable the per-frame Logitech MX Ink spatial sample callback (Quest only). */
    public void setSpatialStylusEnabled(boolean enabled) {
        nativeSetSpatialStylusEnabled(mNativeRef, enabled);
    }

    /**
     * Report the hand joints to {@link ViroViewOpenXR}'s hand update listener
     * (Quest only). Off by default; while off nothing is copied or sent.
     */
    public void setHandUpdateEnabled(boolean enabled) {
        nativeSetHandUpdateEnabled(mNativeRef, enabled);
    }

    /**
     * Enable or disable hand occlusion in passthrough (Quest only): the tracked
     * hands are drawn depth-only before the scene so the real hands show through
     * virtual content. Only draws while passthrough and hand tracking are on.
     */
    public void setHandOcclusionEnabled(boolean enabled) {
        nativeSetHandOcclusionEnabled(mNativeRef, enabled);
    }

    /**
     * Draw the tracked hands as a white outline over virtual content (Quest only).
     * Only draws while passthrough and hand tracking are on.
     */
    public void setHandOutlineEnabled(boolean enabled) {
        nativeSetHandOutlineEnabled(mNativeRef, enabled);
    }

    /**
     * Hand occlusion geometry: {@code true} for the skinned hand mesh
     * (XR_FB_hand_tracking_mesh, capsules when absent), {@code false} for capsules.
     */
    public void setHandOcclusionMode(boolean useMesh) {
        nativeSetHandOcclusionMode(mNativeRef, useMesh);
    }

    /** Grow the hand occlusion geometry by this many millimetres. */
    public void setHandOcclusionInflateMm(float mm) {
        nativeSetHandOcclusionInflateMm(mNativeRef, mm);
    }

    /**
     * Width of one eye's swapchain image (Quest only; 0 on other renderers, and 0
     * until the XR session has created its swapchains). A frame captured off the
     * OpenXR renderer measures this, since there is no Android surface to size
     * against.
     */
    /**
     * @hide The homography (row-major 3x3) taking the recorded eye's NDC to a passthrough
     * camera frame's UV, or null while passthrough is off. lens = [qx, qy, qz, qw, tx, ty, tz].
     */
    public float[] getPassthroughBackgroundTransform(long monotonicNs, float[] lens, float[] intrinsics,
                                                     int width, int height) {
        return nativePassthroughBackgroundTransform(mNativeRef, monotonicNs, lens, intrinsics, width, height);
    }

    public int getEyeWidth() {
        return nativeGetEyeWidth(mNativeRef);
    }

    /** Height of one eye's swapchain image. See {@link #getEyeWidth()}. */
    public int getEyeHeight() {
        return nativeGetEyeHeight(mNativeRef);
    }

    /**
     * AR hit test on Quest from the camera along {@code ray}, against the planes
     * the OpenXR AR session tracks. Reports no results on other renderers.
     */
    public void performARHitTestWithRayOpenXR(float[] ray, ARHitTestListener callback) {
        nativePerformARHitTestWithRayOpenXR(mNativeRef, ray, callback);
    }

    /** AR hit test on Quest from {@code origin} to {@code destination}. */
    public void performARHitTestWithRayOpenXR(float[] origin, float[] destination, ARHitTestListener callback) {
        nativePerformARHitTestWithOriginDestOpenXR(mNativeRef, origin, destination, callback);
    }

    /**
     * Select the vertical tracking origin: false = eye-level (LOCAL),
     * true = floor-level (LOCAL_FLOOR or a STAGE-derived offset). Without a
     * call, PICO and Meta runtimes default to floor-level and others to
     * eye-level. No-op on non-OpenXR backends.
     */
    public void setTrackingOrigin(boolean floor) {
        long nativeRef = mNativeRef;
        if (nativeRef != 0) {
            nativeSetTrackingOrigin(nativeRef, floor);
        }
    }

    /**
     * Apply a fixed-foveation level (0=OFF,1=LOW,2=MEDIUM,3=HIGH). No-op on
     * runtimes without XR_FB_foveation. (expo-pico fork.)
     */
    public void setFoveationLevel(int level, boolean dynamic) {
        long nativeRef = mNativeRef;
        if (nativeRef != 0) {
            nativeSetFoveationLevel(nativeRef, level, dynamic);
        }
    }

    /** -1: session pending; 0: no initialized plane source; 1: initialized source. */
    public int getPlaneDetectionStatus() {
        long nativeRef = mNativeRef;
        return nativeRef != 0 ? nativeGetPlaneDetectionStatus(nativeRef) : -1;
    }

    /**
     * Negotiated OpenXR runtime facts as a String[10], or null if no immersive
     * instance exists. Read reflectively by expo-pico-core. (expo-pico fork.)
     */
    public String[] getRuntimeInfo() {
        long nativeRef = mNativeRef;
        return nativeRef != 0 ? nativeGetRuntimeInfo(nativeRef) : null;
    }

    /**
     * Negotiated OpenXR capability facts as a separate String[10].
     * Kept separate from getRuntimeInfo() because expo-pico consumes that
     * established String[10] shape reflectively.
     */
    public String[] getRuntimeCapabilities() {
        return nativeGetRuntimeCapabilities(mNativeRef);
    }
    /**
     * Language-neutral engine ABI snapshot.
     *
     * Shape: [structSize, abiMajor, abiMinor, backendKind, capabilitiesLow, capabilitiesHigh].
     * Capability words are transported separately so JavaScript callers can preserve uint64 bits.
     * This query is renderer-independent and safe before a view/session exists.
     */
    public static int[] queryEngineAbi() {
        return nativeQueryEngineAbi();
    }

    /**
     * Set the preferred implementation for one language-neutral engine domain.
     * 0=auto, 1=C++, 2=Eskiu. This records preference only; unavailable backends
     * are never silently activated.
     */
    public static int setEngineBackendPreference(int domain, int preference) {
        return nativeSetEngineBackendPreference(domain, preference);
    }

    public static int getEngineBackendPreference(int domain) {
        return nativeGetEngineBackendPreference(domain);
    }

    /* ----------     Common lifecycle methods    ---------- */

    public void destroy() {
        if (mNativeFrameListener != null) {
            mNativeFrameListener.destroy();
        }
        mNativeFrameListener = null;

        /*
         Zero the field before the native call, not after. nativeDestroyRenderer
         deletes the PersistentRef the handle points at, so for the whole
         duration of that call the old value is a dangling pointer that still
         passes every != 0 guard. Publishing 0 first means a concurrent caller
         either sees the live handle (and holds a shared_ptr that outlives this
         call) or sees 0 and does nothing.
         */
        long nativeRef = mNativeRef;
        mNativeRef = 0;
        if (nativeRef != 0) {
            nativeDestroyRenderer(nativeRef);
        }
    }

    public void initializeGL(boolean framebufferSRGB) {
        nativeInitializeGL(mNativeRef, framebufferSRGB, ViroView.NATIVE_TESTING_MODE);
    }

    public void onStart() {
        if (mNativeRef != 0) {
            nativeOnStart(mNativeRef);
        }
    }

    public void onPause() {
        if (mNativeRef != 0) {
            nativeOnPause(mNativeRef);
        }
    }
    public void onResume() {
        if (mNativeRef != 0) {
            nativeOnResume(mNativeRef);
        }
    }

    public void onStop() {
        if (mNativeRef != 0) {
            nativeOnStop(mNativeRef);
        }
    }

    public void performHitTestWithPoint(int x, int y, boolean useBoundsOnly, HitTestListener callback) {
        nativePerformHitTestWithPoint(mNativeRef, x, y, useBoundsOnly, callback);
    }

    public void performARHitTestWithRay(float[] origin, float[] ray, boolean useBoundsOnly, HitTestListener callback) {
        nativePerformHitTestWithRay(mNativeRef, origin, ray, useBoundsOnly, callback);
    }

    public void onSurfaceCreated(Surface surface) { nativeOnSurfaceCreated(surface, mNativeRef); }
    public void onSurfaceChanged(Surface surface, int width, int height) { nativeOnSurfaceChanged(surface, width, height, mNativeRef); }

    /* ----------     Common other methods   ---------- */

    public void onKeyEvent(int keyCode, int action) {
        nativeOnKeyEvent(mNativeRef, keyCode, action);
    }
    public void onTouchEvent(int onTouchAction, float touchPosX, float touchPosY) {
        nativeOnTouchEvent(mNativeRef, onTouchAction, touchPosX, touchPosY);
    }

    public void onPinchEvent(int pinchState, float scaleFactor, float viewportX, float viewportY) {
        nativeOnPinchEvent(mNativeRef, pinchState, scaleFactor, viewportX, viewportY);
    }

    public void onRotateEvent(int rotateState, float rotateRadians, float viewportX, float viewportY) {
        nativeOnRotateEvent(mNativeRef, rotateState, rotateRadians, viewportX, viewportY);
    }

    public void setSceneController(long nativeSceneControllerRef) {
        nativeSetSceneController(mNativeRef, nativeSceneControllerRef);
    }
    public void setSceneController(long nativeSceneControllerRef, float duration) {
        nativeSetSceneControllerWithAnimation(mNativeRef, nativeSceneControllerRef, duration);
    };
    public void setPointOfView(Node node) {
        if (node != null) {
            nativeSetPointOfView(mNativeRef, node.mNativeRef);
        }
        else {
            nativeSetPointOfView(mNativeRef, 0);
        }
    }

    public Vector projectPoint(float x, float y, float z) {
        float[] pt = nativeProjectPoint(mNativeRef, x, y, z);
        if (pt != null) {
            return new Vector(pt);
        }
        else {
            return null;
        }
    }

    public Vector unprojectPoint(float x, float y, float z) {
        float[] pt = nativeUnprojectPoint(mNativeRef, x, y, z);
        if (pt != null) {
            return new Vector(pt);
        }
        else {
            return null;
        }
    }

    public void setClearColor(int color) {
        nativeSetClearColor(mNativeRef, color);
    }
    public String getHeadset() {
        return nativeGetHeadset(mNativeRef);
    }
    public String getController() {
        return nativeGetController(mNativeRef);
    }
    public void setDebugHUDEnabled(boolean enabled) { nativeSetDebugHUDEnabled(mNativeRef, enabled); }

    public void addFrameListener(NativeFrameListener frameListener) {
        nativeAddFrameListener(mNativeRef, frameListener.mNativeRef);
    }

    public void removeFrameListener(NativeFrameListener frameListener) {
        nativeRemoveFrameListener(mNativeRef, frameListener.mNativeRef);
    }

    public void setFrameListener(FrameListener listener) {
        if (mNativeFrameListener == null) {
            mNativeFrameListener = new NativeFrameListenerImpl(this);
        }

        if (listener == null) {
            if (mFrameListener != null) {
                removeFrameListener(mNativeFrameListener);
            }
        } else {
            if (mFrameListener == null) {
                addFrameListener(mNativeFrameListener);
            }
        }
        mFrameListener = listener;
    }

    public Vector getLastCameraPositionRealtime() {
        return new Vector(nativeGetCameraPositionRealtime(mNativeRef));
    }

    public Vector getLastCameraRotationRealtime() {
        return new Vector(nativeGetCameraRotationRealtime(mNativeRef));
    }

    public Vector getLastCameraForwardRealtime() {
        return new Vector(nativeGetCameraForwardRealtime(mNativeRef));
    }

    public float getFieldOfView() { return nativeGetFieldOfView(mNativeRef); }

    public void setCameraListener(CameraListener listener) {
        nativeSetCameraListener(mNativeRef, listener != null);
        mCameraListener = listener;
    }

    public void onCameraTransformationUpdate(float[] pos, float[] rotEuler, float[] forward) {
        if (mCameraListener == null) {
            return;
        }
        Vector vPos = new Vector(pos);
        Vector vRotEuler = new Vector(rotEuler);
        Vector vForward = new Vector(forward);
        mCameraListener.onTransformUpdate(vPos, vRotEuler, vForward);
    }

    public void onFrameDidRender() {
        if (mFrameListener != null) {
            mFrameListener.onDrawFrame();
        }
    }

    void setShadowsEnabled(boolean enabled) { nativeSetShadowsEnabled(mNativeRef, enabled); }
    void setHDREnabled(boolean enabled) { nativeSetHDREnabled(mNativeRef, enabled); }
    void setPBREnabled(boolean enabled) { nativeSetPBREnabled(mNativeRef, enabled); }
    void setBloomEnabled(boolean enabled) { nativeSetBloomEnabled(mNativeRef, enabled); }

    /* ----------     Native methods    ---------- */

    private static native int[] nativeQueryEngineAbi();
    private static native int nativeSetEngineBackendPreference(int domain, int preference);
    private static native int nativeGetEngineBackendPreference(int domain);

    private native long nativeCreateRendererGVR(ClassLoader appClassLoader, Context context,
                                                AssetManager assets, PlatformUtil platformUtil, long nativeGvrContext,
                                                boolean enableShadows, boolean enableHDR, boolean enablePBR, boolean enableBloom);
    private native long nativeCreateRendererOVR(ClassLoader appClassLoader, Context context,
                                                ViroViewOVR view, Activity activity, AssetManager assets, PlatformUtil platformUtil,
                                                boolean enableShadows, boolean enableHDR, boolean enablePBR, boolean enableBloom);
    private native long nativeCreateRendererOpenXR(ClassLoader appClassLoader, Context context,
                                                   ViroViewOpenXR view, Activity activity, AssetManager assets, PlatformUtil platformUtil,
                                                   boolean enableShadows, boolean enableHDR, boolean enablePBR, boolean enableBloom,
                                                   float eyeBufferScale, int foveationLevel, boolean foveationDynamic,
                                                   int displayRefreshRateMode, float displayRefreshRateHz);
    private native long nativeCreateRendererSceneView(ClassLoader appClassLoader, Context context,
                                                      ViroViewScene view, AssetManager assets, PlatformUtil platformUtil,
                                                      boolean enableShadows, boolean enableHDR, boolean enablePBR, boolean enableBloom);
    private native void nativeDestroyRenderer(long nativeRenderer);
    private native long nativeCreateFrameListener(long nativeRenderer);
    private native void nativeDestroyFrameListener(long frameListenerRef);
    private native void nativeInitializeGL(long nativeRenderer, boolean sRGBFramebuffer, boolean testingMode);
    private native void nativeSetVRModeEnabled(long nativeRenderer, boolean enabled);
    private native long nativeDrawFrame(long nativeRenderer);
    private native void nativeOnStart(long nativeRenderer);
    private native void nativeOnKeyEvent(long nativeRenderer, int keyCode, int action);
    private native void nativeOnTouchEvent(long nativeRenderer, int onTouchAction, float touchPosX, float touchPosY);
    private native void nativeOnPinchEvent(long nativeRenderer, int pinchState, float scaleFactor, float viewportX, float viewportY);
    private native void nativeOnRotateEvent(long nativeRenderer, int rotateState, float rotateRadians, float viewportX, float viewportY);
    private native void nativeOnPause(long nativeRenderer);
    private native void nativeOnResume(long nativeRenderer);
    private native void nativeOnStop(long nativeRenderer);
    private native void nativeOnSurfaceCreated(Surface surface, long nativeRenderer);
    private native void nativeOnSurfaceChanged(Surface surface, int width, int height, long nativeRenderer);
    private native void nativeOnSurfaceDestroyed(long nativeRenderer);
    private native void nativeSetSceneController(long nativeRenderer, long nativeScene);
    private native void nativeSetSceneControllerWithAnimation(long nativeRenderer, long nativeScene, float duration);
    private native void nativeSetPointOfView(long nativeRenderer, long nodeRef);
    private native String nativeGetHeadset(long nativeRenderer);
    private native String nativeGetController(long nativeRenderer);
    private native void nativeSetDebugHUDEnabled(long nativeRenderer, boolean enabled);
    private native void nativeRecenterTracking(long nativeRenderer);
    private native void nativeRequestSpaceSetup(long nativeRenderer, SpaceSetupListener listener);
    private native void nativeSetPassthroughEnabled(long nativeRenderer, boolean enabled);
    private native void nativeSetPassthroughStyle(long nativeRenderer, float opacity,
                                                  float edgeR, float edgeG, float edgeB, float edgeA);
    private native void nativeTriggerHaptic(long nativeRenderer, int hand,
                                            float amplitude, float durationSec);
    private native void nativeSetHandTrackingEnabled(long nativeRenderer, boolean enabled);
    private native void nativeSetHandJointsEnabled(long nativeRenderer, boolean enabled);
    private native void nativeSetSpatialStylusEnabled(long nativeRenderer, boolean enabled);
    private native void nativeSetHandUpdateEnabled(long nativeRenderer, boolean enabled);
    private native void nativeSetHandOcclusionEnabled(long nativeRenderer, boolean enabled);
    private native void nativeSetHandOutlineEnabled(long nativeRenderer, boolean enabled);
    private native void nativeSetHandOcclusionMode(long nativeRenderer, boolean useMesh);
    private native void nativeSetHandOcclusionInflateMm(long nativeRenderer, float mm);
    private native int nativeGetEyeWidth(long nativeRenderer);
    private native float[] nativePassthroughBackgroundTransform(long nativeRenderer, long monotonicNs,
                                                                float[] lens, float[] intrinsics, int width, int height);
    private native int nativeGetEyeHeight(long nativeRenderer);
    private native void nativePerformARHitTestWithRayOpenXR(long nativeRenderer, float[] ray, ARHitTestListener callback);
    private native void nativePerformARHitTestWithOriginDestOpenXR(long nativeRenderer, float[] origin, float[] destination, ARHitTestListener callback);
    private native void nativeSetTrackingOrigin(long nativeRenderer, boolean floor);
    private native void nativeSetFoveationLevel(long nativeRenderer, int level, boolean dynamic);
    private native int nativeGetPlaneDetectionStatus(long nativeRenderer);
    private native String[] nativeGetRuntimeInfo(long nativeRenderer);
    private native String[] nativeGetRuntimeCapabilities(long nativeRenderer);
    private native void nativeSetClearColor(long sceneRef, int color);
    private native void nativeSetShadowsEnabled(long nativeRef, boolean enabled);
    private native void nativeSetHDREnabled(long nativeRef, boolean enabled);
    private native void nativeSetPBREnabled(long nativeRef, boolean enabled);
    private native void nativeSetBloomEnabled(long nativeRef, boolean enabled);
    private native void nativeAddFrameListener(long nativeRenderer, long frameListener);
    private native void nativeRemoveFrameListener(long nativeRenderer, long frameListener);
    private native float[] nativeGetCameraPositionRealtime(long nativeRenderer);
    private native float[] nativeGetCameraRotationRealtime(long nativeRenderer);
    private native float[] nativeGetCameraForwardRealtime(long nativeRenderer);
    private native void nativeSetCameraListener(long nativeRenderer, boolean enabled);
    private native float[] nativeProjectPoint(long nativeRenderer, float x, float y, float z);
    private native float[] nativeUnprojectPoint(long nativeRenderer, float x, float y, float z);
    private native float nativeGetFieldOfView(long nativeRef);
    private native void nativePerformHitTestWithPoint(long nativeRef, int x, int y, boolean boundsOnly, HitTestListener callback);
    private native void nativePerformHitTestWithRay(long nativeRef, float origin[], float ray[], boolean boundsOnly, HitTestListener callback);
    private native long nativeGetChoreographerRef(long nativeRenderer);
    private native void nativeReleaseChoreographerRef(long choreographerRef);

    /**
     * Return a persistent native handle to this renderer's VROChoreographer.
     * Caller MUST call {@link #releaseChoreographerRef(long)} when done.
     * Used by extension passes (e.g. @viro-external/splat-pass) to insert a
     * custom VRORenderPass via VROChoreographer::setCustomPostOpaquePass.
     */
    public long getChoreographerRef() {
        if (mNativeRef == 0) return 0;
        return nativeGetChoreographerRef(mNativeRef);
    }

    public void releaseChoreographerRef(long choreographerRef) {
        if (choreographerRef != 0) {
            nativeReleaseChoreographerRef(choreographerRef);
        }
    }

}
