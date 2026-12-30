//
//  ViroViewOpenXR.java
//  ViroCore
//
//  Java bootstrap for Meta Quest rendering via the Khronos OpenXR API.
//  Replaces ViroViewOVR (VrApi) which is not supported on Quest 3 and newer.
//
//  Key difference from all other ViroViews: the native Renderer is instantiated
//  in the constructor, not in surfaceCreated(), because OpenXR manages its own
//  display compositor — there is no Android Surface involved.
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.

package com.viro.core;

import android.app.Activity;
import android.app.Application;
import android.content.Context;
import android.content.pm.ActivityInfo;
import android.content.res.AssetManager;
import android.os.Bundle;
import androidx.annotation.AttrRes;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import android.util.AttributeSet;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;

import com.google.vr.cardboard.ContextUtils;
import com.viro.core.internal.PlatformUtil;
import com.viro.core.internal.RenderCommandQueue;

import android.os.Handler;
import android.os.Looper;

import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.Queue;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * ViroViewOpenXR is a {@link ViroView} for rendering content in stereo VR on Meta Quest
 * headsets using the Khronos OpenXR API. Used by Meta Horizon devices (Quest and VR Glasses) and PICO.
 *
 * Unlike other ViroViews there is no Android Surface or SurfaceView — OpenXR owns the
 * display compositor and manages its own EGL context and swapchain.
 */
public class ViroViewOpenXR extends ViroView {

    static {
        System.loadLibrary("viro_renderer");
    }

    /**
     * Callback interface for responding to {@link ViroViewOpenXR} startup success or failure.
     */
    public interface StartupListener {

        /**
         * Invoked when ViroViewOpenXR has finished initializing the OpenXR instance and session.
         * At this point the view is ready to receive a {@link Scene}.
         */
        void onSuccess();

        /**
         * Invoked when ViroViewOpenXR failed to initialize.
         *
         * @param error        The error code.
         * @param errorMessage Human-readable reason for the failure.
         */
        void onFailure(StartupError error, String errorMessage);
    }

    /**
     * Error codes for {@link StartupListener#onFailure}.
     */
    public enum StartupError {
        /**
         * OpenXR instance or session creation failed. Check logcat for XrResult codes.
         */
        OPENXR_INIT_FAILED,
        /**
         * Unknown error.
         */
        UNKNOWN,
    }

    /**
     * Executes events on the render thread by collecting them in a queue and draining
     * on each {@code onDrawFrame()} callback from native code.
     */
    static class OpenXRRenderCommandQueue implements RenderCommandQueue, FrameListener {

        private Queue<Runnable> mQueue = new ConcurrentLinkedQueue<>();

        @Override
        public void queueEvent(Runnable r) {
            mQueue.add(r);
        }

        @Override
        public void onDrawFrame() {
            Runnable r;
            while ((r = mQueue.poll()) != null) {
                r.run();
            }
        }
    }

    private AssetManager mAssetManager;
    private OpenXRRenderCommandQueue mRenderQueue = new OpenXRRenderCommandQueue();

    // Space Setup requests not yet answered; see requestSpaceSetup.
    private final Set<SpaceSetupRequest> mSpaceSetupRequests =
            Collections.synchronizedSet(new HashSet<SpaceSetupRequest>());
    private List<FrameListener> mFrameListeners = new CopyOnWriteArrayList<>();
    private PlatformUtil mPlatformUtil;
    private StartupListener mStartupListener;
    private volatile InputFocusListener mInputFocusListener;
    private volatile RoomMoveListener mRoomMoveListener;
    private volatile HandJointsListener mHandJointsListener;
    private volatile SpatialStylusListener mSpatialStylusListener;
    private volatile HandUpdateListener mHandUpdateListener;
    private Application mApplication; // for unregistering ActivityLifecycleCallbacks
    private boolean mResumed = false;  // tracks renderer.onResume / onPause balance
    private ViroMediaRecorder mMediaRecorder; // lazily created; see getRecorder()

    // Passthrough / hand-tracking props can be set (via VRT*SceneNavigator) before
    // the native Renderer exists, since renderer creation is deferred to the host
    // Activity's first onActivityResumed. Cache the desired value and re-apply it in
    // initRenderer(), mirroring how mCurrentScene / mRendererConfig are deferred.
    // Boolean (nullable) so "never set" is distinguishable from "set to false".
    private Boolean mPendingPassthroughEnabled = null;
    private Boolean mPendingHandTrackingEnabled = null;
    private boolean mHandUpdateEnabled = false;
    // {opacity, edgeR, edgeG, edgeB, edgeA} or null if never set.
    private float[] mPendingPassthroughStyle = null;
    // Tracking origin (true = floor). Same deferral: a value set before the
    // native Renderer exists must survive to initRenderer(). null = never set.
    private Boolean mPendingTrackingOrigin = null;
    // Foveation {level, dynamic?1:0} or null. Deferred like the props above;
    // without this a level set before renderer creation was silently dropped.
    private int[] mPendingFoveationLevel = null;
    // Startup render quality set through setRenderQuality(). null = use the
    // manifest meta-data (OpenXRRenderQualityManifest), which itself defaults
    // to OpenXRRenderQuality.DEFAULT. Read once, in initRenderer().
    private OpenXRRenderQuality mRenderQuality = null;
    private Boolean mPendingHandOcclusionEnabled = null;
    private Boolean mPendingHandOutlineEnabled = null;
    private Boolean mPendingHandOcclusionUseMesh = null;
    private Float mPendingHandOcclusionInflateMm = null;

    // ── Constructors ─────────────────────────────────────────────────────────────

    /**
     * Create a new ViroViewOpenXR with the default {@link RendererConfiguration}.
     *
     * @param activity        The activity containing this view.
     * @param startupListener Optional listener for startup success/failure. May be null.
     */
    public ViroViewOpenXR(final Activity activity, final StartupListener startupListener) {
        super(activity, null);
        init(startupListener);
    }

