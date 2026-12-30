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

package com.viro.core;

//#IFDEF 'viro_react'
import com.viro.core.internal.ARDeclarativeNode;
//#ENDIF
import android.content.Context;
import android.graphics.Color;
import android.net.Uri;
import android.util.Log;

import java.util.EnumSet;
import java.util.HashMap;
import java.util.Map;

/**
 * ARScene blends virtual 3D content with the device camera's view of the real world. Similar to a
 * normal {@link Scene}, an ARScene contains a hierarchy of {@link Node} objects representing the
 * virtual 3D world. Behind these objects the camera's live video feed is rendered. ARScene ensures
 * the two worlds -- real and virtual -- stay in sync with a unified coordinate system.
 * <p>
 * There are two ways to add virtual content to the ARScene. The first is to simply place content
 * manually. The origin of the coordinate system is the <i>initial</i> position of the user, and the
 * scale is meters. To add content you only need to set the position of the {@link Node} within this
 * coordinate system, and add it to the scene graph.
 * <p>
 * The second way to add virtual content is to use {@link ARAnchor}. ARAnchors represent features
 * detected in the real-world. You can associate (or "anchor") your content to these features by
 * adding your content to the {@link ARNode} that corresponds to each detected ARAnchor. To do this,
 * implement the ARScene {@link Listener}. The {@link Listener} callbacks are invoked whenever
 * {@link ARAnchor}s are found (or updated, or removed) in the real-world.
 * <p>
 * For a higher level guide on building AR in Viro, refer to the <a
 * href="https://virocore.viromedia.com/docs/augmented-reality-ar">Augmented Reality Guide</a>.
 */
public class ARScene extends Scene {
    // dispose() zeroes mNativeRef while callers can still hold this object (a torn-down
    // React scene, an app's own field), and every native entry point dereferences the ref
    // unchecked. So each public method that reaches native code answers here first: with
    // this error on its callback, or a "nothing there" value. Matches the JNI's own message.
    private static final String DISPOSED_ERROR = "AR scene is gone";

    /**
     * Callback interface for ARScene events. These include the detection of ambient light and the
     * tracking of real-world features.
     */
    public interface Listener {

        /**
         * Invoked when tracking is initialized and functional.
         *
         * @deprecated Use {@link #onTrackingUpdated(TrackingState, TrackingStateReason)}.
         */
        // TODO VIRO-3172: Remove deprecated onTrackingInitialized callback in future releases.
        @Deprecated
        void onTrackingInitialized();

        /**
         * Invoked when the tracking state of the device changes. {@link TrackingState}
         * indicates how well the device is able to track its position within the real world.
         * Tracking state is subject to lighting conditions, the speed at which the device is
         * moving, and other environmental factors.
         *
         * @param state  The {@link TrackingState} of the device.
         * @param reason Should the tracking state be sub-optimal, the {@link TrackingStateReason}
         *               indicates why.
         */
        void onTrackingUpdated(TrackingState state, TrackingStateReason reason);

        /**
         * Invoked when the AR system's estimation of the current ambient light levels are
         * updated. These values can be pumped into an {@link AmbientLight} to match the
         * lighting used by the virtual world to the lighting observed in the real world.
         *
         * @param intensity The light intensity detected, in lumens.
         * @param color     The color of the light detected in RGB [0, 1].
         */
        void onAmbientLightUpdate(float intensity, Vector color);

        /**
         * Invoked once when depth data first becomes available for the session (via the
         * ARCore Depth API). After this fires, hit tests can return DepthPoints. Optional;
         * defaults to a no-op so existing listeners are unaffected.
         */
        default void onDepthReady() {}

        /**
         * Invoked when a real-world {@link ARAnchor} is detected. You can associate virtual
         * content with this new anchor by adding said content to the associated {@link ARNode}.
         * Note that the {@link ARNode} is automatically added to the Scene, and will be
         * continually updated to stay in the sync with the anchor as the anchor's properties,
         * orientation, or position change.
         *
         * @param anchor The detected {@link ARAnchor} representing a real-world feature.
         * @param arNode The virtual world {@link ARNode} associated with the ARAnchor.
         */
        void onAnchorFound(ARAnchor anchor, ARNode arNode);

        /**
         * Invoked when a real-world {@link ARAnchor} is updated. This occurs when the AR tracking
         * system refines its estimation about the size or orientation or position of an ARAnchor,
         * or when other underlying properties of the anchor change.
         *
         * @param anchor The {@link ARAnchor} that was updated.
         * @param arNode The {@link ARNode} corresponding to the anchor.
         */
        void onAnchorUpdated(ARAnchor anchor, ARNode arNode);

        /**
         * Invoked when an {@link ARAnchor} is removed from the world. This occurs if the AR
         * tracking system loses confidence in the ARAnchor and can no longer place it, or when an
         * ARAnchor gets subsumed by another: for example, if the tracking system realizes that two
         * separate horizontal planes are actually one larger plane.
         *
         * @param anchor The {@link ARAnchor} that was removed.
         * @param arNode The corresponding {@link ARNode}, which is also removed from the Scene.
         */
        void onAnchorRemoved(ARAnchor anchor, ARNode arNode);
    }

    /**
     * Callback interface for responding to anchor hosting requests. See {@link
     * #hostCloudAnchor(ARAnchor, CloudAnchorHostListener)} for more details.
     */
    public interface CloudAnchorHostListener {

        /**
         * Invoked upon the successful hosting of a cloud anchor. When a local {@link ARAnchor} is
         * hosted, it replaced by a new "cloud" ARAnchor, which is provided in this callback. The
         * cloud anchor has a unique cloud anchor ID which you can retrieve via {@link
         * ARAnchor#getCloudAnchorId()}. Other clients can use this ID with {@link
         * #resolveCloudAnchor(String, CloudAnchorResolveListener)} to pull down this same anchor,
         * creating a shared AR experience.
         * <p>
         * You can also use this callback to add additional content to the given ARNode in response
         * to its successful hosting. The ARNode provided here is the same ARNode that was
         * associated with the local ARAnchor that was hosted: it contains all the content it
         * had previously, except now it belongs to the cloud anchor.
         * <p>
         *
         * @param cloudAnchor The new, successfully hosted, cloud anchor.
         * @param arNode      The ARNode that is attached and synchronized to the cloud anchor, to
         *                    which you can add virtual content. This is the same ARNode that was
         *                    associated with the local ARAnchor prior to its hosting.
         */
        public void onSuccess(ARAnchor cloudAnchor, ARNode arNode);

        /**
         * Invoked when hosting fails. Hosting can fail for a number of reasons: no network access,
         * limited AR tracking, or misconfiguration. The error message is provided in the callback.
         *
         * @param error The error message.
         */
        public void onFailure(String error);
    }

    /**
     * The state of an in-progress (or not-yet-started) AR session recording.
     * See {@link #getRecordingStatus()}. Mirrors native's VROARRecordingStatus
     * (VROARSession.h) — ordinals must stay in sync with that enum.
     */
    public enum RecordingStatus {
        NONE, RECORDING, IO_ERROR, UNSUPPORTED
    }

    /**
     * What a finished recording wrote, returned by {@link #stopRecording()} once video.mp4,
     * session.jsonl and any depth files are complete.
     */
    public static final class RecordingResult {
        /** True when every file was written and closed and at least one frame was recorded. */
        public final boolean success;
        /** Why the recording failed, or null on success. */
        public final String error;
        /** Seconds from the first to the last recorded frame. */
        public final double durationSec;
        /** Camera frames recorded, one {@code pose} line each in session.jsonl. */
        public final int frames;
        /** Depth frames written under depth/; 0 for a recording without depth. */
        public final int depthFrames;
        /** {@code pose} lines carrying a {@code gps} object. */
        public final int gpsFixes;
        /** Size in bytes of every file written, or -1 when unknown. */
        public final long bytes;

        public RecordingResult(boolean success, String error, double durationSec, int frames,
                               int depthFrames, int gpsFixes, long bytes) {
            this.success = success;
            this.error = error;
            this.durationSec = durationSec;
            this.frames = frames;
            this.depthFrames = depthFrames;
            this.gpsFixes = gpsFixes;
            this.bytes = bytes;
        }
    }

    /**
     * Options for {@link #startRecording(String, Context, RecordingOptions, RecordingStartListener)}.
     */
    public static final class RecordingOptions {
        /** Also record ARCore's depth; see {@link #startRecording(String, Context, boolean, RecordingStartListener)}. */
        public boolean depth;
        /**
         * Longest exposure in seconds; 0 for the camera's own. ARCore cannot set the exposure,
         * so this is ignored on Android; it exists so one set of options fits both platforms.
         */
        public double maxExposureSeconds;
        /**
         * Turn the torch on while recording. Setting it reconfigures ARCore once, before the
         * first frame. It lights only a few metres and moves with the phone.
         */
        public boolean torch;
        /** Encode video.mp4 as HEVC where the device has an encoder for the camera's size. */
        public boolean hevc;
        /** Video bitrate in bits per second; 0 for the default (11 Mbps). */
        public int bitrate;
    }

    /**
     * The camera's conditions for a scan at the last frame. See
     * {@link #getCaptureConditions()}. Values below zero are unknown.
     */
    public static final class CaptureConditions {
        /** False until a frame has been seen. */
        public final boolean valid;
        /** Sensor exposure of the last frame, in seconds. */
        public final double exposureSeconds;
        /** Sensor sensitivity (ISO). */
        public final double iso;
        /** ARCore's pixel intensity (0..1, about 0.5 when well lit). */
        public final double lightIntensity;
        public final boolean trackingNormal;
        /** Camera turning speed, smoothed over about 0.3 s. */
        public final double angularSpeedDegPerSec;
        /** Motion blur from turning at this exposure, in pixels of a 1440 px wide photo. */
        public final double predictedBlurPx;
        /** Exposure or light says the scene is dark. */
        public final boolean dark;

        CaptureConditions(double[] v) {
            valid = v != null && v.length >= 9 && v[0] != 0;
            exposureSeconds = valid ? v[1] : -1;
            iso = valid ? v[2] : -1;
            lightIntensity = valid ? v[3] : -1;
            trackingNormal = !valid || v[5] != 0;
            angularSpeedDegPerSec = valid ? v[6] : 0;
            predictedBlurPx = valid ? v[7] : -1;
            dark = valid && v[8] != 0;
        }
    }

    /**
     * Callback interface for {@link #startRecording(String, Context, RecordingStartListener)}.
     */
    public interface RecordingStartListener {
        /** Invoked once recording has actually started (files created, sensors/encoder running). */
        void onSuccess();
        /** Invoked if recording could not start, or if it fails mid-stream (encoder/IO error). */
        void onFailure(String error);
    }

    /**
     * Callback interface for responding to anchor resolution requests. See {@link
     * #resolveCloudAnchor(String, CloudAnchorResolveListener)} for more details.
     */
    public interface CloudAnchorResolveListener {

        /**
         * Invoked upon the successful resolution of a cloud anchor. The provided ARAnchor has
         * been found and synchronized with the cloud, and the given ARNode has been attached
         * to it. You can use the ARNode to start adding content that will remain synchronized
         * with the cloud anchor.
         *
         * @param anchor The new, successfully resolved, cloud anchor.
         * @param arNode The ARNode attached and synchronized to the cloud anchor, to which you
         *               can add virtual content.
         * @param resolvedTransform Opaque CSV-encoded transform for this resolved anchor (WS-C).
         *               Thread it into {@code loadWorldMeshFromFile} to attach a mesh snapshot
         *               hosted alongside this anchor. Treat as opaque; do not parse.
         */
        public void onSuccess(ARAnchor anchor, ARNode arNode, String resolvedTransform);

        /**
         * Invoked when the system fails to resolve an anchor. Anchor resolution can fail for a
         * number of reasons: invalid anchor ID, no network access, limited AR tracking, or
         * misconfiguration. The error message is provided in the callback.
         *
         * @param error The error message.
         */
        public void onFailure(String error);
    }

    // ========================================================================
    // Geospatial API Interfaces and Types
    // ========================================================================

    /**
     * Earth tracking state for the ARCore Geospatial API.
     */
    public enum EarthTrackingState {
        /**
         * Geospatial tracking is enabled and working.
         */
        ENABLED,
        /**
         * Geospatial tracking is paused (e.g., AR session paused).
         */
        PAUSED,
        /**
         * Geospatial tracking is stopped or not initialized.
         */
        STOPPED,
        /**
         * WS-D: GPS fix acquired but not yet within the accuracy threshold —
         * appended last to keep the native ordinal mapping in
         * {@link #getEarthTrackingState()} stable for ENABLED/PAUSED/STOPPED.
         */
        LOCALIZING
    }

    /**
     * VPS (Visual Positioning System) availability at a location.
     */
    public enum VPSAvailability {
        /**
         * VPS is available at this location.
         */
        AVAILABLE,
        /**
         * VPS is not available at this location.
         */
        UNAVAILABLE,
        /**
         * VPS availability is unknown.
         */
        UNKNOWN
    }

    /**
     * Type of geospatial anchor.
     */
    public enum GeospatialAnchorType {
        /**
         * WGS84 anchor - positioned using absolute WGS84 coordinates.
         */
        WGS84,
        /**
         * Terrain anchor - positioned relative to terrain surface.
         */
        TERRAIN,
        /**
         * Rooftop anchor - positioned relative to building rooftop.
         */
        ROOFTOP
    }

    /**
     * Represents the camera's geospatial pose including location, orientation, and accuracy.
     */
    public static class GeospatialPose {
        /** Latitude in degrees */
        public double latitude;
        /** Longitude in degrees */
        public double longitude;
        /** Altitude in meters above the WGS84 ellipsoid */
        public double altitude;
        /** Heading in degrees (0 = North, 90 = East) */
        public double heading;
        /** Orientation quaternion [x, y, z, w] in EUS frame */
        public float[] quaternion;
        /** Horizontal accuracy in meters (95% confidence) */
        public double horizontalAccuracy;
        /** Vertical accuracy in meters (95% confidence) */
        public double verticalAccuracy;
        /** Heading accuracy in degrees (95% confidence) */
        public double headingAccuracy;
        /** Orientation yaw accuracy in degrees (95% confidence) */
        public double orientationYawAccuracy;

        public GeospatialPose() {
            quaternion = new float[4];
        }
    }

    /**
     * Represents a geospatial anchor.
     */
    public static class GeospatialAnchor {
        /** Unique identifier for this anchor */
        public String anchorId;
        /** Type of geospatial anchor */
        public GeospatialAnchorType type;
        /** Latitude in degrees */
        public double latitude;
        /** Longitude in degrees */
        public double longitude;
        /** Altitude in meters */
        public double altitude;
        /** Heading in degrees */
        public double heading;
        /** Position in world coordinates [x, y, z] */
        public float[] position;

        public GeospatialAnchor() {
            position = new float[3];
        }
    }

    /**
     * Callback interface for VPS availability checks.
     */
    public interface VPSAvailabilityListener {
        void onResult(VPSAvailability availability);
    }

    /**
     * Callback interface for geospatial anchor creation.
     */
    public interface GeospatialAnchorListener {
        void onSuccess(GeospatialAnchor anchor);
        void onFailure(String error);
    }

