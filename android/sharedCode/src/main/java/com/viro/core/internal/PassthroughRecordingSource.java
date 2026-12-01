//
//  PassthroughRecordingSource.java
//  ViroCore
//
//  Feeds ARSessionRecorder from a Quest headset: frames from the left passthrough
//  camera (Meta's Passthrough Camera API, plain Camera2 on Quest 3 / 3S with
//  Horizon OS v74+), each posed with the head pose at its exposure time times
//  the lens's pose on the headset. The recording is then the same video.mp4 +
//  session.jsonl a phone writes, so ViroScan and the replay tools read it as is.
//
//  Needs android.permission.CAMERA and horizonos.permission.HEADSET_CAMERA,
//  both granted at runtime; without them, or on a headset with no passthrough
//  camera, start() reports the error and nothing is recorded.
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.
//
package com.viro.core.internal;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.graphics.Rect;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.util.Size;

import java.nio.ByteBuffer;
import java.util.Collections;
import java.util.Locale;

public class PassthroughRecordingSource {

    private static final String TAG = "ViroPassthroughRec";
    private static final String META_CAMERA_SOURCE = "com.meta.extra_metadata.camera_source";
    private static final String META_CAMERA_POSITION = "com.meta.extra_metadata.position";
    private static final int TARGET_WIDTH = 1280, TARGET_HEIGHT = 960;
    /** Every other frame of the camera's 60 Hz: what ViroScan uses, at half the encoder load. */
    private static final long MIN_FRAME_INTERVAL_NS = 30_000_000L;

    /** Where the head was at a CLOCK_MONOTONIC time: [qx, qy, qz, qw, px, py, pz], or null. */
    public interface HeadLocator {
        float[] locateHeadAt(long monotonicNs);
    }

    public interface Listener {
        void onStarted();
        void onError(String message);
    }

    private final Context mContext;
    private final ARSessionRecorder mRecorder;
    private final HeadLocator mHeadLocator;
    private final Listener mListener;

    private HandlerThread mThread;
    private Handler mHandler;
    private CameraDevice mCamera;
    private CameraCaptureSession mSession;
    private ImageReader mReader;
    private volatile boolean mRunning;
    private boolean mStartedReported;

    // Per camera, fixed for the session.
    private float mFx, mFy, mCx, mCy;
    private float[] mLensRotation = {0, 0, 0, 1};   // x, y, z, w
    private float[] mLensTranslation = {0, 0, 0};
    private boolean mTimestampIsBoottime;
    private long mLastFrameNs = Long.MIN_VALUE;
    private int mPoselessFrames;

    public PassthroughRecordingSource(Context context, ARSessionRecorder recorder,
                                      HeadLocator headLocator, Listener listener) {
        mContext = context.getApplicationContext();
        mRecorder = recorder;
        mHeadLocator = headLocator;
        mListener = listener;
    }

    /** Whether this device has a passthrough camera this source could open. */
    public static boolean isAvailable(Context context) {
        try {
            CameraManager mgr = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
            return mgr != null && pickCamera(mgr) != null;
        } catch (Exception e) {
            return false;
        }
    }

    public void start() {
        if (mContext.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            mListener.onError("CAMERA permission not granted");
            return;
        }
        if (mContext.checkSelfPermission("horizonos.permission.HEADSET_CAMERA") != PackageManager.PERMISSION_GRANTED) {
            mListener.onError("horizonos.permission.HEADSET_CAMERA not granted");
            return;
        }
        mRunning = true;
        mThread = new HandlerThread("ViroPassthroughRec");
        mThread.start();
        mHandler = new Handler(mThread.getLooper());
        mHandler.post(this::open);
    }