    /**
     * Create a new ViroViewOpenXR with an explicit {@link RendererConfiguration}.
     *
     * @param activity        The activity containing this view.
     * @param startupListener Optional listener. May be null.
     * @param config          Renderer configuration (shadows, HDR, PBR, bloom).
     */
    public ViroViewOpenXR(final Activity activity, final StartupListener startupListener,
                          RendererConfiguration config) {
        super(activity, config);
        init(startupListener);
    }

    /** @hide */
    public ViroViewOpenXR(@NonNull final Context context) {
        this(context, (AttributeSet) null);
    }

    /** @hide */
    public ViroViewOpenXR(@NonNull final Context context, @Nullable final AttributeSet attrs) {
        this(context, attrs, 0);
    }

    /** @hide */
    public ViroViewOpenXR(@NonNull final Context context, @Nullable final AttributeSet attrs,
                          @AttrRes final int defStyleAttr) {
        super(context, attrs, defStyleAttr);
        if (ContextUtils.getActivity(context) == null) {
            throw new IllegalArgumentException("An Activity Context is required for Viro functionality.");
        }
        init(null);
    }

    // ── Initialisation ───────────────────────────────────────────────────────────

    private void init(final StartupListener startupListener) {
        Activity activity = mWeakActivity.get();
        if (activity == null) {
            return;
        }

        // OpenXR owns the display — add an invisible placeholder so FrameLayout
        // can measure itself. No SurfaceView is needed.
        addView(new View(activity));

        mAssetManager = getResources().getAssets();
        mPlatformUtil = new PlatformUtil(mRenderQueue, mFrameListeners,
                                         activity.getApplicationContext(), mAssetManager);
        mFrameListeners.add(mRenderQueue);
        mStartupListener = startupListener;

        // Native renderer creation (xrCreateInstance + xrCreateSession) is deferred
        // until the host Activity is known. The Activity passed to this constructor
        // is reactContext.getCurrentActivity(), which can be the *outer* host
        // (e.g. MainActivity) when this view is mounted during a different Activity's
        // onCreate (e.g. VRActivity in the dual-activity Quest setup). Binding
        // xrCreateSession to the wrong Activity leaves the OpenXR session stuck in
        // IDLE the moment that Activity pauses. We resolve the true host on the
        // first onActivityResumed whose Activity owns this view's window.

        // Register directly with the Application's ActivityLifecycleCallbacks.
        // The default ViroView lifecycle plumbing relies on
        // VRT3DSceneNavigator's React LifecycleEventListener (onHostResume),
        // which does NOT re-fire when a second Activity resumes against an
        // already-RESUMED ReactHost — exactly the case here, where MainActivity
        // resumed first and VRActivity's onHostResume is a no-op transition.
        // Subscribing to Application lifecycle ensures we still see VRActivity's
        // onResume directly from Android, independent of React's state machine.
        mApplication = (Application) activity.getApplicationContext();
        mApplication.registerActivityLifecycleCallbacks(this);
    }