    /** Callback for hosting a geospatial anchor to the ReactVision backend. */
    public interface HostGeospatialAnchorListener {
        void onSuccess(String platformUuid);
        void onFailure(String error);
    }

    /**
     * Callback interface for geospatial pose retrieval.
     */
    public interface GeospatialPoseListener {
        void onSuccess(GeospatialPose pose);
        void onFailure(String error);
    }

    /**
     * Callback interface for responding to requests for loading AR image databases. Used by
     * {@link ARScene#loadARImageDatabase(Uri, LoadARImageDatabaseListener)}.
     */
    public interface LoadARImageDatabaseListener {

        /**
         * Invoked if the AR image database at the provided {@link Uri} was successfully loaded.
         */
        void onSuccess();

        /**
         * Invoked if the AR image database at the given {@link Uri} failed to load.
         *
         * @param error The error message.
         */
        void onFailure(String error);
    }

    /**
     * Values representing position tracking quality. You can respond to changes in AR tracking
     * quality through {@link Listener#onTrackingUpdated(TrackingState, TrackingStateReason)}.
     */
    public enum TrackingState {
        /**
         * Tracking is unavailable: the camera's position in the world is not known.
         */
        UNAVAILABLE(1),

        /**
         * Tracking is available, but the camera's position in the world may be inaccurate and
         * should not be used with confidence.
         */
        LIMITED(2),

        /**
         * Camera position tracking is providing optimal results.
         */
        NORMAL(3);

        private int mTypeId;
        TrackingState(int flag){
            mTypeId = flag;
        }
        public int getId(){
            return mTypeId;
        }
    };

    /**
     * Diagnoses to explain cases where we have limited position tracking quality in AR.
     */
    public enum TrackingStateReason {
        /**
         * Camera position tracking is working optimally.
         */
        NONE(1),

        /**
         * The device is moving too fast for accurate position tracking.
         */
        EXCESSIVE_MOTION(2),

        /**
         * The scene visible to the camera does not contain enough distinguishable features for
         * optimal position tracking.
         */
        INSUFFICIENT_FEATURES(3),

        /**
         * The scene visible to the camera does not contain enough light for optimal position
         * tracking.
         */
        INSUFFICIENT_LIGHT(4);

        private int mTypeId;
        TrackingStateReason(int flag){
            mTypeId = flag;
        }
        public int getId(){
            return mTypeId;
        }
    };

    /**
     * The occlusion mode determines how virtual content is occluded by real-world objects.
     * Occlusion allows virtual objects to be properly hidden behind real-world surfaces,
     * creating a more realistic AR experience.
     */
    public enum OcclusionMode {
        /**
         * No occlusion - virtual objects always render on top of the camera background.
         * This is the default mode.
         */
        DISABLED(0),

        /**
         * Use depth data from the AR framework to occlude virtual objects behind real-world
         * surfaces. This requires device support for depth sensing (e.g., ARCore Depth API).
         */
        DEPTH_BASED(1),

        /**
         * Only occlude virtual objects behind detected people. This mode is optimized for
         * people occlusion and may be more efficient than full depth-based occlusion.
         * Requires device support for person segmentation.
         */
        PEOPLE_ONLY(2),

        /**
         * Activates depth sensing WITHOUT occlusion rendering. Virtual objects will NOT be
         * occluded by real-world surfaces, but depth data will be available for hit tests
         * (DepthPoint type) and distance measurement. Requires ARCore Depth API support.
         */
        DEPTH_ONLY(3);

        private int mTypeId;
        OcclusionMode(int id) {
            mTypeId = id;
        }
        public int getId() {
            return mTypeId;
        }
    };

    private Listener mListener = null;
    private LoadARImageDatabaseListener mLoadARImageDatabaseListener;
    private long mNativeARDelegateRef;
    private boolean mHasTrackingInitialized = false;
    private Map<String, CloudAnchorHostListener> mCloudAnchorHostCallbacks = new HashMap<>();
    private Map<String, CloudAnchorResolveListener> mCloudAnchorResolveCallbacks = new HashMap<>();

    // AR Session Recording API state. mSessionRecorder does the actual work
    // (MediaCodec/MediaMuxer/SensorManager/file I/O — see ARSessionRecorder);
    // this class only bridges native's per-frame calls to it.
    // stopRecording() may run off the UI thread.
    private volatile com.viro.core.internal.ARSessionRecorder mSessionRecorder;
    // On a headset (OpenXR session), the frames come from the passthrough camera.
    private volatile com.viro.core.internal.PassthroughRecordingSource mPassthroughSource;
    private volatile boolean mPassthroughRecording;
    // Start and stop run on their own threads; taking or setting mSessionRecorder under this lock makes
    // each stop own one recorder, so a second stop answers "Not recording" as on iOS.
    private final Object mRecorderLock = new Object();
    // The stop dispose() started for a recording nobody had stopped, until stopRecording() reads it.
    private java.util.concurrent.FutureTask<RecordingResult> mDisposeStop;
    // dispose() frees mNativeRef; stopRecording() can run on another thread at the same
    // moment, so its check and use of the ref happen under this lock, as does the free.
    private final Object mNativeRefLock = new Object();
    private RecordingStartListener mRecordingStartListener;

    // Geospatial API state
    private boolean mGeospatialModeEnabled = false;
    private Map<String, GeospatialAnchorListener> mGeospatialAnchorCallbacks = new HashMap<>();
    private Map<String, HostGeospatialAnchorListener> mHostGeospatialAnchorCallbacks = new HashMap<>();
    private Map<String, VPSAvailabilityListener> mVPSAvailabilityCallbacks = new HashMap<>();
    private GeospatialPoseListener mGeospatialPoseCallback = null;

    /**
     * Callback for ReactVision geospatial CRUD operations.
     * jsonData: serialised JSON string (single anchor or array), empty for delete
     */
    public interface RvGeospatialCallback {
        void onResult(boolean success, String jsonData, String error);
    }

    private Map<String, RvGeospatialCallback> mRvGeospatialCallbacks = new HashMap<>();

    /**
     * Construct a new ARScene.
     */
    public ARScene() {
        mNativeARDelegateRef = nativeCreateARSceneDelegate(mNativeRef);
    }

    /**
     * Constructor for the declarative session.
     *
     * @hide
     * @param declarative
     */
    //#IFDEF 'viro_react'
    public ARScene(boolean declarative) {
        super(true); // Invoke the dummy constructor
        long nativeRef = nativeCreateARSceneControllerDeclarative();
        setSceneRef(nativeRef);
        mNativeARDelegateRef = nativeCreateARSceneDelegate(mNativeRef);
    }
    //#ENDIF

    /**
     * Invoked only by the default (no-arg) constructor.
     *
     * @hide
     */
    @Override
    protected long createNativeScene() {
        return nativeCreateARSceneController();
    }

    @Override
    protected void finalize() throws Throwable {
        try {
            dispose();
        } finally {
            super.finalize();
        }
    }

    /**
     * Release native resources associated with this ARScene.
     */
    @Override
    public void dispose() {
        stopHeadsetImageTracking();
        stopPassthroughSource();
        stopRecordingOnDispose();
        synchronized (mNativeRefLock) {
            if (mNativeRef != 0) {
                nativeStopRecordingIfOwner(mNativeRef);
            }
            super.dispose();
        }
        if (mNativeARDelegateRef != 0) {
            nativeDestroyARSceneDelegate(mNativeARDelegateRef);
            mNativeARDelegateRef = 0;
        }
    }

    // A scene torn down mid-recording: its recorder thread would otherwise wait for frames
    // forever. Finished off this thread, since stop() blocks; a stopRecording() already on its
    // way gets the result from mDisposeStop. The native recording is stopped in dispose() only
    // when it is this scene's: the session is shared, and may be recording for another scene.
    private void stopRecordingOnDispose() {
        java.util.concurrent.FutureTask<RecordingResult> stop;
        synchronized (mRecorderLock) {
            com.viro.core.internal.ARSessionRecorder recorder = mSessionRecorder;
            if (recorder == null) {
                return;
            }
            mSessionRecorder = null;
            stop = new java.util.concurrent.FutureTask<>(recorder::stop);
            mDisposeStop = stop;
        }
        new Thread(stop, "ViroRecorderStop").start();
    }

    /**
     * Set the {@link Listener} to use for responding to AR events. This enables your application
     * to receive {@link ARAnchor} and {@link ARNode} objects as they are detected by the AR
     * tracking system.
     *
     * @param listener The {@link Listener} to use for this ARScene.
     */
    public void setListener(Listener listener) {
        mListener = listener;
    }

    /**
     * Set to true to display a point cloud representing the rough feature points that the AR
     * tracking system is detecting. This is useful for debugging and analysis, but can also be
     * used for rendering effects.
     *
     * @param displayPointCloud True to display the point cloud, false to remove.
     */
    public void displayPointCloud(boolean displayPointCloud) {
        if (mNativeRef == 0) return;
        nativeDisplayPointCloud(mNativeRef, displayPointCloud);
    }

    /**
     * Create an {@link ARNode} that will be anchored to the given real-world position. Attaching
     * objects to an anchored node is recommended in AR, because the world coordinate system used by
     * the underlying tracking technology may not be stable. By using an {@link ARNode}, you ensure
     * that said node is continually tracked, maintaining its position in the real world. Normal
     * {@link Node} objects can be added as children to the ARNode, and they too will maintain their
     * position relative to the real-world.
     * <p>
     * <b>If AR tracking is limited, this method will return null.</b>
     * <p>
     * The returned {@link ARNode} is automatically added to the Scene, and will be continually
     * updated to stay in the sync with its underlying anchor as the anchor's properties,
     * orientation, or position change.
     * <p>
     * When finished with this ARNode, you must call {@link ARNode#detach()} to remove it from the
     * system. If you do not detach the ARNode, it will continue to receive tracking updates from
     * the AR subsystem, adversely impacting performance.
     * <p>
     *
     * @return New {@link ARNode} anchored to the given position. Returns null if AR tracking is
     * currently limited.
     */
    public ARNode createAnchoredNode(Vector position) {
        return createAnchoredNode(position, Quaternion.makeIdentity());
    }

    /**
     * Create an {@link ARNode} that will be anchored to the given real-world position and rotation.
     * Attaching objects to an anchored node is recommended in AR, because the world coordinate
     * system used by the underlying tracking technology may not be stable. By using an {@link
     * ARNode}, you ensure that said node is continually tracked, maintaining its position in the
     * real world. Normal {@link Node} objects can be added as children to the ARNode, and they too
     * will maintain their position relative to the real-world.
     * <p>
     * <b>If AR tracking is limited, this method will return null.</b>
     * <p>
     * Note that the returned {@link ARNode} is automatically added to the Scene, and will be
     * continually updated to stay in the sync with its underlying anchor as the anchor's
     * properties, orientation, or position change.
     * <p>
     * When finished with this ARNode, you must call {@link ARNode#detach()} to remove it from the
     * system. If you do not detach the ARNode, it will continue to receive tracking updates from
     * the AR subsystem, adversely impacting performance.
     * <p>
     *
     * @return New {@link ARNode} anchored to the given position, with the given rotation. Returns
     * null if AR tracking is currently limited.
     */
    public ARNode createAnchoredNode(Vector position, Quaternion quaternion) {
        if (mNativeRef == 0) {
            return null;
        }
        long nodeRef = nativeCreateAnchoredNode(mNativeRef, position.x, position.y, position.z,
                quaternion.x, quaternion.y, quaternion.z, quaternion.w);
        if (nodeRef != 0) {
            return new ARNode(nodeRef);
        } else {
            Log.e("Viro", "Failed to create an anchored node at position " + position);
            return null;
        }
    }

    /**
     * Reset the point cloud surface to the default values. The point cloud surface is the
     * {@link Surface} that will be used to render each point in the point cloud.
     *
     * @deprecated use {@link ARScene#resetPointCloudQuad()} instead
     */
    public void resetPointCloudSurface() {
        if (mNativeRef == 0) return;
        nativeResetPointCloudSurface(mNativeRef);
    }

    /**
     * Set the {@link Surface} that should be used to render each point in the rendered
     * AR point cloud. This allows you to customize the appearance of the cloud with a
     * textured (or otherwise colored) Surface.
     *
     * @param surface The {@link Surface} to use for representing each point in the cloud.
     * @deprecated use {@link ARScene#setPointCloudQuad(Quad)} instead
     */
    public void setPointCloudSurface(Surface surface) {
        if (mNativeRef == 0) return;
        nativeSetPointCloudSurface(mNativeRef, surface.mNativeRef);
    }

    /**
     * Set the scale factor to use when rendering each point in the AR point cloud.
     *
     * @param scale The scale as a {@link Vector} in X, Y, and Z dimensions.
     * @deprecated use {@link ARScene#setPointCloudQuadScale(Vector)} instead
     */
    public void setPointCloudSurfaceScale(Vector scale) {
        if (mNativeRef == 0) return;
        nativeSetPointCloudSurfaceScale(mNativeRef, scale.x, scale.y, scale.z);
    }

    /**
     * Reset the point cloud quad to the default values. The point cloud quad is the
     * {@link Quad} that will be used to render each point in the point cloud.
     */
    public void resetPointCloudQuad() {
        if (mNativeRef == 0) return;
        nativeResetPointCloudSurface(mNativeRef);
    }

    /**
     * Set the {@link Quad} that should be used to render each point in the rendered
     * AR point cloud. This allows you to customize the appearance of the cloud with a
     * textured (or otherwise colored) Surface.
     *
     * @param quad The {@link Quad} to use for representing each point in the cloud.
     */
    public void setPointCloudQuad(Quad quad) {
        if (mNativeRef == 0) return;
        nativeSetPointCloudSurface(mNativeRef, quad.mNativeRef);
    }

    /**
     * Set the scale factor to use when rendering each point in the AR point cloud.
     *
     * @param scale The scale as a {@link Vector} in X, Y, and Z dimensions.
     */
    public void setPointCloudQuadScale(Vector scale) {
        if (mNativeRef == 0) return;
        nativeSetPointCloudSurfaceScale(mNativeRef, scale.x, scale.y, scale.z);
    }

    /**
     * Set the {@link PointCloudUpdateListener} to use for receiving point cloud updates. The
     * provided listener will receive an updated {@link ARPointCloud} as the point cloud updates.
     *
     * @param listener The {@link PointCloudUpdateListener} to use to receive point cloud updates.
     */
    public void setPointCloudUpdateListener(PointCloudUpdateListener listener) {
        if (listener != null) {
            getRootNode().setPointCloudUpdateListener(listener);
        }
    }

    /**
     * Set the maximum number of points to render when drawing the AR point cloud.
     *
     * @param maxPoints The maximum number of points to render.
     */
    public void setPointCloudMaxPoints(int maxPoints) {
        if (mNativeRef == 0) return;
        nativeSetPointCloudMaxPoints(mNativeRef, maxPoints);
    }

