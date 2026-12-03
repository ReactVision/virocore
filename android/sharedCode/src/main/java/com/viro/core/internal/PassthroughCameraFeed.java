//
//  PassthroughCameraFeed.java
//  ViroCore
//
//  The Quest's left passthrough camera (Meta's Passthrough Camera API: plain
//  Camera2 on Quest 3 / 3S with Horizon OS v74+), shared by whatever needs its
//  frames: session recording and image targets. Camera2 opens a camera once, so
//  the feed opens it for the first listener and closes it after the last.
//
//  Needs android.permission.CAMERA and horizonos.permission.HEADSET_CAMERA,
//  both granted at runtime.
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
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;

public class PassthroughCameraFeed {

    private static final String TAG = "ViroPassthroughCam";
    private static final String META_CAMERA_SOURCE = "com.meta.extra_metadata.camera_source";
    private static final String META_CAMERA_POSITION = "com.meta.extra_metadata.position";
    private static final int TARGET_WIDTH = 1280, TARGET_HEIGHT = 960;

    public interface Listener {
        /** A frame; the image is only valid during the call. monotonicNs is its exposure on CLOCK_MONOTONIC. */
        void onFrame(Image image, long monotonicNs, PassthroughCameraFeed feed);
        void onError(String message);
    }

    private static PassthroughCameraFeed sInstance;

    /** The process's feed. */
    public static synchronized PassthroughCameraFeed get(Context context) {
        if (sInstance == null) {
            sInstance = new PassthroughCameraFeed(context.getApplicationContext());
        }
        return sInstance;
    }

    private final Context mContext;
    private final List<Listener> mListeners = new CopyOnWriteArrayList<>();
    private HandlerThread mThread;
    private Handler mHandler;
    private CameraDevice mCamera;
    private CameraCaptureSession mSession;
    private ImageReader mReader;
    private volatile boolean mOpen;

    // Per camera, fixed while it is open.
    private volatile float mFx, mFy, mCx, mCy;
    private volatile float[] mLensRotation = {0, 0, 0, 1};   // x, y, z, w
    private volatile float[] mLensTranslation = {0, 0, 0};
    private boolean mTimestampIsBoottime;

    private PassthroughCameraFeed(Context context) {
        mContext = context;
    }

    /** Whether this device has a passthrough camera. */
    public static boolean isAvailable(Context context) {
        try {
            CameraManager mgr = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
            return mgr != null && pickCamera(mgr) != null;
        } catch (Exception e) {
            return false;
        }
    }

    public synchronized void addListener(Listener listener) {
        if (mListeners.contains(listener)) return;
        if (mContext.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            listener.onError("CAMERA permission not granted");
            return;
        }
        if (mContext.checkSelfPermission("horizonos.permission.HEADSET_CAMERA") != PackageManager.PERMISSION_GRANTED) {
            listener.onError("horizonos.permission.HEADSET_CAMERA not granted");
            return;
        }
        mListeners.add(listener);
        if (!mOpen) {
            mOpen = true;
            mThread = new HandlerThread("ViroPassthroughCam");
            mThread.start();
            mHandler = new Handler(mThread.getLooper());
            mHandler.post(this::open);
        }
    }

    public synchronized void removeListener(Listener listener) {
        mListeners.remove(listener);
        if (mListeners.isEmpty() && mOpen) {
            close();
        }
    }

    public float[] intrinsics() { return new float[]{mFx, mFy, mCx, mCy}; }
    public float[] lensRotation() { return mLensRotation.clone(); }
    public float[] lensTranslation() { return mLensTranslation.clone(); }

    private void close() {
        mOpen = false;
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
        }
    }

    private void fail(String message) {
        Log.e(TAG, message);
        for (Listener l : mListeners) l.onError(message);
        synchronized (this) {
            mListeners.clear();
            if (mOpen) close();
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
            
            mReader = ImageReader.newInstance(size.getWidth(), size.getHeight(), ImageFormat.YUV_420_888, 3);
            mReader.setOnImageAvailableListener(this::onImage, mHandler);
            mgr.openCamera(id, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice device) {
                    mCamera = device;
                    if (!mOpen) {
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
                    if (mCamera == null || !mOpen) return;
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
            if (image == null || !mOpen) return;
            long ts = image.getTimestamp();
            long monotonicNs = mTimestampIsBoottime
                    ? ts - (SystemClock.elapsedRealtimeNanos() - System.nanoTime())
                    : ts;
            for (Listener l : mListeners) {
                try {
                    l.onFrame(image, monotonicNs, this);
                } catch (Exception e) {
                    Log.w(TAG, "listener failed on a frame", e);
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "frame dropped", e);
        } finally {
            if (image != null) image.close();
        }
    }

    /** A plane's bytes, as laid out (row stride and pixel stride kept). */
    public static byte[] bytes(ByteBuffer b) {
        ByteBuffer d = b.duplicate();
        d.rewind();
        byte[] out = new byte[d.remaining()];
        d.get(out);
        return out;
    }

    /**
     * The camera's pose in the world for a head pose [qx, qy, qz, qw, px, py, pz]: the same
     * layout, GL camera axes (+X right, +Y up, -Z forward) like ARCore's.
     *
     * world_cam = world_head * lens, where the lens pose (Camera2 LENS_POSE_*) is the camera
     * in the headset's frame with the camera's optical axes (+X right, +Y down, +Z forward);
     * a 180° turn about X takes those to GL axes.
     */
    public float[] cameraPose(float[] head) {
        float[] qh = {head[0], head[1], head[2], head[3]};
        float[] q = mul(mul(qh, mLensRotation), new float[]{1, 0, 0, 0});
        float[] t = rotate(qh, mLensTranslation);
        return new float[]{q[0], q[1], q[2], q[3], head[4] + t[0], head[5] + t[1], head[6] + t[2]};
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
}