    public void stop() {
        mRunning = false;
        Handler handler = mHandler;
        HandlerThread thread = mThread;
        mHandler = null;
        mThread = null;
        if (handler != null) {
            handler.post(() -> {
                try { if (mSession != null) mSession.close(); } catch (Exception ignored) {}
                try { if (mCamera != null) mCamera.close(); } catch (Exception ignored) {}
                try { if (mReader != null) mReader.close(); } catch (Exception ignored) {}
                mSession = null;
                mCamera = null;
                mReader = null;
            });
        }
        if (thread != null) {
            thread.quitSafely();
            try {
                thread.join(1000);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
    }

    // ── Camera ──────────────────────────────────────────────────────────────

    /** The left passthrough camera; the right one if the left is not tagged. */
    private static String pickCamera(CameraManager mgr) throws CameraAccessException {
        String any = null;
        for (String id : mgr.getCameraIdList()) {
            CameraCharacteristics c = mgr.getCameraCharacteristics(id);
            int source = -1, position = -1;
            for (CameraCharacteristics.Key<?> key : c.getKeys()) {
                if (META_CAMERA_SOURCE.equals(key.getName())) source = byteValue(c.get(key));
                else if (META_CAMERA_POSITION.equals(key.getName())) position = byteValue(c.get(key));
            }
            if (source != 0) continue;
            if (position == 0) return id;
            if (any == null) any = id;
        }
        return any;
    }

    private static int byteValue(Object v) {
        if (v instanceof Byte) return ((Byte) v) & 0xFF;
        if (v instanceof Integer) return (Integer) v;
        if (v instanceof byte[] && ((byte[]) v).length > 0) return ((byte[]) v)[0] & 0xFF;
        return -1;
    }

    @SuppressWarnings("MissingPermission") // checked in start()
    private void open() {
        CameraManager mgr = (CameraManager) mContext.getSystemService(Context.CAMERA_SERVICE);
        try {
            String id = mgr == null ? null : pickCamera(mgr);
            if (id == null) {
                fail("This headset has no passthrough camera (Quest 3 / 3S with Horizon OS v74+)");
                return;
            }
            CameraCharacteristics c = mgr.getCameraCharacteristics(id);
            StreamConfigurationMap map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            Size size = pickSize(map.getOutputSizes(ImageFormat.YUV_420_888));
            readCalibration(c, size);
            Integer tsSource = c.get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE);
            mTimestampIsBoottime = tsSource != null
                    && tsSource == CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME;
            mRecorder.setHeaderExtra(String.format(Locale.US,
                    "\"source\":\"quest_passthrough\",\"lens_pose\":{\"rotation\":[%.6f,%.6f,%.6f,%.6f],"
                            + "\"translation\":[%.6f,%.6f,%.6f]},\"pose_is\":\"head_x_lens\"",
                    mLensRotation[0], mLensRotation[1], mLensRotation[2], mLensRotation[3],
                    mLensTranslation[0], mLensTranslation[1], mLensTranslation[2]));

            mReader = ImageReader.newInstance(size.getWidth(), size.getHeight(), ImageFormat.YUV_420_888, 3);
            mReader.setOnImageAvailableListener(this::onImage, mHandler);
            mgr.openCamera(id, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice device) {
                    mCamera = device;
                    if (!mRunning) {
                        device.close();
                        return;
                    }
                    createSession();
                }
                @Override public void onDisconnected(CameraDevice device) {
                    device.close();
                    mCamera = null;
                }
                @Override public void onError(CameraDevice device, int error) {
                    device.close();
                    mCamera = null;
                    fail("Passthrough camera error " + error);
                }
            }, mHandler);
        } catch (CameraAccessException | SecurityException | IllegalArgumentException e) {
            fail("Could not open the passthrough camera: " + e.getMessage());
        }
    }

    private static Size pickSize(Size[] sizes) {
        for (Size s : sizes) {
            if (s.getWidth() == TARGET_WIDTH && s.getHeight() == TARGET_HEIGHT) return s;
        }
        Size best = null;
        for (Size s : sizes) {
            if (s.getWidth() <= TARGET_WIDTH && (best == null
                    || (long) s.getWidth() * s.getHeight() > (long) best.getWidth() * best.getHeight())) {
                best = s;
            }
        }
        return best != null ? best : Collections.min(java.util.Arrays.asList(sizes),
                (a, b) -> Long.compare((long) a.getWidth() * a.getHeight(), (long) b.getWidth() * b.getHeight()));
    }

    /**
     * Intrinsics are given for the sensor's pre-correction active array; the stream is that
     * array scaled and centre-cropped to the stream's aspect, so they follow the same crop and
     * scale. The lens pose is the camera's place on the headset.
     */
    private void readCalibration(CameraCharacteristics c, Size size) {
        float[] k = c.get(CameraCharacteristics.LENS_INTRINSIC_CALIBRATION);
        Rect active = c.get(CameraCharacteristics.SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE);
        int w = size.getWidth(), h = size.getHeight();
        if (k != null && k.length >= 4 && active != null && active.width() > 0 && active.height() > 0) {
            float aw = active.width(), ah = active.height();
            float cropW = Math.min(aw, ah * w / (float) h);
            float cropH = Math.min(ah, aw * h / (float) w);
            float s = w / cropW;
            mFx = k[0] * s;
            mFy = k[1] * s;
            mCx = (k[2] - (aw - cropW) / 2f) * s;
            mCy = (k[3] - (ah - cropH) / 2f) * s;
        } else {
            // No calibration: a 90° horizontal field of view, centred. ViroScan refines it.
            mFx = mFy = w / 2f;
            mCx = w / 2f;
            mCy = h / 2f;
            Log.w(TAG, "No lens calibration; recording with nominal intrinsics");
        }
        float[] r = c.get(CameraCharacteristics.LENS_POSE_ROTATION);
        float[] t = c.get(CameraCharacteristics.LENS_POSE_TRANSLATION);
        if (r != null && r.length == 4) mLensRotation = r;
        if (t != null && t.length == 3) mLensTranslation = t;
    }

    private void createSession() {
        try {
            mCamera.createCaptureSession(Collections.singletonList(mReader.getSurface()),
                    new CameraCaptureSession.StateCallback() {
                @Override public void onConfigured(CameraCaptureSession session) {
                    if (mCamera == null || !mRunning) return;
                    mSession = session;
                    try {
                        CaptureRequest.Builder req = mCamera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                        req.addTarget(mReader.getSurface());
                        session.setRepeatingRequest(req.build(), null, mHandler);
                    } catch (CameraAccessException e) {
                        fail("Passthrough capture failed: " + e.getMessage());
                    }
                }
                @Override public void onConfigureFailed(CameraCaptureSession session) {
                    fail("Passthrough capture session configuration failed");
                }
            }, mHandler);
        } catch (CameraAccessException e) {
            fail("Passthrough capture failed: " + e.getMessage());
        }
    }

    // ── Frames ──────────────────────────────────────────────────────────────

    private void onImage(ImageReader reader) {
        Image image = null;
        try {
            image = reader.acquireLatestImage();
            if (image == null || !mRunning) return;
            long ts = image.getTimestamp();
            if (mLastFrameNs != Long.MIN_VALUE && ts - mLastFrameNs < MIN_FRAME_INTERVAL_NS) return;

            long monotonicNs = mTimestampIsBoottime
                    ? ts - (SystemClock.elapsedRealtimeNanos() - System.nanoTime())
                    : ts;
            float[] head = mHeadLocator.locateHeadAt(monotonicNs);
            if (head == null) {
                // Tracking lost, or the headset cannot place this moment: the frame is dropped
                // rather than recorded with a guessed pose.
                if (++mPoselessFrames == 30) Log.w(TAG, "No head pose for 30 frames; are the headset's timestamps converted?");
                return;
            }
            mPoselessFrames = 0;
            mLastFrameNs = ts;

            float[] pose = cameraPose(head);
            Image.Plane[] p = image.getPlanes();
            int[] dims = {image.getWidth(), image.getHeight(),
                    p[0].getRowStride(), p[1].getRowStride(), p[1].getPixelStride(),
                    p[2].getRowStride(), p[2].getPixelStride()};
            mRecorder.onRecordingFrame(bytes(p[0].getBuffer()), bytes(p[1].getBuffer()), bytes(p[2].getBuffer()),
                    dims, monotonicNs, pose, null, null, null, null, 0);
            if (!mStartedReported) {
                mStartedReported = true;
                mListener.onStarted();
            }
        } catch (Exception e) {
            Log.w(TAG, "frame dropped", e);
        } finally {
            if (image != null) image.close();
        }
    }

    private static byte[] bytes(ByteBuffer b) {
        ByteBuffer d = b.duplicate();
        d.rewind();
        byte[] out = new byte[d.remaining()];
        d.get(out);
        return out;
    }

    /**
     * The camera's pose in the world, as the recorder takes it: [qx, qy, qz, qw, px, py, pz,
     * fx, fy, cx, cy], GL camera axes (+X right, +Y up, -Z forward) like ARCore's.
     *
     * world_cam = world_head * lens, where the lens pose (Camera2 LENS_POSE_*) is the camera
     * in the headset's frame with the camera's optical axes (+X right, +Y down, +Z forward);
     * a 180° turn about X takes those to GL axes. The raw lens pose is also in the header, so
     * a consumer can recompose it should the headset report it in another convention.
     */
    float[] cameraPose(float[] head) {
        float[] qh = {head[0], head[1], head[2], head[3]};
        float[] ql = mLensRotation;
        float[] flip = {1, 0, 0, 0}; // 180° about X
        float[] q = mul(mul(qh, ql), flip);
        float[] t = rotate(qh, mLensTranslation);
        return new float[]{q[0], q[1], q[2], q[3],
                head[4] + t[0], head[5] + t[1], head[6] + t[2],
                mFx, mFy, mCx, mCy};
    }

    static float[] mul(float[] a, float[] b) {
        return new float[]{
                a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
                a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
                a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
    }

    static float[] rotate(float[] q, float[] v) {
        float[] p = {v[0], v[1], v[2], 0};
        float[] qc = {-q[0], -q[1], -q[2], q[3]};
        float[] r = mul(mul(q, p), qc);
        return new float[]{r[0], r[1], r[2]};
    }

    private void fail(String message) {
        Log.e(TAG, message);
        mRunning = false;
        mListener.onError(message);
    }
}