    /**
     * Get the estimated intensity of the lighting in the real-world, in lumens. This value can
     * be applied to an {@link AmbientLight} to make the ambient lighting of your virtual
     * objects closely resemble the ambient lighting detected in the real-world.
     *
     * @return The estimated intensity of the ambient light, in lumens.
     */
    public float getEstimatedAmbientLightIntensity() {
        if (mNativeRef == 0) {
            return 0f;
        }
        return nativeGetAmbientLightIntensity(mNativeRef);
    }

    /**
     * Get the estimated color of the lighting in the real-world, as an RGB vector with values
     * ranging from 0 to 1. The returned color can be applied to an {@link AmbientLight} to make
     * the ambient lighting of your virtual objects closely resemble the ambient lighting detected
     * in the real-world.
     *
     * @return The estimated color of the ambient light, in an RGB [0,1] {@link Vector}.
     */
    public Vector getEstimatedAmbientLightColor() {
        if (mNativeRef == 0) {
            return null;
        }
        float[] color = nativeGetAmbientLightColor(mNativeRef);
        return new Vector(color[0], color[1], color[2]);
    }

    /**
     * @hide
     */
    public void setAnchorDetectionTypes(EnumSet<ViroViewARCore.AnchorDetectionType> enumTypes) {
        if (mNativeRef == 0) return;
        String[] types = new String[enumTypes.size()];
        int i = 0;
        for (ViroViewARCore.AnchorDetectionType type : enumTypes) {
            types[i] = type.getStringValue();
            i++;
        }
        nativeSetAnchorDetectionTypes(mNativeRef, types);
    }

    /**
     * @hide
     */
    //#IFDEF 'viro_react'
    public void addARDeclarativeNode(ARDeclarativeNode node) {
        if (mNativeRef == 0) return;
        nativeAddARNode(mNativeRef, node.mNativeRef);
    }
    //#ENDIF

    /**
     * @hide
     */
    //#IFDEF 'viro_react'
    public void updateARDeclarativeNode(ARDeclarativeNode node) {
        if (mNativeRef == 0) return;
        nativeUpdateARNode(mNativeRef, node.mNativeRef);
    }
    //#ENDIF

    /**
     * @hide
     */
    //#IFDEF 'viro_react'
    public void removeARDeclarativeNode(ARDeclarativeNode node) {
        if (mNativeRef == 0) return;
        nativeRemoveARNode(mNativeRef, node.mNativeRef);
    }
    //#ENDIF

    /**
     * Loads the {@link com.google.ar.core.AugmentedImageDatabase} at the given URI into the AR
     * subsystem. Once loaded, all the images within will be recognized as they appear in the scene.
     * Viro will alert you whenever an instance of any image is found by invoking {@link
     * Listener#onAnchorFound(ARAnchor, ARNode)} with an {@link ARImageAnchor} anchor.
     *
     * @param uri      The URI of the {@link com.google.ar.core.AugmentedImageDatabase}.
     * @param listener Listener to respond to load success or failure.
     */
    public void loadARImageDatabase(Uri uri, LoadARImageDatabaseListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        mLoadARImageDatabaseListener = listener;
        nativeLoadARImageDatabase(mNativeRef, uri.toString(), true);
    }

    /**
     * Unloads a previously loaded {@link com.google.ar.core.AugmentedImageDatabase}.
     */
    public void unloadARImageDatabase() {
        if (mNativeRef == 0) return;
        nativeUnloadARImageDatabase(mNativeRef, true);
    }

    /**
     * Add an {@link ARImageTarget} to the Scene. Once added, Viro will search for this reference
     * image in the real-world, and alert you when an instance is found by invoking
     * {@link Listener#onAnchorFound(ARAnchor, ARNode)} with an {@link ARImageAnchor} anchor.
     *
     * @param target The reference {@link ARImageTarget} you want to find in the real-world.
     * @see ARImageTarget
     */
    public void addARImageTarget(ARImageTarget target) {
        if (mNativeRef == 0) return;
        nativeAddARImageTarget(mNativeRef, target.getNativeRef());
        startHeadsetImageTracking();
    }

    /**
     * Remove an {@link ARImageTarget} from the Scene. Viro will stop searching for this image.
     *
     * @param target The target to stop searching for in the real-world.
     */
    public void removeARImageTarget(ARImageTarget target) {
        if (mNativeRef == 0) return;
        nativeRemoveARImageTarget(mNativeRef, target.getNativeRef());
    }

    /**
     * Set the occlusion mode for this AR scene. When enabled, virtual objects will be properly
     * occluded by real-world surfaces, creating a more realistic AR experience.
     * <p>
     * Occlusion requires device support for depth sensing. Use {@link #isOcclusionSupported()}
     * to check if occlusion is available on the current device before enabling it.
     *
     * @param mode The {@link OcclusionMode} to use.
     * @see #isOcclusionSupported()
     * @see #isOcclusionModeSupported(OcclusionMode)
     */
    public void setOcclusionMode(OcclusionMode mode) {
        if (mNativeRef == 0) return;
        nativeSetOcclusionMode(mNativeRef, mode.getId());
    }

    public void setFrontCameraEnabled(boolean enabled) {
        if (mNativeRef == 0) return;
        nativeSetFrontCameraEnabled(mNativeRef, enabled);
    }

    /**
     * Check if occlusion is supported on the current device. Occlusion requires device support
     * for depth sensing (e.g., ARCore Depth API support).
     *
     * @return true if occlusion is supported, false otherwise.
     */
    public boolean isOcclusionSupported() {
        if (mNativeRef == 0) {
            return false;
        }
        return nativeIsOcclusionSupported(mNativeRef);
    }

    /**
     * Check if the specified occlusion mode is supported on the current device.
     *
     * @param mode The {@link OcclusionMode} to check.
     * @return true if the specified mode is supported, false otherwise.
     */
    public boolean isOcclusionModeSupported(OcclusionMode mode) {
        if (mNativeRef == 0) {
            return false;
        }
        return nativeIsOcclusionModeSupported(mNativeRef, mode.getId());
    }

    /**
     * @hide
     */
    //#IFDEF 'viro_react'
    public void loadARImageDatabaseDeclarative(Uri uri, LoadARImageDatabaseListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        mLoadARImageDatabaseListener = listener;
        nativeLoadARImageDatabase(mNativeRef, uri.toString(), false);
    }
    //#ENDIF

    /**
     * @hide
     */
    //#IFDEF 'viro_react'
    public void unloadARImageDatabaseDeclarative() {
        if (mNativeRef == 0) return;
        nativeUnloadARImageDatabase(mNativeRef, false);
    }
    //#ENDIF

    /**
     * @hide
     */
    //#IFDEF 'viro_react'
    public void addARImageTargetDeclarative(ARImageTarget target) {
        if (mNativeRef == 0) return;
        nativeAddARImageTargetDeclarative(mNativeRef, target.getNativeRef());
        startHeadsetImageTracking();
    }
    //#ENDIF

    /**
     * @hide
     */
    //#IFDEF 'viro_react'
    public void removeARImageTargetDeclarative(ARImageTarget target) {
        if (mNativeRef == 0) return;
        nativeRemoveARImageTargetDeclarative(mNativeRef, target.getNativeRef());
    }
    //#ENDIF

    /**
     * Host the given {@link ARAnchor} to the cloud so it can be shared with other users. The given
     * callback will be invoked if the operation succeeds or fails.
     * <p>
     * The ARAnchor received in the callback upon a successful hosting will contain a cloud anchor
     * ID, accessible via {@link ARAnchor#getCloudAnchorId()}. Other clients can use this ID with
     * {@link #resolveCloudAnchor(String, CloudAnchorResolveListener)} to pull down the hosted
     * anchor, creating a shared AR experience.
     * <p>
     * If the operation fails, an error message will be sent to the callback.
     * <p>
     * Note that to use cloud anchors, you must have a Google AR API key in the application section
     * of your AndroidManifest. This is of the form:
     * <p>
     * <pre>
     * &#60;meta-data android:name="com.google.android.ar.API_KEY"
     *            android:value="Your-API-Key" /&#62;
     * </pre>
     * <p>
     *
     * @param anchor   The {@link ARAnchor} to host. You can retrieve an ARAnchor to host either
     *                 from the ARScene {@link Listener}, in response to detected planes, images, or
     *                 other real-world features, or from any {@link ARNode} through {@link
     *                 ARNode#getAnchor()}.
     * @param callback The callback to invoke on success or failure.
     */
    public void hostCloudAnchor(ARAnchor anchor, CloudAnchorHostListener callback) {
        hostCloudAnchor(anchor, 1, callback); // Default TTL of 1 day
    }

    /**
     * Host a cloud anchor with a specified TTL (time-to-live).
     * <p>
     * Note: When using API key authentication, the maximum TTL is 1 day. For longer TTL values
     * (up to 365 days), you must use keyless authentication. See the ARCore Cloud Anchors
     * documentation for more information.
     *
     * @param anchor   The {@link ARAnchor} to host.
     * @param ttlDays  The TTL in days (1-365) for how long the cloud anchor should be stored.
     *                 With API key auth, max is 1 day; with keyless auth, max is 365 days.
     * @param callback The callback to invoke on success or failure.
     */
    public void hostCloudAnchor(ARAnchor anchor, int ttlDays, CloudAnchorHostListener callback) {
        hostCloudAnchorById(anchor.getAnchorId(), ttlDays, callback);
    }

    /**
     * Host the anchor with the given ID to the cloud so it can be shared with other users.
     * This is a convenience method that takes just the anchor ID string instead of the full
     * ARAnchor object. The anchor must exist in the current AR session.
     * <p>
     * See {@link #hostCloudAnchor(ARAnchor, int, CloudAnchorHostListener)} for full documentation.
     *
     * @param anchorId The ID of the anchor to host.
     * @param ttlDays  The TTL in days (1-365) for how long the cloud anchor should be stored.
     * @param callback The callback to invoke on success or failure.
     * @hide
     */
    public void setReactVisionConfig(String apiKey, String projectId) {
        setReactVisionConfig(apiKey, projectId, "");
    }

    public void setReactVisionConfig(String apiKey, String projectId, String endpoint) {
        if (mNativeRef == 0) return;
        nativeSetReactVisionConfig(mNativeRef, apiKey, projectId, endpoint != null ? endpoint : "");
    }

    public void setGeospatialAnchorProvider(String provider) {
        if (mNativeRef == 0) return;
        nativeSetGeospatialAnchorProvider(mNativeRef, provider);
    }