    /**
     * Lazy-create the native renderer. Called once, from the first
     * {@link #onActivityResumed(Activity)} whose Activity hosts this view.
     */
    private void initRenderer(final Activity activity) {
        if (mNativeRenderer != null || mDestroyed) {
            return;
        }

        // `this` is passed so C++ can call back onDrawFrame() each frame to drain
        // the Java render-thread queue (FrameListeners, PlatformUtil callbacks).
        final OpenXRRenderQuality renderQuality = getRenderQuality();
        android.util.Log.i("VRORendererOpenXR", "Startup render quality: " + renderQuality
                + (mRenderQuality != null ? " (setRenderQuality)" : " (manifest/default)"));
        mNativeRenderer = new Renderer(
                getClass().getClassLoader(),
                activity.getApplicationContext(),
                this,
                activity,
                mAssetManager,
                mPlatformUtil,
                mRendererConfig,
                renderQuality);

        mNativeViroContext = new ViroContext(mNativeRenderer.mNativeRef);

        // If a Scene was set before the renderer was ready, apply it now.
        if (mCurrentScene != null) {
            attachScene(mCurrentScene);
        }

        // Re-apply passthrough / hand-tracking props that were set before the
        // renderer existed (e.g. an initial passthroughEnabled prop during mount).
        if (mPendingPassthroughEnabled != null) {
            mNativeRenderer.setPassthroughEnabled(mPendingPassthroughEnabled);
        }
        if (mPendingHandTrackingEnabled != null) {
            mNativeRenderer.setHandTrackingEnabled(mPendingHandTrackingEnabled);
        }
        mNativeRenderer.setHandJointsEnabled(mHandJointsListener != null);
        mNativeRenderer.setSpatialStylusEnabled(mSpatialStylusListener != null);
        if (mHandUpdateEnabled) {
            mNativeRenderer.setHandUpdateEnabled(true);
        }
        if (mPendingPassthroughStyle != null) {
            float[] s = mPendingPassthroughStyle;
            mNativeRenderer.setPassthroughStyle(s[0], s[1], s[2], s[3], s[4]);
        }
        if (mPendingTrackingOrigin != null) {
            mNativeRenderer.setTrackingOrigin(mPendingTrackingOrigin);
        }
        if (mPendingFoveationLevel != null) {
            mNativeRenderer.setFoveationLevel(mPendingFoveationLevel[0],
                                              mPendingFoveationLevel[1] != 0);
        }
        if (mPendingHandOcclusionUseMesh != null) {
            mNativeRenderer.setHandOcclusionMode(mPendingHandOcclusionUseMesh);
        }
        if (mPendingHandOcclusionInflateMm != null) {
            mNativeRenderer.setHandOcclusionInflateMm(mPendingHandOcclusionInflateMm);
        }
        if (mPendingHandOcclusionEnabled != null) {
            mNativeRenderer.setHandOcclusionEnabled(mPendingHandOcclusionEnabled);
        }
        if (mPendingHandOutlineEnabled != null) {
            mNativeRenderer.setHandOutlineEnabled(mPendingHandOutlineEnabled);
        }

        // Notify caller that the renderer is ready. Posted async to keep the
        // contract used by all ViroViews (onSuccess fires from a follow-up tick,
        // never synchronously inside the constructor / lifecycle callback).
        if (mStartupListener != null && !mDestroyed) {
            final StartupListener listener = mStartupListener;
            new Handler(Looper.getMainLooper()).post(() -> {
                if (!mDestroyed) {
                    listener.onSuccess();
                }
            });
        }

        activity.getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        activity.setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE);
    }

    // ── View attachment lifecycle ────────────────────────────────────────────────

    /**
     * Initialize the native renderer when this view is attached to its window.
     *
     * Why here (and not in onActivityResumed):
     *
     *   - VRActivity's onResume fires before Fabric processes its mount items.
     *     ViroViewOpenXR is constructed *during* mount, i.e. AFTER VRActivity's
     *     onResume → Application.ActivityLifecycleCallbacks.onActivityResumed
     *     has already been delivered to all subscribers. We can't replay past
     *     events. By the time we'd subscribe, the resume has come and gone.
     *
     *   - onAttachedToWindow runs after our View has joined the window's view
     *     tree — at which point getRootView() walks up to VRActivity's DecorView
     *     and we can recover the host Activity unambiguously.
     *
     * Subsequent lifecycle events (pause/stop/resume after headset off/on) are
     * still delivered via the Application.ActivityLifecycleCallbacks registered
     * in init(), and routed to the renderer by onActivityPaused/Stopped/Resumed.
     */
    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (mNativeRenderer != null || mDestroyed) {
            return;
        }
        Activity host = findHostActivity();
        if (host == null) {
            android.util.Log.w("VRORendererOpenXR",
                "onAttachedToWindow: could not resolve host Activity; deferring");
            return;
        }
        android.util.Log.i("VRORendererOpenXR",
            "onAttachedToWindow: host = " + host.getClass().getSimpleName()
                + " (" + System.identityHashCode(host) + ")");
        mWeakActivity = new WeakReference<>(host);
        initRenderer(host);
        // VRActivity already fired onResume before we attached; the renderer
        // needs an explicit resume to start its render thread. Set mResumed
        // so the later RN LifecycleEventListener.onHostResume (which also
        // calls our onActivityResumed) doesn't try to start a *second* render
        // thread — std::thread reassignment would terminate the process.
        if (mNativeRenderer != null && !mResumed) {
            mResumed = true;
            mNativeRenderer.onResume();
        }
    }

    /**
     * Resolve the Activity that should own the OpenXR session.
     *
     * In dual-Activity Quest setups, both MainActivity and VRActivity can be
     * RESUMED simultaneously (Android 10+ multi-resumed mode). Heuristics like
     * "first resumed" or "first with focus" are ambiguous in that window. The
     * unambiguous signal is the window token: this view is attached to exactly
     * one window, and that window belongs to exactly one Activity. Match.
     *
     * Tries, in order:
     *   1. Match by window token — find the Activity whose DecorView has the
     *      same window token as `this`. Only one Activity will match.
     *   2. The root view's context (works in single-Activity apps).
     *   3. Our own constructor-time context (fallback).
     */
    private Activity findHostActivity() {
        android.os.IBinder ourToken = getWindowToken();
        if (ourToken != null) {
            for (Activity a : getAllAliveActivities()) {
                try {
                    android.view.Window window = a.getWindow();
                    if (window == null) continue;
                    View decor = window.getDecorView();
                    if (decor != null && decor.getWindowToken() == ourToken) {
                        return a;
                    }
                } catch (Throwable ignored) {}
            }
        }
        View root = getRootView();
        Context ctx = (root != null) ? root.getContext() : getContext();
        Activity host = ContextUtils.getActivity(ctx);
        if (host != null) {
            return host;
        }
        return ContextUtils.getActivity(getContext());
    }

    /**
     * All non-finishing, non-destroyed Activities in this process, via
     * {@code android.app.ActivityThread.mActivities} reflection. Internal API
     * but de-facto stable across Android versions; failure returns empty.
     */
    private static java.util.List<Activity> getAllAliveActivities() {
        java.util.List<Activity> result = new java.util.ArrayList<>();
        try {
            Class<?> threadCls = Class.forName("android.app.ActivityThread");
            Object thread = threadCls.getMethod("currentActivityThread").invoke(null);
            java.lang.reflect.Field activitiesField = threadCls.getDeclaredField("mActivities");
            activitiesField.setAccessible(true);
            Object activities = activitiesField.get(thread);
            if (!(activities instanceof java.util.Map)) return result;
            for (Object record : ((java.util.Map<?, ?>) activities).values()) {
                java.lang.reflect.Field activityField = record.getClass().getDeclaredField("activity");
                activityField.setAccessible(true);
                Object a = activityField.get(record);
                if (!(a instanceof Activity)) continue;
                Activity act = (Activity) a;
                if (act.isFinishing() || act.isDestroyed()) continue;
                result.add(act);
            }
        } catch (Throwable ignored) {}
        return result;
    }

    // ── ViroView overrides ────────────────────────────────────────────────────────

    @Override
    protected int getSystemUiVisibilityFlags() {
        return (View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }

    @Override
    public void recenterTracking() {
        if (mNativeRenderer != null) {
            mNativeRenderer.recenterTracking();
        }
    }

    /**
     * Ask Horizon OS to run Space Setup (XR_FB_scene_capture), so the wearer can
     * capture the room model that Quest planes come from. Make the request on a
     * user action, and say first why the app wants it.
     * <p>
     * The listener is told once, on the UI thread, how it ended (see
     * {@link SpaceSetupListener}): {@code STATUS_UNSUPPORTED} when the runtime does not
     * offer the extension, the scene has no room-model session, or the renderer has not
     * started; {@code STATUS_BUSY} while an earlier request is still waiting;
     * {@code STATUS_FAILED} with the {@code XrResult} when the wearer cancels or the
     * runtime refuses; {@code STATUS_COMPLETED} when Space Setup finished. When it has,
     * the room is queried again at once, and new planes reach the scene's anchor
     * callbacks without waiting for the periodic query. A request still waiting when
     * this view is disposed is answered {@code STATUS_FAILED} with
     * {@link SpaceSetupListener#XR_ERROR_SESSION_LOST}.
     * <p>
     * The listener is held strongly until it is answered.
     *
     * @param listener told how the request ended.
     */
    public void requestSpaceSetup(SpaceSetupListener listener) {
        SpaceSetupRequest request = new SpaceSetupRequest(listener);
        if (mDestroyed || mNativeRenderer == null) {
            request.onSpaceSetupResult(SpaceSetupListener.STATUS_UNSUPPORTED, 0);
            return;
        }
        mSpaceSetupRequests.add(request);
        mNativeRenderer.requestSpaceSetup(request);
    }

    /**
     * One request on its way through native. Answers its listener once, on the UI
     * thread, whichever of native or {@link #dispose()} answers first.
     */
    private final class SpaceSetupRequest implements SpaceSetupListener {
        private final SpaceSetupListener mListener;
        private final AtomicBoolean mAnswered = new AtomicBoolean(false);

        SpaceSetupRequest(SpaceSetupListener listener) {
            mListener = listener;
        }

        @Override
        public void onSpaceSetupResult(int status, int xrResult) {
            if (!mAnswered.compareAndSet(false, true)) {
                return;
            }
            mSpaceSetupRequests.remove(this);
            if (mListener == null) {
                return;
            }
            new Handler(Looper.getMainLooper()).post(
                    () -> mListener.onSpaceSetupResult(status, xrResult));
        }
    }

    /**
     * Enable or disable XR_FB_passthrough mixed-reality mode.
     * On Quest 3 / Quest Pro the camera feed is shown behind virtual content.
     * On Quest 2 the feed is grayscale. No-op on devices that do not support
     * the XR_FB_passthrough extension.
     *
     * @param enabled {@code true} to show passthrough; {@code false} for fully virtual.
     */
    public void setPassthroughEnabled(boolean enabled) {
        // Always cache so the value survives if the renderer isn't ready yet
        // (initRenderer() re-applies it). Otherwise an initial passthroughEnabled
        // prop set during mount — before the host Activity resumes — is dropped.
        mPendingPassthroughEnabled = enabled;
        if (mNativeRenderer != null) {
            mNativeRenderer.setPassthroughEnabled(enabled);
        }
    }

    /**
     * Style the passthrough layer. {@code opacity} is the texture opacity factor
     * [0,1]; {@code edge*} is the edge-highlight colour (alpha 0 disables the edge).
     * Cached and re-applied if the renderer isn't ready yet.
     */
    /**
     * Fire a controller haptic pulse. hand: 0 = left, 1 = right, 2 = both,
     * -1 = unspecified.
     * <p>
     * The renderer does not track which controller last pressed its trigger, so
     * -1 maps to the right hand.
     *
     * <p>Does nothing when no immersive session exists yet, or when the runtime
     * bound no haptic output path for that hand. Both are ordinary on a device
     * whose controllers are asleep, so neither throws.
     */
    public void triggerHaptic(int hand, float amplitude, float durationSec) {
        if (mNativeRenderer == null) {
            return;
        }
        mNativeRenderer.triggerHaptic(hand < 0 ? 1 : hand, amplitude, durationSec);
    }

    public void setPassthroughStyle(float opacity, float edgeR, float edgeG,
                                    float edgeB, float edgeA) {
        mPendingPassthroughStyle = new float[]{ opacity, edgeR, edgeG, edgeB, edgeA };
        if (mNativeRenderer != null) {
            mNativeRenderer.setPassthroughStyle(opacity, edgeR, edgeG, edgeB, edgeA);
        }
    }

    /**
     * Enable or disable skeletal hand tracking (XR_EXT_hand_tracking).
     * Hand tracking is auto-detected at session creation; this toggles whether
     * gesture events are processed each frame. No-op if the extension is absent.
     *
     * @param enabled {@code true} to process hand gestures; {@code false} to suppress them.
     */
    public void setHandTrackingEnabled(boolean enabled) {
        mPendingHandTrackingEnabled = enabled;
        if (mNativeRenderer != null) {
            mNativeRenderer.setHandTrackingEnabled(enabled);
        }
    }

    /**
     * Let the user's real hands show through virtual content in passthrough. Each
     * frame the tracked hands are drawn into the depth buffer only, before the
     * scene, so virtual content behind a hand is not drawn and the passthrough
     * hand shows. Off by default. Only takes effect while passthrough and hand
     * tracking are both enabled; otherwise a no-op. Can be toggled at runtime.
     *
     * @param enabled {@code true} to cut the hands out of virtual content.
     */
    public void setHandOcclusionEnabled(boolean enabled) {
        mPendingHandOcclusionEnabled = enabled;
        if (mNativeRenderer != null) {
            mNativeRenderer.setHandOcclusionEnabled(enabled);
        }
    }

    /**
     * Draw the user's hands as a white outline over virtual content in
     * passthrough, so a hand behind a panel still shows, as Horizon OS does over
     * its own panels. Off by default. Only takes effect while passthrough and
     * hand tracking are both enabled. Independent of hand occlusion; uses the
     * same hand geometry. Can be toggled at runtime.
     */
    public void setHandOutlineEnabled(boolean enabled) {
        mPendingHandOutlineEnabled = enabled;
        if (mNativeRenderer != null) {
            mNativeRenderer.setHandOutlineEnabled(enabled);
        }
    }

    /**
     * Hand geometry used for hand occlusion: {@code "mesh"} (default) for the
     * runtime's skinned hand mesh (XR_FB_hand_tracking_mesh, falling back to
     * capsules when absent), or {@code "capsules"} for capsules built from the
     * hand joints. Unknown values are treated as {@code "mesh"}.
     */
    public void setHandOcclusionMode(String mode) {
        boolean useMesh = !"capsules".equals(mode);
        mPendingHandOcclusionUseMesh = useMesh;
        if (mNativeRenderer != null) {
            mNativeRenderer.setHandOcclusionMode(useMesh);
        }
    }

    /**
     * Grow the hand occlusion geometry by this many millimetres (default 2), so
     * small tracking misfit does not leave slivers of the real hand covered.
     */
    public void setHandOcclusionInflateMm(float mm) {
        mPendingHandOcclusionInflateMm = mm;
        if (mNativeRenderer != null) {
            mNativeRenderer.setHandOcclusionInflateMm(mm);
        }
    }

    /**
     * Performs an AR hit test from the camera's position in the direction of the given
     * ray, against the real-world planes the headset tracks (plane detection or the Space
     * Setup room model). Results arrive nearest first. There are none in a scene with no
     * AR session, and none before the renderer has started.
     *
     * @param ray      Direction of the test, from the camera's current position.
     * @param callback Receives the {@link ARHitTestResult} results.
     */
    public void performARHitTestWithRay(Vector ray, ARHitTestListener callback) {
        if (mDestroyed || mNativeRenderer == null) {
            callback.onHitTestFinished(new ARHitTestResult[0]);
            return;
        }
        mNativeRenderer.performARHitTestWithRayOpenXR(ray.toArray(), callback);
    }

    /**
     * Performs an AR hit test along the ray from <i>origin</i> to <i>destination</i> in
     * world coordinates, typically a controller's aim. See
     * {@link #performARHitTestWithRay(Vector, ARHitTestListener)}.
     *
     * @param origin      The ray origin in world coordinates.
     * @param destination The ray destination in world coordinates.
     * @param callback    Receives the {@link ARHitTestResult} results.
     */
    public void performARHitTestWithRay(Vector origin, Vector destination, ARHitTestListener callback) {
        if (mDestroyed || mNativeRenderer == null) {
            callback.onHitTestFinished(new ARHitTestResult[0]);
            return;
        }
        mNativeRenderer.performARHitTestWithRayOpenXR(origin.toArray(), destination.toArray(), callback);
    }

    /**
     * Select the vertical tracking origin: {@code false} = eye-level,
     * {@code true} = floor-level. Without a call, PICO and Meta runtimes start
     * floor-level and other runtimes eye-level. Cached and re-applied if the renderer isn't
     * ready yet, so an initial trackingOrigin prop set during mount survives.
     * No-op on non-OpenXR backends.
     */
    public void setTrackingOrigin(boolean floor) {
        mPendingTrackingOrigin = floor;
        if (mNativeRenderer != null) {
            mNativeRenderer.setTrackingOrigin(floor);
        }
    }

    /**
     * Apply a fixed-foveation level (XR_FB_foveation): 0=OFF, 1=LOW, 2=MEDIUM,
     * 3=HIGH. dynamic lets the runtime scale the level with GPU load. No-op when
     * the runtime lacks foveation. High-value on high-PPD panels (PICO 4 Ultra /
     * Swan). (expo-pico fork.)
     */
    public void setFoveationLevel(int level, boolean dynamic) {
        mPendingFoveationLevel = new int[]{ level, dynamic ? 1 : 0 };
        if (mNativeRenderer != null) {
            mNativeRenderer.setFoveationLevel(level, dynamic);
        }
    }

    /**
     * Set the startup render quality: the eye-buffer scale, the foveation
     * level the OpenXR session starts with, and the optional display refresh
     * rate request ({@link OpenXRDisplayRefreshRate}). Overrides the manifest meta-data
     * read by {@link OpenXRRenderQualityManifest}.
     *
     * <p>Startup-only. The eye swapchains are created once, when this view
     * creates its native renderer (on the first resume of the Activity that
     * hosts it), and are never recreated for the life of the view. Call this
     * before the view is attached. To change foveation while the session runs,
     * use {@link #setFoveationLevel(int, boolean)}; a level set that way before
     * startup is applied after, and wins over, the startup level here.
     *
     * @throws IllegalStateException when the native renderer already exists, so
     *                               the swapchains are already sized.
     */
    public void setRenderQuality(@NonNull OpenXRRenderQuality renderQuality) {
        if (renderQuality == null) {
            throw new NullPointerException("renderQuality");
        }
        if (mNativeRenderer != null) {
            throw new IllegalStateException(
                    "setRenderQuality() is startup-only: the OpenXR session already created its "
                            + "eye swapchains. Call it before the view attaches, or set "
                            + OpenXRRenderQualityManifest.KEY_EYE_BUFFER_SCALE
                            + " in the manifest. For foveation, setFoveationLevel() works at runtime.");
        }
        mRenderQuality = renderQuality;
    }

    /**
     * The startup render quality this view uses or will use: the value passed to
     * {@link #setRenderQuality}, else the manifest meta-data, else
     * {@link OpenXRRenderQuality#DEFAULT}. Reports the request; the per-axis
     * clamp the renderer applies is in the {@code Eye N:} log line.
     */
    @NonNull
    public OpenXRRenderQuality getRenderQuality() {
        if (mRenderQuality != null) {
            return mRenderQuality;
        }
        return OpenXRRenderQualityManifest.read(getContext());
    }

    /** -1: session pending; 0: no initialized plane source; 1: initialized source. */
    public int getPlaneDetectionStatus() {
        return mNativeRenderer != null ? mNativeRenderer.getPlaneDetectionStatus() : -1;
    }

    /**
     * Negotiated OpenXR runtime facts (runtime name, API version, vendor,
     * extension flags) as a String[10], or null when no immersive instance has
     * been created. (expo-pico fork.)
     *
     * <p>No caller today. This was documented as being read reflectively by
     * expo-pico-core's runtime probe; no such probe exists — grepping either
     * expo-pico or the JS fork for getRuntimeInfo returns nothing. Kept because
     * these facts are otherwise unreachable from Java, but it is unexercised.
     */
    public String[] getRuntimeInfo() {
        return mNativeRenderer != null ? mNativeRenderer.getRuntimeInfo() : null;
    }

    /**
     * Negotiated OpenXR capabilities. Kept separate from getRuntimeInfo() so
     * the existing expo-pico runtime probe remains ABI-compatible.
     */
    public String[] getRuntimeCapabilities() {
        return mNativeRenderer != null ? mNativeRenderer.getRuntimeCapabilities() : null;
    }

    /**
     * Recorder for capturing the rendered scene. Created on first use, because the
     * XR session has to exist before its swapchains have a size to record at.
     *
     * <p>The capture itself runs through the same path every other platform uses:
     * {@link ViroMediaRecorder} turns on the choreographer's render-to-texture
     * delegate, and {@code VROChoreographer::render} already gates that work on
     * {@code Left || Monocular}, so one eye is captured rather than a stereo pair.
     * The choreographer blits back to the display after handing the frame over, so
     * recording does not blank the headset.
     *
     * <p><b>A capture of a passthrough scene does not contain the room.</b> The
     * swapchain is cleared transparent and the camera feed is composited by the OS
     * beneath our projection layer, so what comes back is the virtual content on
     * transparency. Compositing the real world needs the passthrough camera API and
     * is tracked separately.
     *
     * @return the recorder, or {@code null} if the XR session has not produced
     *         swapchains yet — retry once a scene is rendering.
     */
    @Override
    public ViroMediaRecorder getRecorder() {
        if (mMediaRecorder == null) {
            if (mNativeRenderer == null) {
                return null;
            }
            // No Android surface here, so there is no view size to record at: the
            // frame measures one eye's swapchain image. Zero means the session has
            // not created them yet, and a recorder sized 0x0 would fail on its first
            // capture rather than on construction, which is harder to diagnose.
            int width  = mNativeRenderer.getEyeWidth();
            int height = mNativeRenderer.getEyeHeight();
            if (width <= 0 || height <= 0) {
                return null;
            }
            mMediaRecorder = new ViroMediaRecorder(getContext(), mNativeRenderer, width, height);
            mMediaRecorder.setHeadsetPassthrough(getContext(), mNativeRenderer);
        }
        return mMediaRecorder;
    }

    @Override
    public void setScene(Scene scene) {
        if (scene == mCurrentScene) {
            return;
        }
        if (mCurrentScene instanceof ARScene) {
            ((ARScene) mCurrentScene).setHeadsetContext(null);
        }
        super.setScene(scene);
        if (scene instanceof ARScene) {
            ((ARScene) scene).setHeadsetContext(getContext());
        }
        // If the renderer is not yet initialized (waiting for host Activity to
        // resume), the scene is applied later inside initRenderer().
        if (mNativeRenderer != null) {
            attachScene(scene);
        }
    }

    private void attachScene(Scene scene) {
        mNativeRenderer.setSceneController(scene.mNativeRef, 0.5f);
        if (scene instanceof ARScene) {
            // PlatformUtil enqueues the native session attachment on this same FIFO.
            // Return to the UI thread before checking targets or opening the camera.
            mRenderQueue.queueEvent(() -> post(() -> {
                if (!mDestroyed && mCurrentScene == scene) {
                    ((ARScene) scene).onHeadsetSessionAttached();
                }
            }));
        }
    }

    // ── Renderer-config setters ──────────────────────────────────────────────────
    // These are called by Fabric during view mount (via VRT3DSceneNavigator props),
    // which can run before the native Renderer is created (we defer xrCreateSession
    // to the host Activity's first onActivityResumed). Cache the value on
    // mRendererConfig so it is picked up when the Renderer is constructed in
    // initRenderer(); only forward to super (which calls into the native renderer)
    // once mNativeRenderer is non-null.

    @Override
    public void setShadowsEnabled(boolean enabled) {
        if (mRendererConfig != null) mRendererConfig.setShadowsEnabled(enabled);
        if (mNativeRenderer != null) super.setShadowsEnabled(enabled);
    }

    @Override
    public void setHDREnabled(boolean enabled) {
        if (mRendererConfig != null) mRendererConfig.setHDREnabled(enabled);
        if (mNativeRenderer != null) super.setHDREnabled(enabled);
    }

    @Override
    public void setPBREnabled(boolean enabled) {
        if (mRendererConfig != null) mRendererConfig.setPBREnabled(enabled);
        if (mNativeRenderer != null) super.setPBREnabled(enabled);
    }

    @Override
    public void setBloomEnabled(boolean enabled) {
        if (mRendererConfig != null) mRendererConfig.setBloomEnabled(enabled);
        if (mNativeRenderer != null) super.setBloomEnabled(enabled);
    }

    /** @hide */
    @Override
    public void setDebug(boolean debug) {
        // no-op — debug HUD not used on Quest; setDebugHUDEnabled() inherited from
        // ViroView is null-guarded indirectly by VRT3DSceneNavigator only calling
        // it after construction. Override here to be safe.
        // (setDebugHUDEnabled in the parent is final, so we can't override it
        // directly — the parent's null-deref is gated by the VRT delegate.)
    }

    /** @hide */
    @Override
    public void setVRModeEnabled(boolean vrModeEnabled) {
        // no-op — OpenXR is always in VR mode
    }

    /** @hide */
    @Override
    public String getPlatform() {
        return "openxr";
    }

    // ── Activity lifecycle ────────────────────────────────────────────────────────

    /** @hide */
    @Override
    public void onActivityCreated(Activity activity, Bundle bundle) {
        // no-op
    }

    /** @hide */
    @Override
    public void onActivityStarted(Activity activity) {
        if (mWeakActivity.get() != activity || mNativeRenderer == null) {
            return;
        }
        mNativeRenderer.onStart();
    }

    /** @hide */
    @Override
    public void onActivityResumed(Activity activity) {
        // First-time init: bind to the Activity that actually hosts this view.
        // The Activity passed to the constructor may have been the wrong one
        // (e.g. MainActivity for a view mounted into VRActivity in dual-activity
        // Quest setups). The host is identified by its window owning our root.
        if (mNativeRenderer == null) {
            if (!isAttachedToWindow()
                    || activity.getWindow() == null
                    || activity.getWindow().getDecorView() != getRootView()) {
                return;
            }
            mWeakActivity = new WeakReference<>(activity);
            initRenderer(activity);
        }
        if (mWeakActivity.get() != activity || mNativeRenderer == null) {
            return;
        }
        if (mResumed) {
            return;  // already running; native onResume is idempotent but skip the JNI hop
        }
        mResumed = true;
        // onResume starts the OpenXR render thread in C++.
        mNativeRenderer.onResume();
    }

    /** @hide */
    @Override
    public void onActivityPaused(Activity activity) {
        if (mWeakActivity.get() != activity || mNativeRenderer == null) {
            return;
        }
        if (!mResumed) {
            return;
        }
        mResumed = false;
        mNativeRenderer.onPause();
    }

    /** @hide */
    @Override
    public void onActivityStopped(Activity activity) {
        if (mWeakActivity.get() != activity || mNativeRenderer == null) {
            return;
        }
        // onStop joins the render thread in C++.
        mNativeRenderer.onStop();
    }

    /** @hide */
    @Override
    public void onActivitySaveInstanceState(Activity activity, Bundle bundle) {
        // no-op
    }

    /** @hide */
    @Override
    public void onActivityDestroyed(Activity activity) {
        // Only dispose when our host Activity is destroyed. We are now registered
        // with the Application's ActivityLifecycleCallbacks so we receive
        // onActivityDestroyed for *every* Activity in the process — including
        // MainActivity, which may finish independently of VRActivity in the
        // dual-activity setup. Disposing on the wrong Activity would tear down
        // the OpenXR session while VR is still running.
        if (mWeakActivity.get() != activity) {
            return;
        }
        this.dispose();
    }

    /** @hide */
    @Override
    public void dispose() {
        if (mMediaRecorder != null) {
            mMediaRecorder.dispose();
            mMediaRecorder = null;
        }
        if (mApplication != null) {
            mApplication.unregisterActivityLifecycleCallbacks(this);
            mApplication = null;
        }
        if (mCurrentScene instanceof ARScene) {
            ((ARScene) mCurrentScene).setHeadsetContext(null);
        }
        super.dispose();
        // Destroying the renderer answers a request the session was waiting on.
        // One still queued for the renderer thread never reached the session, so
        // it is answered here; a request native already answered ignores this.
        for (SpaceSetupRequest request : new ArrayList<>(mSpaceSetupRequests)) {
            request.onSpaceSetupResult(SpaceSetupListener.STATUS_FAILED,
                    SpaceSetupListener.XR_ERROR_SESSION_LOST);
        }
    }

    // ── Input ─────────────────────────────────────────────────────────────────────

    /** @hide */
    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getKeyCode() == KeyEvent.KEYCODE_VOLUME_UP
                || event.getKeyCode() == KeyEvent.KEYCODE_VOLUME_DOWN) {
            return true;
        }
        if (mNativeRenderer != null) {
            mNativeRenderer.onKeyEvent(event.getKeyCode(), event.getAction());
        }
        return true;
    }

    /** @hide */
    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (mNativeRenderer != null) {
            mNativeRenderer.onTouchEvent(event.getAction(), event.getX(), event.getY());
        }
        return true;
    }

    // ── Callbacks from native (VROSceneRendererOpenXR) ─────────────────────────────

    /**
     * Called by native code (render thread) when the B or Y controller button is
     * pressed. Posts Activity.onBackPressed() to the UI thread so React Native's
     * BackHandler receives the event in VRActivity.
     *
     * @hide
     */
    void onNativeBackButton() {
        Activity activity = mWeakActivity.get();
        if (activity != null) {
            activity.runOnUiThread(activity::onBackPressed);
        }
    }

    /**
     * Called by native code (render thread) when the session gains or loses
     * input focus after its first focus. Posts to the UI thread.
     *
     * @hide
     */
    void onNativeInputFocusChanged(boolean focused) {
        new Handler(Looper.getMainLooper()).post(() -> {
            InputFocusListener listener = mInputFocusListener;
            if (listener != null) {
                listener.onInputFocusChanged(focused);
            }
        });
    }

    /**
     * Told on the UI thread when Horizon OS takes input focus from the scene
     * (its menu, a system dialog, the headset sleeping) and when it gives it
     * back. Meta's store requires a single-player app to pause meanwhile; the
     * renderer keeps drawing, and controller and hand input stops on its own.
     */
    public interface InputFocusListener {
        void onInputFocusChanged(boolean focused);
    }

    public void setInputFocusListener(InputFocusListener listener) {
        mInputFocusListener = listener;
    }

    /**
     * Called by native code (render thread) on the frame a recentre takes
     * effect. Posts to the UI thread.
     *
     * @hide
     */
    void onNativeRoomMoved(float[] move) {
        new Handler(Looper.getMainLooper()).post(() -> {
            RoomMoveListener listener = mRoomMoveListener;
            if (listener != null) {
                listener.onRoomMoved(move);
            }
        });
    }

    /**
     * Told on the UI thread when the scene's coordinates move against the room:
     * a recentre, or the headset waking. A point fixed in the room was at p and
     * is now at {@code move} times p ({@code move} is a column-major 4x4).
     * Room planes follow on their own; content an app placed in the room at
     * scene coordinates follows only if the app applies {@code move} to it.
     * Content left alone follows the wearer, which is what a recentre is for.
     */
    public interface RoomMoveListener {
        void onRoomMoved(float[] move);
    }

    public void setRoomMoveListener(RoomMoveListener listener) {
        mRoomMoveListener = listener;
    }

    /**
     * Layout of the array a {@link HandJointsListener} receives. It mirrors
     * VROHandJointsOpenXR.h. Each hand takes {@link #FLOATS_PER_HAND} floats,
     * left hand at {@link #LEFT_HAND_OFFSET}, right at {@link #RIGHT_HAND_OFFSET}:
     * <ul>
     *   <li>{@code [hand + ACTIVE]}: 1 while the runtime tracks the hand
     *       ({@code XrHandJointLocationsEXT.isActive}), else 0 and every joint is 0.</li>
     *   <li>{@code [jointOffset(hand, j) + POSITION_X .. POSITION_Z]}: position in
     *       metres, in scene (world) coordinates.</li>
     *   <li>{@code [jointOffset(hand, j) + ORIENTATION_X .. ORIENTATION_W]}: orientation quaternion.</li>
     *   <li>{@code [jointOffset(hand, j) + RADIUS]}: joint radius in metres.</li>
     *   <li>{@code [jointOffset(hand, j) + FLAGS]}: the joint's {@code XrSpaceLocationFlags};
     *       {@link #FLAG_POSITION_VALID} is set when the position can be used.</li>
     * </ul>
     * Joint indices {@code j} follow {@code XrHandJointEXT} (XR_EXT_hand_tracking,
     * XR_HAND_JOINT_SET_DEFAULT_EXT): {@link #JOINT_PALM} 0, {@link #JOINT_WRIST} 1,
     * then thumb metacarpal, proximal, distal, tip (2-5), index metacarpal,
     * proximal, intermediate, distal, tip (6-10), middle (11-15), ring (16-20)
     * and little (21-25).
     */
    public static final class HandJoints {
        private HandJoints() {}

        public static final int JOINT_COUNT     = 26;
        public static final int FLOATS_PER_JOINT = 9;
        public static final int FLOATS_PER_HAND = 1 + JOINT_COUNT * FLOATS_PER_JOINT;
        public static final int FLOAT_COUNT     = 2 * FLOATS_PER_HAND;
        public static final int LEFT_HAND_OFFSET  = 0;
        public static final int RIGHT_HAND_OFFSET = FLOATS_PER_HAND;

        public static final int ACTIVE        = 0;
        public static final int POSITION_X    = 0;
        public static final int POSITION_Y    = 1;
        public static final int POSITION_Z    = 2;
        public static final int ORIENTATION_X = 3;
        public static final int ORIENTATION_Y = 4;
        public static final int ORIENTATION_Z = 5;
        public static final int ORIENTATION_W = 6;
        public static final int RADIUS        = 7;
        public static final int FLAGS         = 8;

        public static final int FLAG_ORIENTATION_VALID   = 0x1;
        public static final int FLAG_POSITION_VALID      = 0x2;
        public static final int FLAG_ORIENTATION_TRACKED = 0x4;
        public static final int FLAG_POSITION_TRACKED    = 0x8;

        public static final int JOINT_PALM  = 0;
        public static final int JOINT_WRIST = 1;

        /** Index of joint {@code joint}'s first float for the hand starting at {@code handOffset}. */
        public static int jointOffset(int handOffset, int joint) {
            return handOffset + 1 + joint * FLOATS_PER_JOINT;
        }
    }

    /**
     * Receives both hands' joints once per rendered frame while hand tracking is
     * on, on the render thread. Frames where neither hand is tracked are not
     * delivered, except the first one after tracking is lost, so a listener can
     * clear its hands. {@code joints} is laid out as {@link HandJoints} describes.
     * The array is reused for every frame: read it during the call, and copy
     * what must outlive it. Keep the callback short; it delays the frame.
     */
    public interface HandJointsListener {
        void onHandJoints(float[] joints);
    }

    /**
     * Receives the active Logitech MX Ink sample on the render thread. Layout:
     * active, tracked, hand, tipForce, middleForce, frontClick, frontDoubleTap,
     * backClick, backDoubleTap, systemClick, docked, tip xyz+quat, aim xyz+quat,
     * grip xyz+quat, then the pose time as whole seconds and the milliseconds
     * within that second. The array is reused; copy values that outlive the
     * callback and keep work short.
     */
    public interface SpatialStylusListener {
        void onSpatialStylus(float[] sample);
    }

    public void setSpatialStylusListener(SpatialStylusListener listener) {
        mSpatialStylusListener = listener;
        if (mNativeRenderer != null) {
            mNativeRenderer.setSpatialStylusEnabled(listener != null);
        }
    }

    /** Called by native code on the render thread with the reused sample array. */
    void onNativeSpatialStylus(float[] sample) {
        SpatialStylusListener listener = mSpatialStylusListener;
        if (listener != null) listener.onSpatialStylus(sample);
    }

    /**
     * Set the hand joints listener, or {@code null} to stop the reports. With no
     * listener the renderer does no per-frame joint work for it. Quest only; a
     * runtime without XR_EXT_hand_tracking never calls the listener.
     */
    public void setHandJointsListener(HandJointsListener listener) {
        mHandJointsListener = listener;
        if (mNativeRenderer != null) {
            mNativeRenderer.setHandJointsEnabled(listener != null);
        }
    }

    /**
     * Called by native code on the render thread with the reused joints array.
     *
     * @hide
     */
    void onNativeHandJoints(float[] joints) {
        HandJointsListener listener = mHandJointsListener;
        if (listener != null) {
            listener.onHandJoints(joints);
        }
    }

    /**
     * Called by native code on the UI thread with the newest hand joints, at
     * most 30 times a second. A hand that is not tracked is null.
     *
     * @hide
     */
    void onNativeHandUpdate(float[] left, float[] right) {
        HandUpdateListener listener = mHandUpdateListener;
        if (listener != null) {
            listener.onHandUpdate(left, right);
        }
    }

    /**
     * Told on the UI thread where the tracked hands' joints are, at most 30
     * times a second while either hand is tracked, and once when neither is
     * any longer. Updates the UI thread has not taken yet are replaced by the
     * newest, never queued.
     * <p>
     * A hand that is not tracked is null. A tracked hand is {@link #HAND_JOINT_COUNT}
     * joints in XR_EXT_hand_tracking order from the wrist (wrist; thumb
     * metacarpal, proximal, distal, tip; then index, middle, ring and little
     * metacarpal, proximal, intermediate, distal, tip; the palm is left out),
     * each as x, y, z in metres in scene coordinates and its radius in metres:
     * {@link #HAND_JOINT_COUNT} times 4 floats.
     */
    public interface HandUpdateListener {
        void onHandUpdate(float[] left, float[] right);
    }

    /** Joints in each hand of a {@link HandUpdateListener} update. */
    public static final int HAND_JOINT_COUNT = 25;

    /**
     * Set the listener for hand joints, or null to stop them. While no listener
     * is set the renderer neither copies nor sends any joints.
     */
    public void setHandUpdateListener(HandUpdateListener listener) {
        mHandUpdateListener = listener;
        boolean enabled = listener != null;
        if (enabled == mHandUpdateEnabled) {
            return;
        }
        mHandUpdateEnabled = enabled;
        if (mNativeRenderer != null) {
            mNativeRenderer.setHandUpdateEnabled(enabled);
        }
    }

    /**
     * Called by native code each frame on the render thread so that queued
     * Java callbacks (frame listeners) are executed on the correct thread.
     *
     * @hide
     */
    void onDrawFrame() {
        for (FrameListener listener : mFrameListeners) {
            listener.onDrawFrame();
        }
    }
}