    public void hostCloudAnchorById(String anchorId, int ttlDays, CloudAnchorHostListener callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onFailure(DISPOSED_ERROR);
            return;
        }
        if (mCloudAnchorHostCallbacks.containsKey(anchorId)) {
            Log.e("Viro", "Ignoring redundant cloud anchor hosting request: we are already processing anchor ["
                    + anchorId + "]");
            return;
        }
        // Validate TTL: ARCore supports 1-365 days
        if (ttlDays < 1) {
            ttlDays = 1;
        } else if (ttlDays > 365) {
            ttlDays = 365;
        }
        mCloudAnchorHostCallbacks.put(anchorId, callback);
        nativeHostCloudAnchor(mNativeRef, anchorId, ttlDays);
    }

    /**
     * Start recording this AR session to local storage: video.mp4 (the camera passthrough
     * feed) + session.jsonl (raw IMU + ARCore's own tracked pose, one JSON object per line) —
     * see ViroWorkspace/plans/viro-ar-recording-playback-plan.md for the format. This is for
     * offline analysis/replay; there is no in-app playback of a recording.
     * <p>
     * context is needed for {@link android.hardware.SensorManager} access (the raw IMU tap is
     * independent of ARCore, which does not expose one) — pass the Activity/View context, e.g.
     * from {@link ViroViewARCore#getContext()}.
     *
     * @param outputDir A directory that will contain video.mp4 + session.jsonl. Created if it
     *                  doesn't exist.
     * @param context   Used for SensorManager access.
     * @param listener  Invoked once recording has started, or with an error if it couldn't.
     */
    public void startRecording(String outputDir, Context context, RecordingStartListener listener) {
        startRecording(outputDir, context, false, listener);
    }

    /**
     * Same as {@link #startRecording(String, Context, RecordingStartListener)}, and with
     * depth also records ARCore's depth under outputDir/depth/. It only takes effect if
     * {@link #setDepthCaptureEnabled(boolean)} was called with true before this, on a
     * device that supports the Depth API; otherwise the recording has no depth, and its
     * header says so.
     *
     * @param depth Also record the device's depth.
     */
    public void startRecording(String outputDir, Context context, boolean depth, RecordingStartListener listener) {
        RecordingOptions options = new RecordingOptions();
        options.depth = depth;
        startRecording(outputDir, context, options, listener);
    }

    /**
     * Same as {@link #startRecording(String, Context, RecordingStartListener)}, with the
     * capture settings in options (depth, torch, codec, bitrate).
     */
    public void startRecording(String outputDir, Context context, RecordingOptions options,
                               RecordingStartListener listener) {
        if (options == null) {
            options = new RecordingOptions();
        }
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        com.viro.core.internal.ARSessionRecorder recorder = new com.viro.core.internal.ARSessionRecorder(context, new com.viro.core.internal.ARSessionRecorder.ErrorListener() {
            @Override
            public void onRecordingError(String message) {
                if (mNativeRef != 0) nativeReportRecordingError(mNativeRef, message);
            }
        });
        synchronized (mRecorderLock) {
            if (mSessionRecorder != null) {
                if (listener != null) {
                    listener.onFailure("Already recording");
                }
                return;
            }
            mSessionRecorder = recorder;
        }
        try {
            recorder.start(outputDir, options.hevc, options.bitrate, options.torch);
        } catch (Exception e) {
            synchronized (mRecorderLock) {
                if (mSessionRecorder == recorder) {
                    mSessionRecorder = null;
                }
            }
            if (listener != null) {
                listener.onFailure(e.getMessage());
            }
            return;
        }
        mRecordingStartListener = listener;
        if (nativeIsOpenXRSession(mNativeRef)) {
            startPassthroughRecording(context, recorder, options.depth);
            return;
        }
        nativeStartRecording(mNativeRef, outputDir, options.depth, options.maxExposureSeconds, options.torch);
    }

    /**
     * The camera's conditions for a scan at the last frame: exposure, light, tracking,
     * turning speed and the motion blur it gives, for telling the user to add light or
     * move slower. Updated every frame, recording or not.
     */
    public CaptureConditions getCaptureConditions() {
        if (mNativeRef == 0) {
            return new CaptureConditions(null);
        }
        return new CaptureConditions(nativeGetCaptureConditions(mNativeRef));
    }

    /*
     Quest: the session has no camera image of its own, so the left passthrough camera
     records, each frame posed with the head pose at its exposure time. No depth.
     */
    private void startPassthroughRecording(Context context,
                                           final com.viro.core.internal.ARSessionRecorder recorder,
                                           boolean depth) {
        if (depth) {
            Log.w("Viro", "A headset recording has no depth; recording without it");
        }
        final com.viro.core.internal.PassthroughRecordingSource source =
                new com.viro.core.internal.PassthroughRecordingSource(context, recorder,
                        ns -> mNativeRef == 0 ? null : nativeLocateHeadAt(mNativeRef, ns),
                        new com.viro.core.internal.PassthroughRecordingSource.Listener() {
                            private boolean mStarted;
                            @Override public void onStarted() {
                                mStarted = true;
                                mPassthroughRecording = true;
                                onRecordingStartSuccess(false, 0, 0);
                            }
                            @Override public void onError(String message) {
                                if (mStarted) {
                                    // Mid-recording: the recording stays, with what it got.
                                    if (mNativeRef != 0) nativeReportRecordingError(mNativeRef, message);
                                    return;
                                }
                                stopPassthroughSource();
                                onRecordingStartFailure(message);
                            }
                        });
        mPassthroughSource = source;
        source.start();
    }

    // ── Image targets on a headset ──────────────────────────────────────────
    //
    // A headset's runtime tracks no images, so the passthrough camera's frames are searched
    // for the scene's targets (VROARSessionOpenXR::processCameraFrame) a few times a second,
    // and a found target places its image anchor like ARCore's would.

    private static final long IMAGE_SEARCH_INTERVAL_NS = 150_000_000L;
    private volatile Context mHeadsetContext;
    private com.viro.core.internal.PassthroughCameraFeed.Listener mImageTrackingListener;

    /** Set by ViroViewOpenXR when this scene runs on a headset. */
    void setHeadsetContext(Context context) {
        mHeadsetContext = context == null ? null : context.getApplicationContext();
        // Targets added before the scene reached the headset start searching now.
        if (mNativeRef != 0 && nativeIsOpenXRSession(mNativeRef) && nativeHasImageTargets(mNativeRef)) {
            startHeadsetImageTracking();
        }
    }

    private synchronized void startHeadsetImageTracking() {
        Context context = mHeadsetContext;
        if (mImageTrackingListener != null || context == null || mNativeRef == 0 || !nativeIsOpenXRSession(mNativeRef)) {
            return;
        }
        mImageTrackingListener = new com.viro.core.internal.PassthroughCameraFeed.Listener() {
            private long mLastSearchNs = Long.MIN_VALUE;

            @Override
            public void onFrame(android.media.Image image, long monotonicNs,
                                com.viro.core.internal.PassthroughCameraFeed feed) {
                long ref = mNativeRef;
                if (ref == 0 || (mLastSearchNs != Long.MIN_VALUE && monotonicNs - mLastSearchNs < IMAGE_SEARCH_INTERVAL_NS)) {
                    return;
                }
                if (!nativeHasImageTargets(ref)) {
                    return;
                }
                float[] head = nativeLocateHeadAt(ref, monotonicNs);
                if (head == null) {
                    return;
                }
                mLastSearchNs = monotonicNs;
                float[] pose = feed.cameraPose(head);
                float[] k = feed.intrinsics();
                android.media.Image.Plane luma = image.getPlanes()[0];
                nativeProcessCameraFrame(ref, com.viro.core.internal.PassthroughCameraFeed.bytes(luma.getBuffer()),
                        image.getWidth(), image.getHeight(), luma.getRowStride(), pose, k[0], k[1], k[2], k[3]);
            }

            @Override
            public void onError(String message) {
                Log.w("Viro", "Image targets on this headset need its passthrough camera: " + message);
                synchronized (ARScene.this) {
                    mImageTrackingListener = null;
                }
            }
        };
        com.viro.core.internal.PassthroughCameraFeed.get(context).addListener(mImageTrackingListener);
    }

    private synchronized void stopHeadsetImageTracking() {
        Context context = mHeadsetContext;
        if (mImageTrackingListener != null && context != null) {
            com.viro.core.internal.PassthroughCameraFeed.get(context).removeListener(mImageTrackingListener);
        }
        mImageTrackingListener = null;
    }

    private void stopPassthroughSource() {
        com.viro.core.internal.PassthroughRecordingSource source = mPassthroughSource;
        mPassthroughSource = null;
        mPassthroughRecording = false;
        if (source != null) {
            source.stop();
        }
    }

    /**
     * Stop the recording started by {@link #startRecording(String, Context, RecordingStartListener)}
     * and finalize video.mp4 + session.jsonl. Blocks until the files are complete.
     *
     * @return What was written. When no recording was running, success is false and the
     * error is "Not recording".
     */
    public RecordingResult stopRecording() {
        // The recorder is Java-side, so it still stops after dispose.
        stopPassthroughSource();
        synchronized (mNativeRefLock) {
            if (mNativeRef != 0) nativeStopRecording(mNativeRef);
        }
        com.viro.core.internal.ARSessionRecorder recorder;
        java.util.concurrent.FutureTask<RecordingResult> disposeStop;
        synchronized (mRecorderLock) {
            recorder = mSessionRecorder;
            mSessionRecorder = null;
            disposeStop = mDisposeStop;
            mDisposeStop = null;
        }
        if (recorder != null) {
            return recorder.stop();
        }
        if (disposeStop != null) {
            try {
                return disposeStop.get();
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return new RecordingResult(false, "Interrupted while the recording stopped", 0, 0, 0, 0, -1);
            } catch (java.util.concurrent.ExecutionException e) {
                return new RecordingResult(false, "Recording failed to stop: " + e.getCause(), 0, 0, 0, 0, -1);
            }
        }
        return new RecordingResult(false, "Not recording", 0, 0, 0, 0, -1);
    }

    /**
     * Whether this session can record, and with depth true, also record depth (the device
     * supports the ARCore Depth API). Depth is only recorded if
     * {@link #setDepthCaptureEnabled(boolean)} was also called with true.
     */
    public boolean isRecordingSupported(boolean depth) {
        if (mNativeRef == 0) {
            return false;
        }
        if (nativeIsOpenXRSession(mNativeRef)) {
            // The passthrough camera; whether this headset has one, start() finds out.
            return !depth;
        }
        return nativeIsRecordingSupported(mNativeRef, depth);
    }

    /** The current recording state. See {@link RecordingStatus}. */
    public RecordingStatus getRecordingStatus() {
        if (mNativeRef == 0) {
            return RecordingStatus.UNSUPPORTED;
        }
        if (nativeIsOpenXRSession(mNativeRef)) {
            return mPassthroughRecording ? RecordingStatus.RECORDING : RecordingStatus.NONE;
        }
        int ordinal = nativeGetRecordingStatus(mNativeRef);
        RecordingStatus[] values = RecordingStatus.values();
        if (ordinal < 0 || ordinal >= values.length) {
            return RecordingStatus.UNSUPPORTED;
        }
        return values[ordinal];
    }

    // Called by native (ARSceneController_JNI.cpp::nativeStartRecording) once
    // the session has actually started recording.
    // imageWidth x imageHeight is the camera image's size when native knows it (0 x 0 otherwise).
    void onRecordingStartSuccess(boolean depthActive, int imageWidth, int imageHeight) {
        com.viro.core.internal.ARSessionRecorder recorder = mSessionRecorder;
        if (recorder != null) {
            recorder.setDepthActive(depthActive);
            recorder.prepareEncoder(imageWidth, imageHeight);
        }
        if (mRecordingStartListener != null) {
            mRecordingStartListener.onSuccess();
        }
    }

    // Called by native if startRecording() couldn't proceed (no active AR
    // session) — note this does NOT tear down mSessionRecorder itself, since
    // in that path native never got as far as calling setRecordingJavaCallback;
    // the Java-side encoder/sensors we already started need to be stopped too.
    void onRecordingStartFailure(String error) {
        com.viro.core.internal.ARSessionRecorder recorder;
        synchronized (mRecorderLock) {
            recorder = mSessionRecorder;
            mSessionRecorder = null;
        }
        if (recorder != null) {
            recorder.stop();
        }
        if (mRecordingStartListener != null) {
            mRecordingStartListener.onFailure(error);
        }
    }

    // Called by native (VROARSessionARCore::recordFrameForRecording) on the render
    // thread, once per frame while recording: a buffer to copy the frame into, then
    // the filled buffer. See ARSessionRecorder.obtainFrameBuffer().
    java.nio.ByteBuffer obtainRecordingFrameBuffer(int imageBytes) {
        com.viro.core.internal.ARSessionRecorder recorder = mSessionRecorder;
        return recorder != null ? recorder.obtainFrameBuffer(imageBytes) : null;
    }

    void onRecordingFrame(java.nio.ByteBuffer frame, byte[] depth, byte[] depthConfidence) {
        com.viro.core.internal.ARSessionRecorder recorder = mSessionRecorder;
        if (recorder != null) {
            recorder.onRecordingFrame(frame, depth, depthConfidence);
        }
    }

    // Called by native
    void onHostSuccess(String originalAnchorId, ARAnchor cloudAnchor, int arNodeId) {
        CloudAnchorHostListener callback = mCloudAnchorHostCallbacks.remove(originalAnchorId);
        if (callback != null) {
            ARNode node = null;
            // arNodeId of 0 means no ARNode was associated (e.g., plane anchors).
            // ARNode.getARNodeWithID looks up the static nodeARMap populated only by
            // com.viro.core.ARNode constructors. When the React Native bridge is in use,
            // nodes are managed by VRTARNode and are not in that map — so we leave node=null
            // rather than falling back to new ARNode(arNodeId), which would misinterpret
            // the integer unique-ID as a raw C++ pointer and crash.
            if (arNodeId != 0) {
                node = ARNode.getARNodeWithID(arNodeId);
            }
            callback.onSuccess(cloudAnchor, node);
        } else {
            Log.e("Viro", "Cloud anchor host successful, but no callback found to invoke [anchor ID: "
                    + originalAnchorId + "]");
        }
    }

    // Called by native
    void onHostFailure(String originalAnchorId, String error) {
        CloudAnchorHostListener callback = mCloudAnchorHostCallbacks.remove(originalAnchorId);
        if (callback != null) {
            callback.onFailure(error);
        } else {
            Log.e("Viro", "Cloud anchor host failed, and no callback found to invoke [anchor ID: "
                    + originalAnchorId + "]");
        }
    }

    /**
     * Progress of the resolve currently running, as "progress|message", or an
     * empty string when none is. Poll it: resolving on a phone is multi-frame
     * SIFT over a 30 second window and there is no push channel for the states
     * it passes through.
     */
    public String getCloudAnchorStatus() {
        if (mNativeRef == 0) {
            return "";
        }
        return nativeGetCloudAnchorStatus(mNativeRef);
    }

    /**
     * Resolve the {@link ARAnchor} with the given cloud identifier. If the given anchor is
     * successfully found in the cloud and synchronized with this client, it will be returned in the
     * provided callback. The ARAnchor received will be associated with a new {@link ARNode}, to
     * which you can add virtual content. That content will remain synchronized with the location
     * and pose of the cloud anchor.
     * <p>
     * If the operation fails, an error message will be sent to the callback.
     * <p>
     * Note that to use cloud anchors, you must have a Google AR API key in the application section
     * of your AndroidManifest. This is of the form:
     * <p>
     * <pre>
     * &#60;meta-data android:name="com.google.android.ar.API_KEY"
     *            android:value="Your-API-Key" /&#62;
     * </pre>
     * <p>
     *
     * @param cloudAnchorId The unique cloud identifier of the anchor to resolve. This ID can be
     *                      retrieved from {@link ARAnchor#getCloudAnchorId()}, but some form of
     *                      remote data transmission is typically required to move that ID from
     *                      client to client.
     * @param callback      The callback to invoke on success or failure.
     */
    public void resolveCloudAnchor(String cloudAnchorId, CloudAnchorResolveListener callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onFailure(DISPOSED_ERROR);
            return;
        }
        if (mCloudAnchorResolveCallbacks.containsKey(cloudAnchorId)) {
            // Answered rather than dropped: returning silently leaves the caller's
            // promise unsettled forever, which looks identical to a resolve that
            // is still working.
            Log.e("Viro", "Ignoring redundant cloud anchor resolve request: we are already processing anchor ["
                    + cloudAnchorId + "]");
            callback.onFailure("A resolve for this anchor is already in progress");
            return;
        }
        mCloudAnchorResolveCallbacks.put(cloudAnchorId, callback);
        nativeResolveCloudAnchor(mNativeRef, cloudAnchorId);
    }

    // Called by native
    void onResolveSuccess(String cloudAnchorId, ARAnchor cloudAnchor, int arNodeId, String resolvedTransform) {
        if (!cloudAnchorId.equals(cloudAnchor.getCloudAnchorId())) {
            throw new IllegalStateException("Resolved cloud anchor ID [" + cloudAnchor.getCloudAnchorId() +
                    "] does not match requested ID [" + cloudAnchorId + "]!");
        }

        CloudAnchorResolveListener callback = mCloudAnchorResolveCallbacks.remove(cloudAnchorId);
        if (callback != null) {
            ARNode node = null;
            // arNodeId of 0 means no ARNode was associated (cloud anchors don't have ARNodes by default)
            if (arNodeId != 0) {
                node = ARNode.getARNodeWithID(arNodeId);
                if (node == null) {
                    node = new ARNode(arNodeId);
                }
            }
            callback.onSuccess(cloudAnchor, node, resolvedTransform);
        } else {
            Log.e("Viro", "Cloud anchor resolve successful, but no callback found to invoke [anchor ID: "
                    + cloudAnchorId + "]");
        }
    }

    // Called by native
    void onResolveFailure(String originalAnchorId, String error) {
        CloudAnchorResolveListener callback = mCloudAnchorResolveCallbacks.remove(originalAnchorId);
        if (callback != null) {
            callback.onFailure(error);
        } else {
            Log.e("Viro", "Cloud anchor resolve failed, and no callback found to invoke [anchor ID: "
                    + originalAnchorId + "]");
        }
    }

    // ========================================================================
    // Geospatial API Methods
    // ========================================================================

    /**
     * Check if geospatial mode is supported on this device.
     *
     * @return true if geospatial mode is supported, false otherwise.
     */
    public boolean isGeospatialModeSupported() {
        if (mNativeRef == 0) {
            return false;
        }
        return nativeIsGeospatialModeSupported(mNativeRef);
    }

    /**
     * Enable or disable geospatial mode. When enabled, the session will track
     * the device's position relative to the Earth using GPS and VPS.
     *
     * @param enabled true to enable geospatial mode, false to disable.
     */
    public void setGeospatialModeEnabled(boolean enabled) {
        if (mNativeRef == 0) return;
        mGeospatialModeEnabled = enabled;
        nativeSetGeospatialModeEnabled(mNativeRef, enabled);
    }

    /**
     * Check if geospatial mode is currently enabled.
     *
     * @return true if geospatial mode is enabled.
     */
    public boolean isGeospatialModeEnabled() {
        return mGeospatialModeEnabled;
    }

    /**
     * Get the current Earth tracking state.
     *
     * @return The current {@link EarthTrackingState}.
     */
    public EarthTrackingState getEarthTrackingState() {
        if (mNativeRef == 0) {
            return EarthTrackingState.STOPPED;
        }
        int state = nativeGetEarthTrackingState(mNativeRef);
        switch (state) {
            case 0:
                return EarthTrackingState.ENABLED;
            case 1:
                return EarthTrackingState.PAUSED;
            case 2:
                return EarthTrackingState.STOPPED;
            case 3:
                return EarthTrackingState.LOCALIZING;
            default:
                return EarthTrackingState.STOPPED;
        }
    }

    /**
     * Get the camera's current geospatial pose.
     *
     * @param listener Callback to receive the pose or an error.
     */
    public void getCameraGeospatialPose(GeospatialPoseListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        mGeospatialPoseCallback = listener;
        nativeGetCameraGeospatialPose(mNativeRef);
    }

    /**
     * Push the latest device GPS fix into the native session.
     * Called by the React Native bridge when the ReactVision geospatial provider
     * is active and a new location is available from Android LocationManager.
     *
     * @param lat        Latitude in degrees.
     * @param lng        Longitude in degrees.
     * @param alt        Altitude in metres above WGS84 ellipsoid.
     * @param horizAcc   Horizontal accuracy in metres.
     * @param vertAcc    Vertical accuracy in metres.
     * @param heading    Compass bearing in degrees (0 = North, clockwise).
     * @param headingAcc Heading accuracy in degrees.
     */
    public void setLastKnownLocation(double lat, double lng, double alt,
                                     double horizAcc, double vertAcc,
                                     double heading, double headingAcc) {
        if (mNativeRef == 0) return;
        nativeSetLastKnownLocation(mNativeRef, lat, lng, alt,
                                   horizAcc, vertAcc, heading, headingAcc);
    }

    /**
     * Sets the compass bearing of the back camera's forward axis, which AR recordings
     * write as their heading (geo-registration needs the camera's bearing, not the
     * device's). The geospatial pose keeps the heading given to
     * {@link #setLastKnownLocation}.
     *
     * @param heading    Bearing in degrees (0 = North, clockwise).
     * @param headingAcc Accuracy in degrees; negative when there is no valid bearing.
     */
    public void setCameraHeading(double heading, double headingAcc) {
        if (mNativeRef == 0) return;
        nativeSetCameraHeading(mNativeRef, heading, headingAcc);
    }

    /**
     * Check VPS availability at the specified location.
     *
     * @param latitude  Latitude in degrees.
     * @param longitude Longitude in degrees.
     * @param listener  Callback to receive the availability result.
     */
    public void checkVPSAvailability(double latitude, double longitude, VPSAvailabilityListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onResult(VPSAvailability.UNKNOWN);
            return;
        }
        String key = latitude + "," + longitude;
        mVPSAvailabilityCallbacks.put(key, listener);
        nativeCheckVPSAvailability(mNativeRef, latitude, longitude);
    }

    /**
     * Create a WGS84 geospatial anchor at the specified location.
     * The anchor is positioned using absolute coordinates on the WGS84 ellipsoid.
     *
     * @param latitude   Latitude in degrees.
     * @param longitude  Longitude in degrees.
     * @param altitude   Altitude in meters above the WGS84 ellipsoid.
     * @param quaternion Orientation quaternion [x, y, z, w] in EUS frame.
     * @param listener   Callback to receive the anchor or an error.
     */
    public void createGeospatialAnchor(double latitude, double longitude, double altitude,
                                        float[] quaternion, GeospatialAnchorListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        String key = "geo_" + System.nanoTime();
        mGeospatialAnchorCallbacks.put(key, listener);
        nativeCreateGeospatialAnchor(mNativeRef, key, latitude, longitude, altitude,
                quaternion[0], quaternion[1], quaternion[2], quaternion[3]);
    }

    /**
     * Host a geospatial anchor to the ReactVision backend.
     * POSTs the GPS coordinates and receives a platform UUID in return.
     *
     * @param latitude     Latitude in degrees.
     * @param longitude    Longitude in degrees.
     * @param altitude     Altitude in metres above WGS84 ellipsoid.
     * @param altitudeMode "street_level" or "rooftop_level".
     * @param listener     Callback receiving the platform UUID or an error.
     */
    public void hostGeospatialAnchor(double latitude, double longitude, double altitude,
                                      String altitudeMode, HostGeospatialAnchorListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        String key = "host_geo_" + System.nanoTime();
        mHostGeospatialAnchorCallbacks.put(key, listener);
        nativeHostGeospatialAnchor(mNativeRef, key, latitude, longitude, altitude,
                altitudeMode != null ? altitudeMode : "street_level");
    }

    /**
     * Resolve a geospatial anchor that already exists on the ReactVision platform.
     * Fetches GPS coordinates from the backend and creates a local AR anchor at that location.
     *
     * @param platformUuid The UUID of the anchor on the ReactVision platform.
     * @param quaternion   Orientation quaternion [x, y, z, w].
     * @param listener     Callback to receive the anchor or an error.
     */
    public void resolveGeospatialAnchor(String platformUuid, float[] quaternion,
                                         GeospatialAnchorListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        String key = "resolve_" + System.nanoTime();
        mGeospatialAnchorCallbacks.put(key, listener);
        nativeResolveGeospatialAnchor(mNativeRef, key, platformUuid,
                quaternion[0], quaternion[1], quaternion[2], quaternion[3]);
    }

    /**
     * Create a terrain anchor at the specified location.
     * The anchor is positioned relative to the terrain surface.
     *
     * @param latitude             Latitude in degrees.
     * @param longitude            Longitude in degrees.
     * @param altitudeAboveTerrain Altitude in meters above terrain.
     * @param quaternion           Orientation quaternion [x, y, z, w] in EUS frame.
     * @param listener             Callback to receive the anchor or an error.
     */
    public void createTerrainAnchor(double latitude, double longitude, double altitudeAboveTerrain,
                                     float[] quaternion, GeospatialAnchorListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        String key = "terrain_" + System.nanoTime();
        mGeospatialAnchorCallbacks.put(key, listener);
        nativeCreateTerrainAnchor(mNativeRef, key, latitude, longitude, altitudeAboveTerrain,
                quaternion[0], quaternion[1], quaternion[2], quaternion[3]);
    }

    /**
     * Create a rooftop anchor at the specified location.
     * The anchor is positioned relative to a building rooftop.
     *
     * @param latitude             Latitude in degrees.
     * @param longitude            Longitude in degrees.
     * @param altitudeAboveRooftop Altitude in meters above rooftop.
     * @param quaternion           Orientation quaternion [x, y, z, w] in EUS frame.
     * @param listener             Callback to receive the anchor or an error.
     */
    public void createRooftopAnchor(double latitude, double longitude, double altitudeAboveRooftop,
                                     float[] quaternion, GeospatialAnchorListener listener) {
        if (mNativeRef == 0) {
            if (listener != null) listener.onFailure(DISPOSED_ERROR);
            return;
        }
        String key = "rooftop_" + System.nanoTime();
        mGeospatialAnchorCallbacks.put(key, listener);
        nativeCreateRooftopAnchor(mNativeRef, key, latitude, longitude, altitudeAboveRooftop,
                quaternion[0], quaternion[1], quaternion[2], quaternion[3]);
    }

    /**
     * Remove a geospatial anchor from the session.
     *
     * @param anchorId The ID of the anchor to remove.
     */
    public void removeGeospatialAnchor(String anchorId) {
        if (mNativeRef == 0) return;
        nativeRemoveGeospatialAnchor(mNativeRef, anchorId);
    }

    /** ReactVision — fetch a single anchor by UUID. */
    public void rvGetGeospatialAnchor(String anchorId, RvGeospatialCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvGet_" + System.nanoTime();
        mRvGeospatialCallbacks.put(key, callback);
        nativeRvGetGeospatialAnchor(mNativeRef, key, anchorId);
    }

    /** ReactVision — find anchors within radius metres of the given GPS coordinate. */
    public void rvFindNearbyGeospatialAnchors(double lat, double lng, double radius, int limit,
                                               RvGeospatialCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvNearby_" + System.nanoTime();
        mRvGeospatialCallbacks.put(key, callback);
        nativeRvFindNearbyGeospatialAnchors(mNativeRef, key, lat, lng, radius, limit);
    }

    /** ReactVision — update an anchor (link scene asset / scene / rename / user asset). */
    public void rvUpdateGeospatialAnchor(String anchorId, String sceneAssetId, String sceneId,
                                          String name, String userAssetId,
                                          RvGeospatialCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvUpdate_" + System.nanoTime();
        mRvGeospatialCallbacks.put(key, callback);
        nativeRvUpdateGeospatialAnchor(mNativeRef, key, anchorId,
                sceneAssetId != null ? sceneAssetId : "",
                sceneId      != null ? sceneId      : "",
                name         != null ? name         : "",
                userAssetId  != null ? userAssetId  : "");
    }

    /** Callback for ReactVision asset upload operations. */
    public interface RvUploadAssetCallback {
        void onResult(boolean success, String userAssetId, String fileUrl, String error);
    }

    private Map<String, RvUploadAssetCallback> mRvUploadCallbacks = new HashMap<>();

    void onRvUploadResult(String key, boolean success, String userAssetId, String fileUrl, String error) {
        RvUploadAssetCallback cb = mRvUploadCallbacks.remove(key);
        if (cb != null) cb.onResult(success, userAssetId, fileUrl, error);
    }

    /** ReactVision — upload an asset file and return its user_asset_id. */
    public void rvUploadAsset(String filePath, String assetType, String fileName,
                               String appUserId, RvUploadAssetCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", "", DISPOSED_ERROR);
            return;
        }
        String key = "rvUpload_" + System.nanoTime();
        mRvUploadCallbacks.put(key, callback);
        nativeRvUploadAsset(mNativeRef, key,
                filePath   != null ? filePath   : "",
                assetType  != null ? assetType  : "",
                fileName   != null ? fileName   : "",
                appUserId  != null ? appUserId  : "");
    }

    /** ReactVision — delete an anchor permanently. */
    public void rvDeleteGeospatialAnchor(String anchorId, RvGeospatialCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvDelete_" + System.nanoTime();
        mRvGeospatialCallbacks.put(key, callback);
        nativeRvDeleteGeospatialAnchor(mNativeRef, key, anchorId);
    }

    // Called by native — single callback entry for all four CRUD operations
    void onRvGeospatialResult(String key, boolean success, String jsonData, String error) {
        RvGeospatialCallback cb = mRvGeospatialCallbacks.remove(key);
        if (cb != null) {
            cb.onResult(success, jsonData, error);
        }
    }

    /** Callback for ReactVision geospatial list operation. */
    public void rvListGeospatialAnchors(int limit, int offset, RvGeospatialCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvListGeo_" + System.nanoTime();
        mRvGeospatialCallbacks.put(key, callback);
        nativeRvListGeospatialAnchors(mNativeRef, key, limit, offset);
    }

    // ── Cloud anchor management ───────────────────────────────────────────────

    /**
     * Callback for ReactVision cloud anchor management operations.
     * jsonData: serialised JSON string (single anchor or array), empty for delete/simple ops
     */
    public interface RvCloudAnchorCallback {
        void onResult(boolean success, String jsonData, String error);
    }

    private Map<String, RvCloudAnchorCallback> mRvCloudCallbacks = new HashMap<>();

    void onRvCloudAnchorResult(String key, boolean success, String jsonData, String error) {
        RvCloudAnchorCallback cb = mRvCloudCallbacks.remove(key);
        if (cb != null) cb.onResult(success, jsonData, error);
    }

    /**
     * WS-C: callback for {@link #rvFinishScan} — separate from
     * {@link RvCloudAnchorCallback} because it also carries the location
     * transform (needed for {@link #rvSnapshotWorldMesh}, since a
     * finishScan()-hosted anchor has no placed anchor to read a transform from).
     */
    public interface RvFinishScanCallback {
        void onResult(boolean success, String cloudAnchorId, String locationTransformCsv, String error);
    }

    private Map<String, RvFinishScanCallback> mRvFinishScanCallbacks = new HashMap<>();

    void onRvFinishScanResult(String key, boolean success, String cloudAnchorId,
                               String locationTransformCsv, String error) {
        RvFinishScanCallback cb = mRvFinishScanCallbacks.remove(key);
        if (cb != null) cb.onResult(success, cloudAnchorId, locationTransformCsv, error);
    }

    /** Receives a scan status or diagnostics snapshot, as JSON. */
    public interface RvScanJsonCallback {
        void onResult(String json);
    }

    private Map<String, RvScanJsonCallback> mRvScanJsonCallbacks = new HashMap<>();

    void onRvScanJson(String key, String json) {
        RvScanJsonCallback cb = mRvScanJsonCallbacks.remove(key);
        if (cb != null) cb.onResult(json);
    }

    /**
     * How the scan in progress is doing, as JSON.
     *
     * Cheap enough to poll while scanning: the renderer reads the keyframe buffer's poses and
     * triangulates nothing. See {@code VROARSession::rvGetScanStatusJson} for the keys.
     */
    public void rvGetScanStatus(RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"available\":false}");
            return;
        }
        String key = java.util.UUID.randomUUID().toString();
        mRvScanJsonCallbacks.put(key, callback);
        nativeRvGetScanStatus(mNativeRef, key);
    }

    /**
     * Whether a world mesh exists and how big it is, as JSON.
     *
     * Polled rather than pushed: {@code VROARScene} does fire a delegate on every mesh update,
     * but that call is not forwarded to the bridge on either platform, so nothing reaches the
     * app. Until it is, this is how a caller learns the mesh is ready to snapshot.
     */
    public void rvGetWorldMeshStats(RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"available\":false}");
            return;
        }
        String key = java.util.UUID.randomUUID().toString();
        mRvScanJsonCallbacks.put(key, callback);
        nativeRvGetWorldMeshStats(mNativeRef, key);
    }

    /**
     * The camera image's focal length (fx, fy) and principal point (cx, cy) in pixels, with the size
     * of that image, as JSON. The image has the sensor's orientation, not the display's.
     */
    public void getCameraIntrinsics(RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"success\":false,\"error\":\"AR scene not available\"}");
            return;
        }
        String key = java.util.UUID.randomUUID().toString();
        mRvScanJsonCallbacks.put(key, callback);
        nativeGetCameraIntrinsics(mNativeRef, key);
    }

    /**
     * Turn the camera's torch on or off. Answers {"success": true}, or false with an "error". ARCore is
     * reconfigured, which stops the camera image for a moment.
     */
    public void setTorchEnabled(boolean enabled, RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"success\":false,\"error\":\"AR scene not available\"}");
            return;
        }
        String key = java.util.UUID.randomUUID().toString();
        mRvScanJsonCallbacks.put(key, callback);
        nativeSetTorchEnabled(mNativeRef, key, enabled);
    }

    /**
     * Enlarge the camera image and the scene over it around the center of the screen, 1 (not at all) to 10.
     * Answers {"success": true, "zoom": the one set}, or false with an "error".
     */
    public void setCameraZoom(float zoom, RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"success\":false,\"error\":\"AR scene not available\"}");
            return;
        }
        String key = java.util.UUID.randomUUID().toString();
        mRvScanJsonCallbacks.put(key, callback);
        nativeSetCameraZoom(mNativeRef, key, zoom);
    }

    /** The numbers behind the last scan-based host, as JSON. */
    public void rvGetScanDiagnostics(RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"valid\":false}");
            return;
        }
        String key = java.util.UUID.randomUUID().toString();
        mRvScanJsonCallbacks.put(key, callback);
        nativeRvGetScanDiagnostics(mNativeRef, key);
    }

    /**
     * CL-H: result of establishing a platform-native shared coordinate frame.
     * Same shape as {@link RvFinishScanCallback} on purpose — a shared frame and
     * a hosted scan are interchangeable to everything downstream.
     */
    public interface RvSharedFrameCallback {
        void onResult(boolean success, String frameId, String transformCsv, String error);
    }

    private Map<String, RvSharedFrameCallback> mRvSharedFrameCallbacks = new HashMap<>();

    void onRvSharedFrameResult(String key, boolean success, String frameId,
                                String transformCsv, String error) {
        RvSharedFrameCallback cb = mRvSharedFrameCallbacks.remove(key);
        if (cb != null) cb.onResult(success, frameId, transformCsv, error);
    }

    /**
     * CL-H: establish a shared coordinate frame and publish it to {@code groupId}
     * for other devices to join. Quest only; other platforms report unsupported
     * through the callback.
     *
     * @param groupId a UUID chosen by the app. Also the co-location room key.
     */
    public void rvCreateSharedFrame(String groupId, RvSharedFrameCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", "", DISPOSED_ERROR);
            return;
        }
        String key = "rvCreateSharedFrame_" + System.nanoTime();
        mRvSharedFrameCallbacks.put(key, callback);
        nativeRvCreateSharedFrame(mNativeRef, key, groupId);
    }

    /** CL-H: recover a frame another device published to {@code groupId}. */
    public void rvJoinSharedFrame(String groupId, RvSharedFrameCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", "", DISPOSED_ERROR);
            return;
        }
        String key = "rvJoinSharedFrame_" + System.nanoTime();
        mRvSharedFrameCallbacks.put(key, callback);
        nativeRvJoinSharedFrame(mNativeRef, key, groupId);
    }

    /**
     * WS-A: begin a room/building-scale scan with its own self-defined location
     * frame, independent of any placed anchor. Resets the native background
     * keyframe buffer. Call {@link #rvFinishScan} when done scanning.
     */
    public void rvStartScan() {
        if (mNativeRef == 0) return;
        nativeRvStartScan(mNativeRef);
    }

    /**
     * Cancel pending ReactVision cloud anchor hosts and resolves, and close a scan started
     * with {@link #rvStartScan} without hosting it. Each pending operation reports
     * {@code ErrorCancelled} to its callback once.
     */
    public void rvCancelOperations() {
        if (mNativeRef == 0) return;
        nativeRvCancelOperations(mNativeRef);
    }

    /**
     * WS-A: finish a scan started with {@link #rvStartScan} and host it to the
     * cloud. Same pipeline as a placed-anchor host, but positions content in
     * the scan's own location frame instead of relative to an anchor.
     */
    public void rvFinishScan(int ttlDays, RvFinishScanCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", "", DISPOSED_ERROR);
            return;
        }
        String key = "rvFinishScan_" + System.nanoTime();
        mRvFinishScanCallbacks.put(key, callback);
        nativeRvFinishScan(mNativeRef, key, ttlDays);
    }

    /**
     * Loads a downloaded {@code .rvmap}'s raw bytes for continuous VPS
     * localisation against the live camera (see {@link #rvGetVPSLocalization}).
     * Reports {@code {"success":true|false}} as JSON — false means the bytes
     * didn't parse as a supported map (truncated, empty, or an unsupported
     * format/version). See {@code VROARSession::rvLoadVPSMap}.
     */
    public void rvLoadVPSMap(byte[] rvmapBytes, RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"success\":false}");
            return;
        }
        String key = "rvLoadVPSMap_" + System.nanoTime();
        mRvScanJsonCallbacks.put(key, callback);
        nativeRvLoadVPSMap(mNativeRef, key, rvmapBytes);
    }

    /** Drops whatever {@link #rvLoadVPSMap} loaded; per-frame matching becomes a no-op. */
    public void rvUnloadVPSMap() {
        if (mNativeRef == 0) return;
        nativeRvUnloadVPSMap(mNativeRef);
    }

    /**
     * Starts VPS server mode: the backend localises frames the app sends, and the
     * fuser runs without a map, fed by {@link #rvReportVPSServerFix}. Unloads any
     * map. Reports {@code {"success":true|false}}. See
     * {@code VROARSession::rvStartVPSServerSession}.
     */
    public void rvStartVPSServerSession(RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"success\":false}");
            return;
        }
        String key = "rvStartVPSServerSession_" + System.nanoTime();
        mRvScanJsonCallbacks.put(key, callback);
        nativeRvStartVPSServerSession(mNativeRef, key);
    }

    /** Ends VPS server mode and resets the fuser. {@link #rvUnloadVPSMap} ends it too. */
    public void rvStopVPSServerSession() {
        if (mNativeRef == 0) return;
        nativeRvStopVPSServerSession(mNativeRef);
    }

    /**
     * One fix from the backend for a frame from {@link #captureVPSQueryFrame}.
     *
     * @param worldFromCamera that frame's sensor pose, as the capture callback handed it out.
     * @param mapFromCamera   the backend's T_map_cam, 16 floats row-major, OpenCV camera axes.
     * Reports {@code {"success":true|false}}; false outside server mode.
     */
    public void rvReportVPSServerFix(float[] worldFromCamera, float[] mapFromCamera, int inliers,
                                     RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"success\":false}");
            return;
        }
        String key = "rvReportVPSServerFix_" + System.nanoTime();
        mRvScanJsonCallbacks.put(key, callback);
        nativeRvReportVPSServerFix(mNativeRef, key, worldFromCamera, mapFromCamera, inliers);
    }

    /**
     * Sets the VPS location's mesh, an RVWM snapshot in the map's frame (the
     * backend's {@code world_mesh}), for occlusion and physics against the real
     * place. It stays hidden until VPS localisation converges, then follows the
     * map's transform every frame. Independent of the live world mesh. Replaces
     * any mesh set before.
     *
     * @return false when the bytes are not an RVWM snapshot.
     */
    public boolean setVPSMapMesh(byte[] rvwmBytes, boolean occlusion, boolean physics) {
        if (mNativeRef == 0) return false;
        return nativeSetVPSMapMesh(mNativeRef, rvwmBytes, occlusion, physics);
    }

    /** Removes the mesh {@link #setVPSMapMesh} set. */
    public void clearVPSMapMesh() {
        if (mNativeRef == 0) return;
        nativeClearVPSMapMesh(mNativeRef);
    }

    /**
     * @hide
     * Registers a node whose children are in the VPS map's frame: it follows the
     * map's transform every frame and stays hidden until VPS localisation converges.
     */
    public void addVPSAnchorNode(com.viro.core.internal.VPSAnchorNode node) {
        if (mNativeRef == 0) return;
        nativeAddVPSAnchorNode(mNativeRef, node.getNativeRef());
    }

    /** @hide */
    public void removeVPSAnchorNode(com.viro.core.internal.VPSAnchorNode node) {
        if (mNativeRef == 0) return;
        nativeRemoveVPSAnchorNode(mNativeRef, node.getNativeRef());
    }

    /**
     * Receives one camera image for a VPS visual query; see {@link #captureVPSQueryFrame}.
     */
    public interface VPSQueryFrameCallback {
        /**
         * @param ok    false when no frame with intrinsics arrived in time; the rest is then empty.
         * @param gray  the luma plane, width x height bytes, sensor-native orientation.
         * @param worldFromCamera the camera's sensor pose for that frame, 16 floats column-major (GL camera
         *                        axes): what a pose a server solves from the image is paired with
         *                        ({@link #rvReportVPSServerFix}).
         */
        void onFrame(boolean ok, byte[] gray, int width, int height, float fx, float fy, float cx, float cy,
                     float[] worldFromCamera);
    }

    private Map<String, VPSQueryFrameCallback> mVPSQueryFrameCallbacks = new HashMap<>();

    /**
     * @hide
     * Captures the latest AR camera image for a VPS visual query, scaled so its
     * longest side is at most maxSide, with intrinsics to match. The callback runs
     * on the application thread.
     */
    public void captureVPSQueryFrame(int maxSide, VPSQueryFrameCallback callback) {
        if (mNativeRef == 0) {
            callback.onFrame(false, new byte[0], 0, 0, 0, 0, 0, 0, new float[16]);
            return;
        }
        String key = "captureVPSQueryFrame_" + System.nanoTime();
        mVPSQueryFrameCallbacks.put(key, callback);
        nativeCaptureVPSQueryFrame(mNativeRef, key, maxSide);
    }

    // Called by native
    void onVPSQueryFrame(String key, boolean ok, byte[] gray, int width, int height,
                         float fx, float fy, float cx, float cy, float[] worldFromCamera) {
        VPSQueryFrameCallback cb = mVPSQueryFrameCallbacks.remove(key);
        if (cb != null) {
            cb.onFrame(ok, gray, width, height, fx, fy, cx, cy, worldFromCamera);
        }
    }

    /**
     * Receives one AR camera image; see {@link #captureCameraFrame}.
     */
    public interface CameraFrameCallback {
        /**
         * @param rgba  width x height pixels in the sensor's orientation, or null when no frame arrived in time.
         * @param intrinsics fx, fy, cx, cy in pixels of this image.
         * @param worldFromCamera the camera's sensor pose, 16 floats column-major (GL camera axes).
         * @param timestamp when the camera took it, in seconds of the AR session's clock.
         */
        void onFrame(byte[] rgba, int width, int height, float[] intrinsics, float[] worldFromCamera,
                     double timestamp);
    }

    private Map<String, CameraFrameCallback> mCameraFrameCallbacks = new HashMap<>();

    /**
     * The latest AR camera image, without the scene, scaled so its longest side is at most maxSide. The
     * callback runs on the application thread.
     */
    public void captureCameraFrame(int maxSide, CameraFrameCallback callback) {
        if (mNativeRef == 0) {
            callback.onFrame(null, 0, 0, null, null, 0);
            return;
        }
        String key = java.util.UUID.randomUUID().toString();
        mCameraFrameCallbacks.put(key, callback);
        nativeCaptureCameraFrame(mNativeRef, key, maxSide);
    }

    // Called by native
    void onCameraFrame(String key, byte[] rgba, int width, int height, float[] intrinsics,
                       float[] worldFromCamera, double timestamp) {
        CameraFrameCallback callback = mCameraFrameCallbacks.remove(key);
        if (callback != null) {
            callback.onFrame(rgba, width, height, intrinsics, worldFromCamera, timestamp);
        }
    }

    /**
     * The latest continuous VPS localisation result, as JSON — a pollable
     * stand-in for an onLocalized event. See
     * {@code VROARSession::rvGetVPSLocalizationJson} for the keys.
     */
    public void rvGetVPSLocalization(RvScanJsonCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult("{\"available\":false}");
            return;
        }
        String key = "rvGetVPSLocalization_" + System.nanoTime();
        mRvScanJsonCallbacks.put(key, callback);
        nativeRvGetVPSLocalization(mNativeRef, key);
    }

    public void rvGetCloudAnchor(String anchorId, RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvGetCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvGetCloudAnchor(mNativeRef, key, anchorId);
    }

    public void rvListCloudAnchors(int limit, int offset, RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvListCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvListCloudAnchors(mNativeRef, key, limit, offset);
    }

    public void rvUpdateCloudAnchor(String anchorId, String name, String description,
                                     boolean isPublic, RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvUpdateCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvUpdateCloudAnchor(mNativeRef, key, anchorId,
                name        != null ? name        : "",
                description != null ? description : "",
                isPublic);
    }

    public void rvDeleteCloudAnchor(String anchorId, RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvDeleteCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvDeleteCloudAnchor(mNativeRef, key, anchorId);
    }

    public void rvFindNearbyCloudAnchors(double lat, double lng, double radius, int limit,
                                          RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvNearbyCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvFindNearbyCloudAnchors(mNativeRef, key, lat, lng, radius, limit);
    }

    public void rvAttachAssetToCloudAnchor(String anchorId, String fileUrl, long fileSize,
                                            String name, String assetType, String externalUserId,
                                            RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvAttachCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvAttachAssetToCloudAnchor(mNativeRef, key, anchorId, fileUrl, fileSize,
                name           != null ? name           : "",
                assetType      != null ? assetType      : "",
                externalUserId != null ? externalUserId : "");
    }

    public void rvRemoveAssetFromCloudAnchor(String anchorId, String assetId,
                                              RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvRemoveCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvRemoveAssetFromCloudAnchor(mNativeRef, key, anchorId, assetId);
    }

    public void rvGetProject(String projectId, RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvGetProject_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvGetProject(mNativeRef, key, projectId);
    }

    public void rvGetScene(String sceneId, RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvGetScene_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvGetScene(mNativeRef, key, sceneId);
    }

    public void rvGetSceneAssets(String sceneId, RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvGetSceneAssets_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvGetSceneAssets(mNativeRef, key, sceneId);
    }

    public void rvTrackCloudAnchorResolution(String anchorId, boolean success, double confidence,
                                              int matchCount, int inlierCount, int processingTimeMs,
                                              String platform, String externalUserId,
                                              RvCloudAnchorCallback callback) {
        if (mNativeRef == 0) {
            if (callback != null) callback.onResult(false, "", DISPOSED_ERROR);
            return;
        }
        String key = "rvTrackCloud_" + System.nanoTime();
        mRvCloudCallbacks.put(key, callback);
        nativeRvTrackCloudAnchorResolution(mNativeRef, key, anchorId, success, confidence,
                matchCount, inlierCount, processingTimeMs,
                platform       != null ? platform       : "",
                externalUserId != null ? externalUserId : "");
    }

    // Called by native - Geospatial pose result
    void onGeospatialPoseSuccess(double latitude, double longitude, double altitude, double heading,
                                  float qx, float qy, float qz, float qw,
                                  double horizontalAccuracy, double verticalAccuracy,
                                  double headingAccuracy, double orientationYawAccuracy) {
        if (mGeospatialPoseCallback != null) {
            GeospatialPose pose = new GeospatialPose();
            pose.latitude = latitude;
            pose.longitude = longitude;
            pose.altitude = altitude;
            pose.heading = heading;
            pose.quaternion[0] = qx;
            pose.quaternion[1] = qy;
            pose.quaternion[2] = qz;
            pose.quaternion[3] = qw;
            pose.horizontalAccuracy = horizontalAccuracy;
            pose.verticalAccuracy = verticalAccuracy;
            pose.headingAccuracy = headingAccuracy;
            pose.orientationYawAccuracy = orientationYawAccuracy;
            mGeospatialPoseCallback.onSuccess(pose);
            mGeospatialPoseCallback = null;
        }
    }

    void onGeospatialPoseFailure(String error) {
        if (mGeospatialPoseCallback != null) {
            mGeospatialPoseCallback.onFailure(error);
            mGeospatialPoseCallback = null;
        }
    }

    // Called by native - VPS availability result
    void onVPSAvailabilityResult(double latitude, double longitude, int availability) {
        String key = latitude + "," + longitude;
        VPSAvailabilityListener callback = mVPSAvailabilityCallbacks.get(key);
        if (callback != null) {
            VPSAvailability result;
            switch (availability) {
                case 0:
                    result = VPSAvailability.AVAILABLE;
                    break;
                case 1:
                    result = VPSAvailability.UNAVAILABLE;
                    break;
                default:
                    result = VPSAvailability.UNKNOWN;
                    break;
            }
            callback.onResult(result);
            mVPSAvailabilityCallbacks.remove(key);
        }
    }

    // Called by native - Geospatial anchor creation result
    void onGeospatialAnchorSuccess(String key, String anchorId, int type,
                                    double latitude, double longitude, double altitude, double heading,
                                    float posX, float posY, float posZ) {
        GeospatialAnchorListener callback = mGeospatialAnchorCallbacks.get(key);
        if (callback != null) {
            GeospatialAnchor anchor = new GeospatialAnchor();
            anchor.anchorId = anchorId;
            switch (type) {
                case 0:
                    anchor.type = GeospatialAnchorType.WGS84;
                    break;
                case 1:
                    anchor.type = GeospatialAnchorType.TERRAIN;
                    break;
                case 2:
                    anchor.type = GeospatialAnchorType.ROOFTOP;
                    break;
            }
            anchor.latitude = latitude;
            anchor.longitude = longitude;
            anchor.altitude = altitude;
            anchor.heading = heading;
            anchor.position[0] = posX;
            anchor.position[1] = posY;
            anchor.position[2] = posZ;
            callback.onSuccess(anchor);
            mGeospatialAnchorCallbacks.remove(key);
        }
    }

    void onGeospatialAnchorFailure(String key, String error) {
        GeospatialAnchorListener callback = mGeospatialAnchorCallbacks.get(key);
        if (callback != null) {
            callback.onFailure(error);
            mGeospatialAnchorCallbacks.remove(key);
        }
    }

    void onHostGeospatialAnchorSuccess(String key, String platformUuid) {
        HostGeospatialAnchorListener callback = mHostGeospatialAnchorCallbacks.get(key);
        if (callback != null) {
            callback.onSuccess(platformUuid);
            mHostGeospatialAnchorCallbacks.remove(key);
        }
    }

    void onHostGeospatialAnchorFailure(String key, String error) {
        HostGeospatialAnchorListener callback = mHostGeospatialAnchorCallbacks.get(key);
        if (callback != null) {
            callback.onFailure(error);
            mHostGeospatialAnchorCallbacks.remove(key);
        }
    }

    // ========================================================================
    // Scene Semantics API Methods
    // ========================================================================

    /**
     * Check if Scene Semantics mode is supported on this device.
     * Scene Semantics uses ML to classify each pixel in the camera feed
     * into categories like sky, building, tree, road, etc.
     *
     * @return true if semantic mode is supported, false otherwise.
     */
    public boolean isSemanticModeSupported() {
        if (mNativeRef == 0) {
            return false;
        }
        return nativeIsSemanticModeSupported(mNativeRef);
    }

    /**
     * Enable or disable Scene Semantics mode. When enabled, the session will
     * process each frame to generate semantic labels for each pixel.
     *
     * @param enabled true to enable semantic mode, false to disable.
     */
    public void setSemanticModeEnabled(boolean enabled) {
        if (mNativeRef == 0) return;
        nativeSetSemanticModeEnabled(mNativeRef, enabled);
    }

    /**
     * Get the fraction of pixels in the current frame that belong to the
     * specified semantic label.
     *
     * @param labelIndex The semantic label index (0-11):
     *                   0=unlabeled, 1=sky, 2=building, 3=tree, 4=road,
     *                   5=sidewalk, 6=terrain, 7=structure, 8=object,
     *                   9=vehicle, 10=person, 11=water
     * @return The fraction of pixels (0.0-1.0), or 0.0 if not available.
     */
    public float getSemanticLabelFraction(int labelIndex) {
        if (mNativeRef == 0) {
            return 0f;
        }
        return nativeGetSemanticLabelFraction(mNativeRef, labelIndex);
    }

    /**
     * A CPU copy of the current frame's whole depth map. Pixels are row-major in the depth
     * image's own axes, which cover the camera image's field of view.
     */
    public static class DepthMap {
        /** Depth image size in pixels. */
        public int width, height;
        /** Metres along the optical axis, width * height values; 0 means no estimate. */
        public float[] depth;
        /** Confidence image size in pixels; 0 when there is none. */
        public int confidenceWidth, confidenceHeight;
        /** Confidence in [0, 1], confidenceWidth * confidenceHeight values; null when there is none. */
        public float[] confidence;
        /** Pinhole intrinsics scaled to the depth image. */
        public float fx, fy, cx, cy;
        /** Column-major camera pose (GL axes) of the image the depth belongs to. */
        public float[] cameraToWorld;
    }

    /**
     * Copy the current frame's depth map, and its confidence map when ARCore gives one.
     * Requires depth to be enabled on the session (occlusion or depth capture).
     *
     * @return The depth map, or null when the frame has no depth.
     */
    public DepthMap getDepthMap() {
        if (mNativeRef == 0) {
            return null;
        }
        float[] packed = nativeGetDepthMap(mNativeRef);
        if (packed == null || packed.length < 24) {
            return null;
        }
        DepthMap map = new DepthMap();
        map.width = (int) packed[0];
        map.height = (int) packed[1];
        map.confidenceWidth = (int) packed[2];
        map.confidenceHeight = (int) packed[3];
        map.fx = packed[4];
        map.fy = packed[5];
        map.cx = packed[6];
        map.cy = packed[7];
        map.cameraToWorld = java.util.Arrays.copyOfRange(packed, 8, 24);
        int depthCount = map.width * map.height;
        int confidenceCount = map.confidenceWidth * map.confidenceHeight;
        if (packed.length < 24 + depthCount + confidenceCount) {
            return null;
        }
        map.depth = java.util.Arrays.copyOfRange(packed, 24, 24 + depthCount);
        if (confidenceCount > 0) {
            map.confidence = java.util.Arrays.copyOfRange(packed, 24 + depthCount, 24 + depthCount + confidenceCount);
        }
        return map;
    }

    // ========================================================================
    // World Mesh API
    // ========================================================================

    /**
     * Enable or disable the world mesh collision feature. When enabled, depth
     * sensor data is used to generate a physics collision mesh representing
     * real-world surfaces. This allows virtual objects to physically interact
     * with the real world.
     *
     * @param enabled true to enable world mesh, false to disable.
     */
    public void setWorldMeshEnabled(boolean enabled) {
        if (mNativeRef == 0) return;
        nativeSetWorldMeshEnabled(mNativeRef, enabled);
    }

    /**
     * Ask the AR session to measure depth so a recording started with depth can write it.
     * Reconfigures the AR session, which can make tracking jump, so call it before
     * recording starts rather than by it. Combined with what occlusion and the world mesh
     * need: it never turns their depth off. Does nothing on a device without the Depth API.
     *
     * @param enabled true to measure depth for recording.
     */
    public void setDepthCaptureEnabled(boolean enabled) {
        if (mNativeRef == 0) return;
        nativeSetDepthCaptureEnabled(mNativeRef, enabled);
    }

    /**
     * WS-C: serialize the current world mesh (vertices, confidences, triangle
     * indices) into a compact binary format for persisting as a cloud anchor
     * asset. Returns null if there is no current mesh.
     *
     * @param locationTransformCsv the value {@link RvFinishScanCallback} returned —
     *        there is no placed anchor to read a transform from otherwise.
     * @return the serialized bytes, or null.
     */
    public byte[] rvSnapshotWorldMesh(String locationTransformCsv) {
        if (mNativeRef == 0) {
            return null;
        }
        return nativeRvSnapshotWorldMesh(mNativeRef, locationTransformCsv);
    }

    /** Receives the serialized world mesh, or null if there is none yet. Called on a background thread. */
    public interface RvWorldMeshSnapshotCallback {
        void onSnapshot(byte[] bytes);
    }

    /**
     * {@link #rvSnapshotWorldMesh} without blocking the caller. Simplifying a whole room can take
     * half a second or more.
     */
    public void rvSnapshotWorldMeshAsync(String locationTransformCsv, RvWorldMeshSnapshotCallback callback) {
        if (mNativeRef == 0) {
            callback.onSnapshot(null);
            return;
        }
        nativeRvSnapshotWorldMeshAsync(mNativeRef, locationTransformCsv, callback);
    }

    /**
     * WS-C: reverse of {@link #rvSnapshotWorldMesh} — load a resolved mesh
     * snapshot and attach it for both physics collision and visual occlusion.
     * Requires {@link #setWorldMeshEnabled} to have been called with true.
     *
     * @param meshBytes bytes downloaded from the resolved anchor's mesh asset.
     * @param resolvedTransformCsv the resolved anchor's transform (16
     *        comma-separated floats).
     * @return false if there is no world mesh or the bytes are malformed.
     */
    public boolean rvLoadWorldMesh(byte[] meshBytes, String resolvedTransformCsv) {
        if (mNativeRef == 0) {
            return false;
        }
        return nativeRvLoadWorldMesh(mNativeRef, meshBytes, resolvedTransformCsv);
    }

    /**
     * Configures how depth frames are fused across time.
     *
     * Additive rather than more parameters on setWorldMeshConfig, whose signature is public API.
     * Changing the voxel size or the memory budget once a room has been fused starts a new room at
     * the new values: a volume fused at one resolution cannot be carried into another.
     *
     * @param accumulate   false rebuilds from the current frame, as before fusion existed
     * @param voxelSize    fusion voxel edge in meters; 0 keeps the current value
     * @param maxMemoryMB  budget for the fused volume; 0 keeps the current value
     */
    public void setWorldMeshFusion(boolean accumulate, float voxelSize, int maxMemoryMB) {
        if (mNativeRef == 0) return;
        nativeSetWorldMeshFusion(mNativeRef, accumulate, voxelSize, maxMemoryMB);
    }

    /**
     * Sets the color of the world mesh wireframe drawn with debugDrawEnabled. Red by default.
     *
     * @param color the color as an ARGB int; its alpha is ignored
     */
    public void setWorldMeshDebugDrawColor(int color) {
        if (mNativeRef == 0) return;
        nativeSetWorldMeshDebugDrawColor(mNativeRef, Color.red(color) / 255.0f,
                Color.green(color) / 255.0f, Color.blue(color) / 255.0f);
    }

    /**
     * Clears the world mesh, so the next scan starts from an empty room instead of carrying the
     * last one into it.
     *
     * On the depth-image and monocular paths this empties the fused volume. On a LiDAR device ARKit
     * owns the accumulation, so the mesh is cleared until ARKit's next mesh-anchor update puts it
     * back: a snapshot taken in between finds no mesh.
     */
    public void resetWorldMesh() {
        if (mNativeRef == 0) return;
        nativeResetWorldMesh(mNativeRef);
    }

    /**
     * Configure the world mesh generation and physics properties.
     *
     * @param stride Sample every Nth pixel from depth image (lower = more detail)
     * @param minConfidence Minimum confidence threshold for depth samples (0.0-1.0)
     * @param maxDepth Maximum depth distance in meters
     * @param updateIntervalMs Minimum time between mesh updates in milliseconds
     * @param meshPersistenceMs Time to keep mesh after depth data is lost
     * @param friction Surface friction coefficient (0.0-1.0)
     * @param restitution Bounciness of the surface (0.0-1.0)
     * @param collisionTag Tag for identifying world mesh collisions
     */
    public void setWorldMeshConfig(int stride, float minConfidence, float maxDepth,
                                    double updateIntervalMs, double meshPersistenceMs,
                                    float friction, float restitution, String collisionTag) {
        if (mNativeRef == 0) return;
        nativeSetWorldMeshConfig(mNativeRef, stride, minConfidence, maxDepth,
                                  updateIntervalMs, meshPersistenceMs,
                                  friction, restitution, collisionTag, false);
    }

    /**
     * Configure the world mesh generation and physics properties with debug visualization.
     *
     * @param stride Sample every Nth pixel from depth image (lower = more detail)
     * @param minConfidence Minimum confidence threshold for depth samples (0.0-1.0)
     * @param maxDepth Maximum depth distance in meters
     * @param updateIntervalMs Minimum time between mesh updates in milliseconds
     * @param meshPersistenceMs Time to keep mesh after depth data is lost
     * @param friction Surface friction coefficient (0.0-1.0)
     * @param restitution Bounciness of the surface (0.0-1.0)
     * @param collisionTag Tag for identifying world mesh collisions
     * @param debugDrawEnabled Enable wireframe visualization of the depth mesh
     */
    public void setWorldMeshConfig(int stride, float minConfidence, float maxDepth,
                                    double updateIntervalMs, double meshPersistenceMs,
                                    float friction, float restitution, String collisionTag,
                                    boolean debugDrawEnabled) {
        if (mNativeRef == 0) return;
        nativeSetWorldMeshConfig(mNativeRef, stride, minConfidence, maxDepth,
                                  updateIntervalMs, meshPersistenceMs,
                                  friction, restitution, collisionTag, debugDrawEnabled);
    }

    private native long nativeCreateARSceneController();
    private native long nativeCreateARSceneControllerDeclarative();
    private native long nativeCreateARSceneDelegate(long sceneControllerRef);
    private native void nativeDestroyARSceneDelegate(long delegateRef);
    private native void nativeSetAnchorDetectionTypes(long sceneControllerRef, String[] types);
    private native void nativeAddARNode(long sceneControllerRef, long arPlaneRef);
    private native void nativeUpdateARNode(long sceneControllerRef, long arPlaneRef);
    private native void nativeRemoveARNode(long sceneControllerRef, long arPlaneRef);
    private native void nativeDisplayPointCloud(long sceneControllerRef, boolean displayPointCloud);
    private native void nativeResetPointCloudSurface(long sceneControllerRef);
    private native void nativeSetPointCloudSurface(long sceneControllerRef, long surfaceRef);
    private native void nativeSetPointCloudSurfaceScale(long sceneControllerRef, float scaleX, float scaleY, float scaleZ);
    private native void nativeSetPointCloudMaxPoints(long sceneControllerRef, int maxPoints);
    private native void nativeLoadARImageDatabase(long sceneControllerRef, String uri, boolean useImperative);
    private native void nativeUnloadARImageDatabase(long sceneControllerRef, boolean useImperative);
    private native void nativeAddARImageTarget(long sceneControllerRef, long arImageTargetRef);
    private native void nativeRemoveARImageTarget(long sceneControllerRef, long arImageTargetRef);
    private native void nativeAddARImageTargetDeclarative(long sceneControllerRef, long arImagetTargetRef);
    private native void nativeRemoveARImageTargetDeclarative(long sceneControllerRef, long arImageTargetRef);
    private native void nativeHostCloudAnchor(long sceneControllerRef, String anchorId, int ttlDays);
    private native void nativeResolveCloudAnchor(long sceneControllerRef, String cloudAnchorId);
    private native String nativeGetCloudAnchorStatus(long sceneControllerRef);
    private native void nativeSetReactVisionConfig(long sceneControllerRef, String apiKey, String projectId, String endpoint);
    private native void nativeSetGeospatialAnchorProvider(long sceneControllerRef, String provider);
    private native float nativeGetAmbientLightIntensity(long sceneControllerRef);
    private native long nativeCreateAnchoredNode(long sceneControllerRef, float px, float py, float pz,
                                                 float qx, float qy, float qz, float qw);
    private native float[] nativeGetAmbientLightColor(long sceneControllerRef);
    private native void nativeSetOcclusionMode(long sceneControllerRef, int mode);
    private native void nativeSetFrontCameraEnabled(long sceneControllerRef, boolean enabled);
    private native boolean nativeIsOcclusionSupported(long sceneControllerRef);
    private native boolean nativeIsOcclusionModeSupported(long sceneControllerRef, int mode);

    // Geospatial API native methods
    private native boolean nativeIsGeospatialModeSupported(long sceneControllerRef);
    private native void nativeSetGeospatialModeEnabled(long sceneControllerRef, boolean enabled);
    private native int nativeGetEarthTrackingState(long sceneControllerRef);
    private native void nativeGetCameraGeospatialPose(long sceneControllerRef);
    private native void nativeSetLastKnownLocation(long sceneControllerRef,
                                                   double lat, double lng, double alt,
                                                   double horizAcc, double vertAcc,
                                                   double heading, double headingAcc);
    private native void nativeSetCameraHeading(long sceneControllerRef,
                                               double heading, double headingAcc);
    private native void nativeCheckVPSAvailability(long sceneControllerRef, double latitude, double longitude);
    private native void nativeCreateGeospatialAnchor(long sceneControllerRef, String key,
                                                      double latitude, double longitude, double altitude,
                                                      float qx, float qy, float qz, float qw);
    private native void nativeHostGeospatialAnchor(long sceneControllerRef, String key,
                                                    double latitude, double longitude, double altitude,
                                                    String altitudeMode);
    private native void nativeResolveGeospatialAnchor(long sceneControllerRef, String key,
                                                       String platformUuid,
                                                       float qx, float qy, float qz, float qw);
    private native void nativeCreateTerrainAnchor(long sceneControllerRef, String key,
                                                   double latitude, double longitude, double altitudeAboveTerrain,
                                                   float qx, float qy, float qz, float qw);
    private native void nativeCreateRooftopAnchor(long sceneControllerRef, String key,
                                                   double latitude, double longitude, double altitudeAboveRooftop,
                                                   float qx, float qy, float qz, float qw);
    private native void nativeRemoveGeospatialAnchor(long sceneControllerRef, String anchorId);
    private native void nativeRvGetGeospatialAnchor(long sceneControllerRef, String key, String anchorId);
    private native void nativeRvFindNearbyGeospatialAnchors(long sceneControllerRef, String key,
                                                             double lat, double lng,
                                                             double radius, int limit);
    private native void nativeRvUpdateGeospatialAnchor(long sceneControllerRef, String key,
                                                        String anchorId, String sceneAssetId,
                                                        String sceneId, String name,
                                                        String userAssetId);
    private native void nativeRvUploadAsset(long sceneControllerRef, String key,
                                             String filePath, String assetType,
                                             String fileName, String appUserId);
    private native void nativeRvDeleteGeospatialAnchor(long sceneControllerRef, String key,
                                                        String anchorId);
    private native void nativeRvListGeospatialAnchors(long sceneControllerRef, String key,
                                                       int limit, int offset);

    // Cloud anchor management native methods
    private native void nativeRvStartScan(long sceneControllerRef);
    private native void nativeRvCancelOperations(long sceneControllerRef);
    private native void nativeRvGetWorldMeshStats(long sceneControllerRef, String key);
    private native void nativeGetCameraIntrinsics(long sceneControllerRef, String key);
    private native void nativeSetTorchEnabled(long sceneControllerRef, String key, boolean enabled);
    private native void nativeSetCameraZoom(long sceneControllerRef, String key, float zoom);
    private native void nativeRvGetScanStatus(long sceneControllerRef, String key);
    private native void nativeRvGetScanDiagnostics(long sceneControllerRef, String key);
    private native void nativeRvFinishScan(long sceneControllerRef, String key, int ttlDays);
    private native void nativeRvLoadVPSMap(long sceneControllerRef, String key, byte[] rvmapBytes);
    private native void nativeRvUnloadVPSMap(long sceneControllerRef);
    private native void nativeRvStartVPSServerSession(long sceneControllerRef, String key);
    private native void nativeRvStopVPSServerSession(long sceneControllerRef);
    private native void nativeRvReportVPSServerFix(long sceneControllerRef, String key, float[] worldFromCamera,
                                                   float[] mapFromCamera, int inliers);
    private native boolean nativeSetVPSMapMesh(long sceneControllerRef, byte[] rvwmBytes,
                                               boolean occlusion, boolean physics);
    private native void nativeClearVPSMapMesh(long sceneControllerRef);
    private native void nativeAddVPSAnchorNode(long sceneControllerRef, long nodeRef);
    private native void nativeRemoveVPSAnchorNode(long sceneControllerRef, long nodeRef);
    private native void nativeCaptureCameraFrame(long sceneControllerRef, String key, int maxSide);
    private native void nativeCaptureVPSQueryFrame(long sceneControllerRef, String key, int maxSide);
    private native void nativeRvGetVPSLocalization(long sceneControllerRef, String key);
    private native void nativeRvCreateSharedFrame(long sceneControllerRef, String key, String groupId);
    private native void nativeRvJoinSharedFrame(long sceneControllerRef, String key, String groupId);
    private native void nativeRvGetCloudAnchor(long sceneControllerRef, String key, String anchorId);
    private native void nativeRvListCloudAnchors(long sceneControllerRef, String key,
                                                  int limit, int offset);
    private native void nativeRvUpdateCloudAnchor(long sceneControllerRef, String key,
                                                   String anchorId, String name,
                                                   String description, boolean isPublic);
    private native void nativeRvDeleteCloudAnchor(long sceneControllerRef, String key, String anchorId);
    private native void nativeRvFindNearbyCloudAnchors(long sceneControllerRef, String key,
                                                        double lat, double lng,
                                                        double radius, int limit);
    private native void nativeRvGetProject(long sceneControllerRef, String key, String projectId);
    private native void nativeRvGetScene(long sceneControllerRef, String key, String sceneId);
    private native void nativeRvGetSceneAssets(long sceneControllerRef, String key, String sceneId);
    private native void nativeRvAttachAssetToCloudAnchor(long sceneControllerRef, String key,
                                                          String anchorId, String fileUrl,
                                                          long fileSize, String name,
                                                          String assetType, String externalUserId);
    private native void nativeRvRemoveAssetFromCloudAnchor(long sceneControllerRef, String key,
                                                            String anchorId, String assetId);
    private native void nativeRvTrackCloudAnchorResolution(long sceneControllerRef, String key,
                                                            String anchorId, boolean success,
                                                            double confidence, int matchCount,
                                                            int inlierCount, int processingTimeMs,
                                                            String platform, String externalUserId);

    // Scene Semantics API native methods
    private native boolean nativeIsSemanticModeSupported(long sceneControllerRef);
    private native void nativeSetSemanticModeEnabled(long sceneControllerRef, boolean enabled);
    private native float nativeGetSemanticLabelFraction(long sceneControllerRef, int labelIndex);
    private native float[] nativeGetDepthMap(long sceneControllerRef);

    // World Mesh API native methods
    private native void nativeSetWorldMeshEnabled(long sceneControllerRef, boolean enabled);
    private native void nativeSetDepthCaptureEnabled(long sceneControllerRef, boolean enabled);
    private native byte[] nativeRvSnapshotWorldMesh(long sceneControllerRef, String locationTransformCsv);
    private native void nativeRvSnapshotWorldMeshAsync(long sceneControllerRef, String locationTransformCsv,
                                                       RvWorldMeshSnapshotCallback callback);
    private native boolean nativeRvLoadWorldMesh(long sceneControllerRef, byte[] meshBytes, String resolvedTransformCsv);
    private native void nativeResetWorldMesh(long sceneControllerRef);
    private native void nativeSetWorldMeshFusion(long sceneControllerRef, boolean accumulate, float voxelSize, int maxMemoryMB);
    private native void nativeSetWorldMeshDebugDrawColor(long sceneControllerRef, float red, float green, float blue);
    private native void nativeSetWorldMeshConfig(long sceneControllerRef,
                                                  int stride,
                                                  float minConfidence,
                                                  float maxDepth,
                                                  double updateIntervalMs,
                                                  double meshPersistenceMs,
                                                  float friction,
                                                  float restitution,
                                                  String collisionTag,
                                                  boolean debugDrawEnabled);
    private native void nativeStartRecording(long sceneControllerRef, String outputDir, boolean depth,
                                             double maxExposureSeconds, boolean torch);
    private native double[] nativeGetCaptureConditions(long sceneControllerRef);
    private native void nativeStopRecording(long sceneControllerRef);
    private native void nativeStopRecordingIfOwner(long sceneControllerRef);
    private native int nativeGetRecordingStatus(long sceneControllerRef);
    private native boolean nativeIsOpenXRSession(long sceneControllerRef);
    private native float[] nativeLocateHeadAt(long sceneControllerRef, long monotonicNs);
    private native int nativeProcessCameraFrame(long sceneControllerRef, byte[] y, int width, int height,
                                                int stride, float[] cameraPose, float fx, float fy, float cx, float cy);
    private native boolean nativeHasImageTargets(long sceneControllerRef);
    private native boolean nativeIsRecordingSupported(long sceneControllerRef, boolean depth);
    private native void nativeReportRecordingError(long sceneControllerRef, String error);

    // Called by JNI

    /**
     * @hide
     */
    void onTrackingUpdated(int stateInt, int reasonInt) {
        if (mListener == null) {
            return;
        }
        TrackingState state = getTrackingState(stateInt);
        if (state == TrackingState.NORMAL && !mHasTrackingInitialized){
            mHasTrackingInitialized = true;
            mListener.onTrackingInitialized();
        }

        mListener.onTrackingUpdated(getTrackingState(stateInt), getTrackingStateReason(reasonInt));
    }

    /**
     * @hide
     */
    private static TrackingState getTrackingState(int stateInt){
        switch(stateInt){
            case 1:
                return TrackingState.UNAVAILABLE;
            case 2:
                return TrackingState.LIMITED;
            case 3:
                return TrackingState.NORMAL;
        }

        return TrackingState.UNAVAILABLE;
    }

    /**
     * @hide
     */
    private static TrackingStateReason getTrackingStateReason(int stateInt) {
        switch(stateInt) {
            case 1:
                return TrackingStateReason.NONE;
            case 2:
                return TrackingStateReason.EXCESSIVE_MOTION;
            case 3:
                return TrackingStateReason.INSUFFICIENT_FEATURES;
            case 4:
                return TrackingStateReason.INSUFFICIENT_LIGHT;
        }
        return TrackingStateReason.NONE;
    }

    /**
     * @hide
     */
    void onAmbientLightUpdate(float intensity, float r, float g, float b) {
        Listener delegate;
        if (mListener != null) {
            mListener.onAmbientLightUpdate(intensity, new Vector(r, g, b));
        }
    }
    /**
     * @hide
     */
    void onDepthReady() {
        if (mListener != null) {
            mListener.onDepthReady();
        }
    }
    /**
     * @hide
     */
    void onAnchorFound(ARAnchor anchor, long nodeNativeRef) {
        // We still process the Node even if no listener is installed, so that the Node gets
        // added to ARNode.nodeARMap
        ARNode node = null;
        if (nodeNativeRef != 0) {
            node = new ARNode(nodeNativeRef);
        }
        if (mListener != null) {
            mListener.onAnchorFound(anchor, node);
        }
    }
    /**
     * @hide
     */
    void onAnchorUpdated(ARAnchor anchor, int nodeId) {
        if (mListener != null) {
            ARNode node = null;
            if (nodeId != 0) {
                node = ARNode.getARNodeWithID(nodeId);
            }
            mListener.onAnchorUpdated(anchor, node);
        }
    }
    /**
     * @hide
     */
    /* Called by Native */
    void onAnchorRemoved(ARAnchor anchor, int nodeId) {
        // We still process the Node even if no listener is installed, so that the Node gets
        // removed from ARNode.nodeARMap
        ARNode node = null;
        if (nodeId != 0) {
            node = ARNode.removeARNodeWithID(nodeId);
        }
        if (mListener != null) {
            mListener.onAnchorRemoved(anchor, node);
        }
    }

    /**
     * @hide
     */
    /* Called by Native */
    void onLoadARImageDatabaseSuccess() {
        if (mLoadARImageDatabaseListener != null) {
            mLoadARImageDatabaseListener.onSuccess();
        }
    }

    /**
     * @hide
     */
    /* Called by Native */
    void onLoadARImageDatabaseFailure(String message) {
        if (mLoadARImageDatabaseListener != null) {
            mLoadARImageDatabaseListener.onFailure(message);
        }
    }

    /**
     * Creates a builder for building complex {@link ARScene} objects.
     *
     * @return {@link ARSceneBuilder} object.
     */
    public static ARSceneBuilder<? extends Scene, ? extends SceneBuilder> builder() {
        return new ARSceneBuilder<>();
    }
// +---------------------------------------------------------------------------+
// | ARSceneBuilder class for ARScene
// +---------------------------------------------------------------------------+

    /**
     * ARSceneBuilder for building {@link ARScene}.
     */
    public static class ARSceneBuilder<R extends ARScene, B extends ARSceneBuilder<R, B>> extends SceneBuilder<R, B> {
        private R aRScene;

        /**
         * Constructor for SceneBuilder class.
         */
        public ARSceneBuilder() {
            this.aRScene = (R) new ARScene();
        }

        /**
         * Refer to {@link ARScene#setListener(Listener)}.
         *
         * @return This builder.
         */
        public ARSceneBuilder listener(Listener listener) {
            aRScene.setListener(listener);
            return (B) this;
        }

        /**
         * Refer to {@link ARScene#displayPointCloud(boolean)}.
         *
         * @return This builder.
         */
        public ARSceneBuilder displayPointCloud(boolean displayPointCloud) {
            aRScene.displayPointCloud(displayPointCloud);
            return (B) this;
        }

        /**
         * Refer to {@link ARScene#setPointCloudSurface(Surface)}.
         *
         * @return This builder.
         */
        public ARSceneBuilder pointCloudSurface(Surface pointCloudSurface) {
            aRScene.setPointCloudSurface(pointCloudSurface);
            return (B) this;
        }

        /**
         * Refer to {@link ARScene#setPointCloudSurfaceScale(Vector)}.
         *
         * @return This builder.
         */
        public ARSceneBuilder pointCloudSurfaceScale(Vector pointCloudSurfaceScale) {
            aRScene.setPointCloudSurfaceScale(pointCloudSurfaceScale);
            return (B) this;
        }

        /**
         * Refer to {@link ARScene#setPointCloudMaxPoints(int)}.
         *
         * @return This builder.
         */
        public ARSceneBuilder pointCloudMaxPoints(Integer pointCloudMaxPoints) {
            aRScene.setPointCloudMaxPoints(pointCloudMaxPoints);
            return (B) this;
        }
    }
}
