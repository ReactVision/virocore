//
//  ARSessionRecorder.java
//  ViroCore
//
//  Records an AR session to local storage: video.mp4 (H.264, muxed from the
//  raw YUV camera images ARCore hands native per frame) + session.jsonl
//  (header/imu/pose records). See
//  ViroWorkspace/plans/viro-ar-recording-playback-plan.md §2 for the format.
//
//  Owned by ARScene, which creates one per recording and forwards native's
//  per-frame obtainFrameBuffer()/onRecordingFrame() calls here (see
//  ARScene.startRecording()). All of MediaCodec/MediaMuxer/SensorManager/file
//  I/O live here rather than in native — there is no NDK media pipeline for
//  this feature; the C++ side (VROARSessionARCore::recordFrameForRecording)
//  only copies a YUV image + pose + intrinsics out of the ARCore frame into a
//  buffer from this class's pool. Encoding runs on this class's recorder
//  thread, so the render thread never waits for it.
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.
//
package com.viro.core.internal;

import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraManager;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import com.viro.core.ARScene;

import java.io.File;
import java.io.FileOutputStream;
import java.io.FileWriter;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Locale;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

public class ARSessionRecorder {

    private static final String TAG = "Viro";
    // How long stop() waits for the encoder to take the end of the stream and hand back its last frames.
    private static final long END_OF_STREAM_TIMEOUT_NS = 2_000_000_000L;
    // Depth frames waiting to be encoded and written; past this, new ones are dropped rather
    // than letting a slow disk grow the queue (each holds a depth map and its confidence).
    private static final int MAX_PENDING_DEPTH_FRAMES = 12;
    // How long stop() waits for queued depth frames to reach the disk.
    private static final long DEPTH_DRAIN_TIMEOUT_S = 30;
    // Video bitrate when start() is given 0.
    private static final int DEFAULT_BITRATE = 11_000_000;
    // Frame buffers in flight between the camera thread and the recorder thread. When all
    // are taken the camera's next frame is dropped, never waited for.
    private static final int FRAME_POOL_SIZE = 3;
    // How long the recorder thread waits for an encoder input buffer before dropping a frame.
    private static final long INPUT_BUFFER_WAIT_US = 30_000;
    // How long stop() waits for the recorder thread to encode what is queued and finish video.mp4.
    private static final long RECORDER_STOP_TIMEOUT_MS = 10_000;

    // Frame buffer layout; described field by field in VROARSessionARCore::recordFrameForRecording.
    private static final int META_BYTES = 256;
    private static final int META_INTS = 0;
    private static final int META_TIMESTAMP = 64;
    private static final int META_DEPTH_TIMESTAMP = 72;
    private static final int META_POSE = 80;
    private static final int META_GEO = 128;
    private static final int META_CONDITIONS = 184;
    // arcore::TrackingFailureReason, as session.jsonl spells it (index = native value).
    private static final String[] TRACKING_REASONS = {
        null, "bad_state", "insufficient_light", "excessive_motion", "insufficient_features"
    };

    public interface ErrorListener {
        /** Invoked off the calling thread if the encoder/sidecar fails mid-recording. */
        void onRecordingError(String message);
    }

    private final Context mContext;
    private final ErrorListener mErrorListener;

    private String mOutputDir;
    private FileWriter mSidecar;
    private boolean mWroteHeader;
    private final Object mSidecarLock = new Object();
    private long mFirstTimestampNs = -1;
    private long mLastTimestampNs = -1;
    // `pose` lines written, and those of them carrying a `gps` object.
    private int mPoseCount;
    private int mGpsFixCount;
    // The first failure reportError() saw; the recording's result is a failure when set.
    private volatile String mFirstError;
    // Set once stop() begins: its errors go into the result, not to the listener, which
    // would mark a session that has stopped recording as failed.
    private volatile boolean mStopping;

    // Raw IMU (SensorManager.TYPE_ACCELEROMETER/TYPE_GYROSCOPE — NOT the fused
    // rotation-vector sensor VRTARSceneNavigator uses elsewhere for heading).
    private SensorManager mSensorManager;
    private SensorEventListener mSensorListener;
    private final float[] mLastGyro = new float[3];
    private boolean mHaveGyro = false;
    // TYPE_GRAVITY is Android's own fused gravity estimate — the direct
    // analogue of iOS's CMDeviceMotion.gravity — used only for the `pose`
    // line's ground-truth reference, independent of the raw accel/gyro tap.
    private final float[] mLastGravity = new float[3];

    // Video: MediaCodec in buffer mode (not Surface mode) fed directly with
    // I420 packed from ARCore's YUV_420_888 planes, muxed via MediaMuxer.
    // There's no existing MediaCodec/MediaMuxer usage elsewhere in this
    // codebase to mirror — ViroMediaRecorder's screen-capture feature uses
    // android.media.MediaRecorder with a Surface input instead, which isn't
    // applicable here since we start from raw CPU-side YUV bytes, not a GL
    // render target.
    private MediaCodec mEncoder;
    private MediaMuxer mMuxer;
    private int mVideoTrackIndex = -1;
    private boolean mMuxerStarted;
    private int mWidth, mHeight;
    private boolean mWarnedNoInputImage = false;
    // Set when the encoder fails. A phone's session stops sending frames at the first
    // reportError(); a headset's keeps going, and its frames get pose lines without video.
    private boolean mVideoDisabled;
    private final MediaCodec.BufferInfo mBufferInfo = new MediaCodec.BufferInfo();
    private static boolean sNativeCopy = true;

    // Frames go from the camera thread (obtainFrameBuffer(), onRecordingFrame()) to
    // mRecorderThread, which owns the encoder, the muxer and every pose line.
    private static final class Frame {
        ByteBuffer buffer;
        byte[] depth;
        byte[] depthConfidence;
    }
    private static final Frame END_OF_FRAMES = new Frame();
    private static final Frame PREPARE_ENCODER = new Frame();
    private final ArrayBlockingQueue<Frame> mFreeFrames = new ArrayBlockingQueue<>(FRAME_POOL_SIZE);
    private final ArrayBlockingQueue<Frame> mQueuedFrames = new ArrayBlockingQueue<>(FRAME_POOL_SIZE + 2);
    // The image size prepareEncoder() was given, read by the recorder thread.
    private volatile int mPreparedWidth, mPreparedHeight;
    // False from prepareEncoder() until the encoder is built: frames are not taken meanwhile.
    private volatile boolean mEncoderReady = true;
    private boolean mCodecDecided;
    private int mFramesCreated;
    private Frame mObtainedFrame;
    private volatile boolean mAccepting;
    private Thread mRecorderThread;
    private final AtomicInteger mFramesDroppedBusy = new AtomicInteger();
    private int mFramesDroppedEncoder;
    private int mFramesEncoded;
    private long mRecorderNanos;
    private int mFramesProcessed;
    // Recorder-thread copies of a frame's metadata.
    private final float[] mPose = new float[11];
    private final double[] mGeo = new double[7];
    private final double[] mConditions = new double[5];
    // A GPS fix whose frame never reached the encoder, carried to the next pose line.
    private final double[] mCarriedGeo = new double[7];
    private boolean mHaveCarriedGeo;
    // Capture settings for this recording, written into the header. mHevc is decided
    // from the first frame's size: HEVC asked for and an encoder that takes that size.
    private boolean mHevcRequested;
    private boolean mHevc;
    private int mBitrate = DEFAULT_BITRATE;
    private boolean mTorch;

    // Depth: PNG encoding and file writes happen on mDepthExecutor. mDepthActive is set
    // once from native before the first frame; the rest is touched by the recorder
    // thread and the executor.
    private volatile boolean mDepthActive = false;
    private volatile ExecutorService mDepthExecutor;
    private final AtomicInteger mPendingDepthFrames = new AtomicInteger();
    private int mNextDepthIndex = 0;
    // Depth frames whose PNGs were written and line buffered, and the PNGs' size.
    private final AtomicInteger mDepthFramesWritten = new AtomicInteger();
    private final AtomicLong mDepthBytesWritten = new AtomicLong();

    public ARSessionRecorder(Context context, ErrorListener errorListener) {
        mContext = context;
        mErrorListener = errorListener;
    }

    public synchronized void start(String outputDir) throws IOException {
        start(outputDir, false, 0, false);
    }

    /**
     * @param hevc    Encode video.mp4 as HEVC where the device has an encoder for the camera's
     *                size; H.264 otherwise.
     * @param bitrate Video bitrate in bits per second; 0 for the default (11 Mbps).
     * @param torch   Whether the session turned the torch on for this recording; only written
     *                into the header.
     */
    public synchronized void start(String outputDir, boolean hevc, int bitrate, boolean torch) throws IOException {
        mHevcRequested = hevc;
        mHevc = false;
        mBitrate = bitrate > 0 ? bitrate : DEFAULT_BITRATE;
        mTorch = torch;
        File dir = new File(outputDir);
        if (!dir.exists() && !dir.mkdirs()) {
            throw new IOException("Could not create output directory: " + outputDir);
        }
        mOutputDir = outputDir;
        mWroteHeader = false;
        mFirstTimestampNs = -1;
        mLastTimestampNs = -1;
        mPoseCount = 0;
        mGpsFixCount = 0;
        mFirstError = null;
        mStopping = false;
        mHaveGyro = false;
        mDepthActive = false;
        mNextDepthIndex = 0;
        mDepthFramesWritten.set(0);
        mDepthBytesWritten.set(0);

        mSidecar = new FileWriter(new File(dir, "session.jsonl"), false);

        mSensorManager = (SensorManager) mContext.getSystemService(Context.SENSOR_SERVICE);
        if (mSensorManager == null) {
            closeSidecarQuietly();
            throw new IOException("SensorManager unavailable");
        }
        Sensor accel = mSensorManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
        Sensor gyro = mSensorManager.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
        Sensor gravity = mSensorManager.getDefaultSensor(Sensor.TYPE_GRAVITY);
        if (accel == null || gyro == null) {
            closeSidecarQuietly();
            throw new IOException("Raw accelerometer/gyroscope not available on this device");
        }

        mSensorListener = new SensorEventListener() {
            @Override
            public void onSensorChanged(SensorEvent event) {
                if (event.sensor.getType() == Sensor.TYPE_GYROSCOPE) {
                    System.arraycopy(event.values, 0, mLastGyro, 0, 3);
                    mHaveGyro = true;
                } else if (event.sensor.getType() == Sensor.TYPE_GRAVITY) {
                    System.arraycopy(event.values, 0, mLastGravity, 0, 3);
                } else if (event.sensor.getType() == Sensor.TYPE_ACCELEROMETER) {
                    if (!mHaveGyro) {
                        return; // wait for a first gyro sample, same "zip-latest" pairing as iOS
                    }
                    // event.timestamp is nanoseconds since boot (SystemClock.elapsedRealtimeNanos
                    // timebase) — the same clock family ARCore's frame timestamps use, so no
                    // cross-conversion is needed to align this with the `pose`/video timeline.
                    writeImuLine(event.timestamp, event.values[0], event.values[1], event.values[2],
                                 mLastGyro[0], mLastGyro[1], mLastGyro[2]);
                }
            }

            @Override
            public void onAccuracyChanged(Sensor sensor, int accuracy) {}
        };
        Handler handler = new Handler(Looper.getMainLooper());
        mSensorManager.registerListener(mSensorListener, accel, SensorManager.SENSOR_DELAY_GAME, handler);
        mSensorManager.registerListener(mSensorListener, gyro, SensorManager.SENSOR_DELAY_GAME, handler);
        if (gravity != null) {
            mSensorManager.registerListener(mSensorListener, gravity, SensorManager.SENSOR_DELAY_UI, handler);
        }

        // video.mp4 itself (MediaCodec/MediaMuxer) is created lazily by the recorder
        // thread on the first frame, once we know the real image size.
        mMuxerStarted = false;
        mVideoTrackIndex = -1;
        mCodecDecided = false;
        mEncoderReady = true;
        mVideoDisabled = false;
        mHaveCarriedGeo = false;
        mFramesDroppedBusy.set(0);
        mFramesDroppedEncoder = 0;
        mFramesEncoded = 0;
        mRecorderNanos = 0;
        mFramesProcessed = 0;
        mObtainedFrame = null;
        mQueuedFrames.clear();
        mRecorderThread = new Thread(this::runRecorder, "ViroSessionRecorder");
        mRecorderThread.start();
        mAccepting = true;
    }

    /**
     * Called from native once the recording has started, before the first frame: whether
     * this recording carries depth. The header's `depth` field says so, so it is only
     * true when depth can really be written (ARCore measuring it, and depth/ creatable).
     */
    public synchronized void setDepthActive(boolean active) {
        if (active && mOutputDir != null) {
            File depthDir = new File(mOutputDir, "depth");
            active = depthDir.isDirectory() || depthDir.mkdirs();
            if (!active) {
                Log.w(TAG, "ARSessionRecorder: could not create " + depthDir + ", recording without depth");
            }
        }
        mDepthActive = active;
        if (active && mDepthExecutor == null) {
            mDepthExecutor = Executors.newSingleThreadExecutor();
        }
    }

    /**
     * Stops recording and blocks until video.mp4, session.jsonl and any depth files are
     * complete, then returns what was written.
     */
    public synchronized ARScene.RecordingResult stop() {
        mAccepting = false;
        mStopping = true;
        if (mSensorManager != null && mSensorListener != null) {
            mSensorManager.unregisterListener(mSensorListener);
        }
        mSensorManager = null;
        mSensorListener = null;

        // The recorder thread encodes what is queued, then finishes video.mp4 (finishVideo()).
        Thread recorder = mRecorderThread;
        mRecorderThread = null;
        if (recorder != null) {
            mQueuedFrames.offer(END_OF_FRAMES);
            try {
                recorder.join(RECORDER_STOP_TIMEOUT_MS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            if (recorder.isAlive()) {
                recorder.interrupt();
                reportError("the recorder did not finish within " + RECORDER_STOP_TIMEOUT_MS
                        + " ms; video.mp4 may be incomplete");
            }
        }
        Log.i(TAG, String.format(Locale.US,
                "ARSessionRecorder: %d poses, %d frames dropped (recorder busy), %d (encoder busy), %.1f ms a frame on the recorder thread",
                mPoseCount, mFramesDroppedBusy.get(), mFramesDroppedEncoder,
                mFramesProcessed > 0 ? mRecorderNanos / 1e6 / mFramesProcessed : 0.0));
        drainDepthWrites();
        flushBufferedLinesSorted();
        mFreeFrames.clear();
        mFramesCreated = 0;
        return buildResult();
    }

    // Recorder thread, after the last frame. The reportError() calls matter: a failure
    // here would otherwise leave getRecordingStatus() reporting success on a broken mp4.
    private void finishVideo() {
        if (mEncoder != null && mFramesEncoded == 0) {
            releaseVideo(true); // no frame ever reached the encoder: leave no empty video.mp4
            return;
        }
        if (mEncoder != null) {
            try {
                drainEncoder(true); // flush any buffered frames before finalizing the mp4
                mEncoder.stop();
            } catch (Exception e) {
                Log.w(TAG, "ARSessionRecorder: encoder.stop() failed", e);
                reportError("encoder.stop() failed: " + e.getMessage());
            }
            mEncoder.release();
            mEncoder = null;
        }
        if (mMuxer != null) {
            try {
                if (mMuxerStarted) {
                    mMuxer.stop();
                }
            } catch (Exception e) {
                Log.w(TAG, "ARSessionRecorder: muxer.stop() failed", e);
                reportError("muxer.stop() failed: " + e.getMessage());
            }
            mMuxer.release();
            mMuxer = null;
        }
        mMuxerStarted = false;
    }

    // Releases an encoder and muxer that have written nothing, and with deleteFile their video.mp4.
    private void releaseVideo(boolean deleteFile) {
        if (mEncoder != null) {
            try {
                mEncoder.stop();
            } catch (Exception e) {
                // Released below either way.
            }
            mEncoder.release();
            mEncoder = null;
        }
        if (mMuxer != null) {
            mMuxer.release();
            mMuxer = null;
        }
        mMuxerStarted = false;
        mVideoTrackIndex = -1;
        if (deleteFile && mOutputDir != null) {
            new File(mOutputDir, "video.mp4").delete();
        }
    }

    private ARScene.RecordingResult buildResult() {
        long bytes = mDepthBytesWritten.get();
        if (mOutputDir != null) {
            bytes += new File(mOutputDir, "video.mp4").length() + new File(mOutputDir, "session.jsonl").length();
        }
        double durationSec = mFirstTimestampNs >= 0 && mLastTimestampNs >= mFirstTimestampNs
                ? (mLastTimestampNs - mFirstTimestampNs) / 1e9 : 0;
        String error = mFirstError;
        if (error == null && mPoseCount == 0) {
            error = "No frames were recorded";
        }
        return new ARScene.RecordingResult(error == null, error, durationSec, mPoseCount,
                mDepthFramesWritten.get(), mGpsFixCount, bytes);
    }

    // Every depth line must be buffered before the sorted flush, so wait for the queue.
    private void drainDepthWrites() {
        ExecutorService executor = mDepthExecutor;
        mDepthExecutor = null;
        mDepthActive = false;
        if (executor == null) {
            return;
        }
        executor.shutdown();
        try {
            if (!executor.awaitTermination(DEPTH_DRAIN_TIMEOUT_S, TimeUnit.SECONDS)) {
                executor.shutdownNow();
                reportError("depth frames were still being written after "
                        + DEPTH_DRAIN_TIMEOUT_S + " s, the recording's depth is incomplete");
            }
        } catch (InterruptedException e) {
            executor.shutdownNow();
            Thread.currentThread().interrupt();
        }
    }

    private void closeSidecarQuietly() {
        synchronized (mSidecarLock) {
            if (mSidecar != null) {
                try {
                    mSidecar.close();
                } catch (IOException e) {
                    Log.w(TAG, "ARSessionRecorder: failed to close session.jsonl", e);
                }
                mSidecar = null;
            }
        }
    }

    private void reportError(String message) {
        Log.e(TAG, "ARSessionRecorder: " + message);
        if (mFirstError == null) {
            mFirstError = message;
        }
        if (mErrorListener != null && !mStopping) {
            mErrorListener.onRecordingError(message);
        }
    }

    /**
     * Builds the encoder for width x height on the recorder thread now, and takes no frame
     * until it is built. Building it takes about 150 ms the first time in a process (measured
     * on a Pixel 6 Pro), five camera frames: built on the first frame, the frames behind it
     * found every buffer taken and were dropped, leaving a gap near the start of the video.
     * Now the recording starts that much later instead. Ignored when either size is 0; the
     * first frame then builds it.
     */
    public void prepareEncoder(int width, int height) {
        if (!mAccepting || width <= 0 || height <= 0) {
            return;
        }
        mPreparedWidth = width;
        mPreparedHeight = height;
        mEncoderReady = false;
        if (!mQueuedFrames.offer(PREPARE_ENCODER)) {
            mEncoderReady = true;
        }
    }

    /**
     * Called on the camera thread (native's VROARSessionARCore::recordFrameForRecording,
     * via ARScene, or {@link #recordImage}) for each frame: a direct buffer with room for
     * the metadata block and imageBytes of planes, or null while the recorder thread still
     * holds every buffer, in which case the caller drops the frame. Never blocks. The
     * caller fills it (see META_*) and hands it back to {@link #onRecordingFrame}.
     */
    public ByteBuffer obtainFrameBuffer(int imageBytes) {
        if (!mAccepting || !mEncoderReady || imageBytes <= 0) {
            return null;
        }
        Frame frame = mFreeFrames.poll();
        if (frame == null) {
            if (mFramesCreated >= FRAME_POOL_SIZE) {
                mFramesDroppedBusy.incrementAndGet();
                return null;
            }
            frame = new Frame();
            mFramesCreated++;
        }
        int capacity = META_BYTES + imageBytes;
        if (frame.buffer == null || frame.buffer.capacity() < capacity) {
            frame.buffer = ByteBuffer.allocateDirect(capacity).order(ByteOrder.nativeOrder());
        }
        if (mObtainedFrame != null) {
            mFreeFrames.offer(mObtainedFrame); // obtained and never handed back
        }
        mObtainedFrame = frame;
        return frame.buffer;
    }

    /**
     * Queues the buffer from {@link #obtainFrameBuffer} for the recorder thread. depth and
     * depthConfidence are null unless this frame carries a new depth image: depth is
     * tightly packed little-endian 16-bit millimetres, depthConfidence tightly packed 8-bit,
     * both of the depth map's size (the metadata's depthWidth x depthHeight). The depth
     * image can be older than this frame, hence its own timestamp.
     */
    public void onRecordingFrame(ByteBuffer buffer, byte[] depth, byte[] depthConfidence) {
        Frame frame = mObtainedFrame;
        if (frame == null || frame.buffer != buffer) {
            return;
        }
        mObtainedFrame = null;
        if (!mAccepting) {
            mFreeFrames.offer(frame);
            return;
        }
        frame.depth = depth;
        frame.depthConfidence = depthConfidence;
        mQueuedFrames.offer(frame);
    }

    /**
     * Records a camera image taken outside ARCore (a headset's passthrough camera) at
     * timestampNs. pose = [qx,qy,qz,qw, px,py,pz, fx,fy,cx,cy]. Copies the planes, so
     * the image can be closed when this returns.
     */
    public void recordImage(Image image, long timestampNs, float[] pose) {
        Image.Plane[] planes = image.getPlanes();
        ByteBuffer y = planes[0].getBuffer(), u = planes[1].getBuffer(), v = planes[2].getBuffer();
        ByteBuffer buffer = obtainFrameBuffer(y.remaining() + u.remaining() + v.remaining());
        if (buffer == null) {
            return;
        }
        int yOffset = META_BYTES;
        int uOffset = yOffset + y.remaining();
        int vOffset = uOffset + u.remaining();
        ByteBuffer dst = buffer.duplicate();
        dst.position(yOffset);
        dst.put(y.duplicate());
        dst.put(u.duplicate());
        dst.put(v.duplicate());
        int[] ints = {image.getWidth(), image.getHeight(), yOffset, planes[0].getRowStride(),
                uOffset, planes[1].getRowStride(), planes[1].getPixelStride(),
                vOffset, planes[2].getRowStride(), planes[2].getPixelStride(), 0, 0, 0};
        for (int i = 0; i < ints.length; i++) {
            buffer.putInt(META_INTS + i * 4, ints[i]);
        }
        buffer.putLong(META_TIMESTAMP, timestampNs);
        buffer.putLong(META_DEPTH_TIMESTAMP, 0);
        for (int i = 0; i < 11; i++) {
            buffer.putFloat(META_POSE + i * 4, pose[i]);
        }
        buffer.putDouble(META_GEO, 0); // no GPS fix
        onRecordingFrame(buffer, null, null);
    }

    private void prepareEncoderNow(int width, int height) {
        try {
            if (mEncoder == null && !mVideoDisabled) {
                decideCodec(width, height);
                initEncoder(width, height);
            }
        } catch (Exception e) {
            // The first frame tries again, and reports the failure if it fails too.
            Log.w(TAG, "ARSessionRecorder: could not prepare the encoder", e);
        } finally {
            mEncoderReady = true;
        }
    }

    private void runRecorder() {
        try {
            while (true) {
                Frame frame = mQueuedFrames.take();
                if (frame == END_OF_FRAMES) {
                    break;
                }
                if (frame == PREPARE_ENCODER) {
                    prepareEncoderNow(mPreparedWidth, mPreparedHeight);
                    continue;
                }
                long start = System.nanoTime();
                try {
                    processFrame(frame);
                } catch (RuntimeException e) {
                    Log.w(TAG, "ARSessionRecorder: frame not recorded", e);
                    reportError("frame not recorded: " + e.getMessage());
                } finally {
                    frame.depth = null;
                    frame.depthConfidence = null;
                    mFreeFrames.offer(frame);
                }
                mRecorderNanos += System.nanoTime() - start;
                mFramesProcessed++;
            }
        } catch (InterruptedException e) {
            // stop() gave up waiting and no longer expects video.mp4 to be finished; still free
            // the encoder, since a device runs only a few at once.
            releaseVideo(false);
            return;
        }
        finishVideo();
    }

    private void disableVideo(Exception e) {
        mVideoDisabled = true;
        Log.w(TAG, "ARSessionRecorder: video encode failed", e);
        reportError("video encode failed: " + e.getMessage());
    }

    private void ensureEncoder(int width, int height) throws IOException {
        if (mEncoder != null && (width != mWidth || height != mHeight)) {
            if (mFramesEncoded > 0) {
                throw new IOException("camera image size changed from " + mWidth + "x" + mHeight
                        + " to " + width + "x" + height);
            }
            // Prepared for another size and nothing encoded yet: start again at this one.
            releaseVideo(true);
        }
        if (mEncoder == null) {
            decideCodec(width, height);
            initEncoder(width, height);
        }
    }

    // Recorder thread. A pose line is written only for a frame the encoder took (or once
    // video has failed), since readers pair poses with video frames by position, as on
    // iOS; the video's pts is the pose's t minus the first encoded frame's t.
    private void processFrame(Frame frame) {
        ByteBuffer b = frame.buffer;
        int width = b.getInt(META_INTS), height = b.getInt(META_INTS + 4);
        int yOffset = b.getInt(META_INTS + 8), yStride = b.getInt(META_INTS + 12);
        int uOffset = b.getInt(META_INTS + 16), uStride = b.getInt(META_INTS + 20);
        int uPixelStride = b.getInt(META_INTS + 24);
        int vOffset = b.getInt(META_INTS + 28), vStride = b.getInt(META_INTS + 32);
        int vPixelStride = b.getInt(META_INTS + 36);
        int depthWidth = b.getInt(META_INTS + 40), depthHeight = b.getInt(META_INTS + 44);
        boolean hasConditions = b.getInt(META_INTS + 48) != 0;
        long timestampNs = b.getLong(META_TIMESTAMP);
        long depthTimestampNs = b.getLong(META_DEPTH_TIMESTAMP);
        for (int i = 0; i < mPose.length; i++) {
            mPose[i] = b.getFloat(META_POSE + i * 4);
        }
        for (int i = 0; i < mGeo.length; i++) {
            mGeo[i] = b.getDouble(META_GEO + i * 8);
        }
        for (int i = 0; i < mConditions.length; i++) {
            mConditions[i] = b.getDouble(META_CONDITIONS + i * 8);
        }

        // The encoder is built before the header is written, so the header names the codec
        // the video really has (HEVC falls back to H.264 when its encoder will not start).
        if (!mVideoDisabled) {
            try {
                ensureEncoder(width, height);
            } catch (Exception e) {
                disableVideo(e);
            }
        }
        writeHeaderIfNeeded(width, height, mPose[7], mPose[8], mPose[9], mPose[10]);
        if (mDepthActive && frame.depth != null && frame.depthConfidence != null) {
            enqueueDepthFrame(frame.depth, frame.depthConfidence, depthWidth, depthHeight, depthTimestampNs,
                              width, height, mPose[7], mPose[8], mPose[9], mPose[10]);
        }

        boolean encoded = false;
        if (!mVideoDisabled) {
            long ptsNs = mFirstTimestampNs < 0 ? 0 : timestampNs - mFirstTimestampNs;
            try {
                encoded = encodeFrame(b, width, height, yOffset, yStride, uOffset, uStride, uPixelStride,
                                      vOffset, vStride, vPixelStride, ptsNs);
            } catch (Exception e) {
                disableVideo(e);
            }
        }

        if (!encoded && !mVideoDisabled) {
            mFramesDroppedEncoder++;
            if (mGeo[0] != 0) {
                System.arraycopy(mGeo, 0, mCarriedGeo, 0, mGeo.length);
                mHaveCarriedGeo = true;
            }
            return;
        }
        if (mGeo[0] == 0 && mHaveCarriedGeo) {
            System.arraycopy(mCarriedGeo, 0, mGeo, 0, mGeo.length);
        }
        mHaveCarriedGeo = false;
        if (mFirstTimestampNs < 0) {
            mFirstTimestampNs = timestampNs;
        }
        mLastTimestampNs = timestampNs;
        writePoseLine(timestampNs, mPose, mGeo, hasConditions ? mConditions : null);
    }

    private volatile String mHeaderExtra = "";

    /**
     * Extra header fields, as a JSON fragment without braces ("\"a\":1,\"b\":2"), for sources
     * that know more about their camera than ARCore does (the Quest passthrough camera's lens
     * pose). Takes effect if called before the first frame.
     */
    public void setHeaderExtra(String jsonFields) {
        mHeaderExtra = jsonFields == null ? "" : jsonFields;
    }

    private void writeHeaderIfNeeded(int width, int height, float fx, float fy, float cx, float cy) {
        if (mWroteHeader) {
            return;
        }
        mWroteHeader = true;
        decideCodec(width, height);
        // Extrinsics default to identity — a safe fallback;
        // ARCore does not expose a per-device IMU/camera calibration to do
        // better here (matches the iOS recorder's same default). ARCore has no
        // exposure control and no high-resolution stills, so max_exposure is null
        // and stills false.
        String line = String.format(Locale.US,
            "{\"type\":\"header\",\"intrinsics\":{\"fx\":%.4f,\"fy\":%.4f,\"cx\":%.4f,\"cy\":%.4f,\"width\":%d,\"height\":%d}," +
            "\"extrinsics\":{\"q_imu_cam\":[0,0,0,1],\"p_imu_cam\":[0,0,0],\"time_offset\":0.0},\"depth\":%b," +
            "\"capture\":{\"codec\":\"%s\",\"bitrate\":%d,\"max_exposure\":null,\"torch\":%b,\"stills\":false}%s}",
            fx, fy, cx, cy, width, height, mDepthActive, mHevc ? "hevc" : "h264", mBitrate, mTorch,
            mHeaderExtra.isEmpty() ? "" : "," + mHeaderExtra);
        // Written immediately, not buffered — the header must be the sidecar's
        // first line, which it always is as long as it's flushed before any
        // buffered imu/pose line (guaranteed: header is only ever written by
        // the recorder thread's first frame, before its writePoseLine(), and
        // before flushBufferedLinesSorted() ever runs).
        synchronized (mSidecarLock) {
            if (mSidecar == null) {
                return;
            }
            try {
                mSidecar.write(line);
                mSidecar.write("\n");
                mSidecar.flush();
            } catch (IOException e) {
                reportError("session.jsonl write failed: " + e.getMessage());
            }
        }
    }

    private void decideCodec(int width, int height) {
        if (mCodecDecided) {
            return;
        }
        mCodecDecided = true;
        mHevc = mHevcRequested && hasHevcEncoder(width, height);
        if (mHevcRequested && !mHevc) {
            Log.i(TAG, "ARSessionRecorder: no HEVC encoder for " + width + "x" + height + ", recording H.264");
        }
    }

    private static boolean hasHevcEncoder(int width, int height) {
        try {
            MediaFormat format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_HEVC, width, height);
            return new android.media.MediaCodecList(android.media.MediaCodecList.REGULAR_CODECS)
                    .findEncoderForFormat(format) != null;
        } catch (Exception e) {
            return false;
        }
    }

    private void writePoseLine(long timestampNs, float[] pose, double[] geo, double[] conditions) {
        StringBuilder sb = new StringBuilder(192);
        sb.append(String.format(Locale.US,
            "{\"type\":\"pose\",\"t\":%d,\"orientation\":[%.6f,%.6f,%.6f,%.6f]," +
            "\"position\":[%.6f,%.6f,%.6f],\"gravity\":[%.6f,%.6f,%.6f]",
            timestampNs, pose[0], pose[1], pose[2], pose[3], pose[4], pose[5], pose[6],
            mLastGravity[0], mLastGravity[1], mLastGravity[2]));
        // geo[0] (hasGps) gates the whole field. A position without a valid
        // heading is still written, with the heading fields null.
        boolean hasGps = false;
        if (geo != null && geo.length >= 7 && geo[0] != 0
                && isFinite(geo[1]) && isFinite(geo[2]) && isFinite(geo[3])) {
            String hAcc = isFinite(geo[4]) && geo[4] >= 0 ? String.format(Locale.US, "%.3f", geo[4]) : "null";
            boolean headingOk = isFinite(geo[5]) && geo[5] >= 0 && geo[5] < 360
                    && isFinite(geo[6]) && geo[6] >= 0;
            String heading = headingOk ? String.format(Locale.US, "%.3f", geo[5]) : "null";
            String headingAcc = headingOk ? String.format(Locale.US, "%.3f", geo[6]) : "null";
            sb.append(String.format(Locale.US,
                ",\"gps\":{\"lat\":%.8f,\"lon\":%.8f,\"alt\":%.3f," +
                "\"h_accuracy\":%s,\"heading\":%s,\"heading_accuracy\":%s}",
                geo[1], geo[2], geo[3], hAcc, heading, headingAcc));
            hasGps = true;
        }
        // conditions = [exposure s, ISO, pixel intensity, tracking (0 normal, 1 limited,
        // 2 not available), arcore::TrackingFailureReason]; what ViroScan needs to judge
        // low light and motion blur. A field is left out when native had no value.
        if (conditions != null && conditions.length >= 5) {
            if (isFinite(conditions[0]) && conditions[0] > 0) {
                String iso = isFinite(conditions[1]) && conditions[1] > 0
                        ? String.format(Locale.US, "%.1f", conditions[1]) : "null";
                sb.append(String.format(Locale.US, ",\"exposure\":{\"duration\":%.6f,\"iso\":%s,\"offset\":null}",
                        conditions[0], iso));
            }
            if (isFinite(conditions[2]) && conditions[2] > 0) {
                sb.append(String.format(Locale.US, ",\"light\":{\"intensity\":%.4f,\"unit\":\"pixel\"}",
                        conditions[2]));
            }
            int state = (int) conditions[3];
            int reason = (int) conditions[4];
            String reasonName = state != 0 && reason > 0 && reason < TRACKING_REASONS.length
                    ? TRACKING_REASONS[reason] : null;
            sb.append(",\"tracking\":\"").append(state == 0 ? "normal" : state == 1 ? "limited" : "not_available")
              .append("\",\"tracking_reason\":")
              .append(reasonName != null ? "\"" + reasonName + "\"" : "null");
        }
        sb.append("}");
        if (bufferLine(timestampNs, sb.toString())) {
            mPoseCount++;
            if (hasGps) {
                mGpsFixCount++;
            }
        }
    }

    // Intrinsics are the camera image's; the depth map is a different size, so each axis is
    // scaled by its own ratio. Encoding and writing happen off this thread; the depth line goes
    // through the same sorted buffer as pose, and only once both PNGs are on disk.
    private void enqueueDepthFrame(final byte[] depth, final byte[] confidence,
                                   final int depthWidth, final int depthHeight,
                                   final long depthTimestampNs, int imageWidth, int imageHeight,
                                   float fx, float fy, float cx, float cy) {
        ExecutorService executor = mDepthExecutor;
        if (executor == null || depthWidth <= 0 || depthHeight <= 0 || imageWidth <= 0 || imageHeight <= 0) {
            return;
        }
        if (mPendingDepthFrames.get() >= MAX_PENDING_DEPTH_FRAMES) {
            Log.w(TAG, "ARSessionRecorder: depth writes are behind, dropping a depth frame");
            return;
        }
        final float sx = (float) depthWidth / imageWidth;
        final float sy = (float) depthHeight / imageHeight;
        final float dfx = fx * sx, dfy = fy * sy, dcx = cx * sx, dcy = cy * sy;
        final String depthName = String.format(Locale.US, "depth/%06d.png", mNextDepthIndex);
        final String confidenceName = String.format(Locale.US, "depth/%06d_c.png", mNextDepthIndex);
        mNextDepthIndex++;
        final String outputDir = mOutputDir;

        mPendingDepthFrames.incrementAndGet();
        executor.execute(new Runnable() {
            @Override
            public void run() {
                long pngBytes;
                try {
                    byte[] depthPng = PngGrayEncoder.encodeGray16(depth, depthWidth, depthHeight, true);
                    byte[] confidencePng = PngGrayEncoder.encodeGray8(confidence, depthWidth, depthHeight);
                    writeFile(new File(outputDir, depthName), depthPng);
                    writeFile(new File(outputDir, confidenceName), confidencePng);
                    pngBytes = depthPng.length + confidencePng.length;
                } catch (Exception e) {
                    Log.w(TAG, "ARSessionRecorder: depth frame " + depthName + " not written", e);
                    new File(outputDir, depthName).delete();
                    new File(outputDir, confidenceName).delete();
                    return;
                } finally {
                    mPendingDepthFrames.decrementAndGet();
                }
                String line = String.format(Locale.US,
                    "{\"type\":\"depth\",\"t\":%d,\"file\":\"%s\",\"confidence\":\"%s\"," +
                    "\"width\":%d,\"height\":%d,\"scale\":1000," +
                    "\"fx\":%.4f,\"fy\":%.4f,\"cx\":%.4f,\"cy\":%.4f,\"source\":\"arcore\"}",
                    depthTimestampNs, depthName, confidenceName, depthWidth, depthHeight,
                    dfx, dfy, dcx, dcy);
                if (bufferLine(depthTimestampNs, line)) {
                    mDepthFramesWritten.incrementAndGet();
                    mDepthBytesWritten.addAndGet(pngBytes);
                }
            }
        });
    }

    private static void writeFile(File file, byte[] bytes) throws IOException {
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write(bytes);
        }
    }

    private static boolean isFinite(double v) {
        return !Double.isNaN(v) && !Double.isInfinite(v);
    }

    private void writeImuLine(long timestampNs, float ax, float ay, float az,
                               float gx, float gy, float gz) {
        String line = String.format(Locale.US,
            "{\"type\":\"imu\",\"t\":%d,\"accel\":[%.6f,%.6f,%.6f],\"gyro\":[%.6f,%.6f,%.6f]}",
            timestampNs, ax, ay, az, gx, gy, gz);
        bufferLine(timestampNs, line);
    }

    // imu/pose lines are buffered here rather than written straight to
    // mSidecar, then sorted by timestamp and flushed at stop() — see
    // flushBufferedLinesSorted(). Without this, the format's documented
    // "monotonic timestamp_ns order" guarantee breaks: imu arrives on the
    // SensorManager listener (main Looper thread) while pose is written by
    // the recorder thread once its frame is encoded, so pose lines can land
    // in the file later than their own timestamp would place them relative to
    // imu, even though each stream is individually monotonic. Matches the
    // same fix applied to VROARSessionRecorderIOS.
    private final java.util.List<long[]> mBufferedTimestamps = new java.util.ArrayList<>();
    private final java.util.List<String> mBufferedLines = new java.util.ArrayList<>();

    private boolean bufferLine(long timestampNs, String line) {
        synchronized (mSidecarLock) {
            if (mSidecar == null) {
                return false;
            }
            mBufferedTimestamps.add(new long[]{timestampNs, mBufferedLines.size()});
            mBufferedLines.add(line);
            return true;
        }
    }

    private void flushBufferedLinesSorted() {
        synchronized (mSidecarLock) {
            if (mSidecar == null) {
                return;
            }
            // Stable sort by timestamp (ties broken by original insertion
            // index, held in element [1]) so same-timestamp lines keep their
            // original relative order rather than being shuffled arbitrarily.
            java.util.Collections.sort(mBufferedTimestamps, (a, b) -> {
                int cmp = Long.compare(a[0], b[0]);
                return cmp != 0 ? cmp : Long.compare(a[1], b[1]);
            });
            try {
                for (long[] entry : mBufferedTimestamps) {
                    mSidecar.write(mBufferedLines.get((int) entry[1]));
                    mSidecar.write("\n");
                }
                mSidecar.flush();
            } catch (IOException e) {
                reportError("session.jsonl write failed: " + e.getMessage());
            }
            mBufferedTimestamps.clear();
            mBufferedLines.clear();
            // Closed in the same lock, so a late depth line is refused (bufferLine returns
            // false) instead of stored after the flush and never written.
            try {
                mSidecar.close();
            } catch (IOException e) {
                Log.w(TAG, "ARSessionRecorder: failed to close session.jsonl", e);
            }
            mSidecar = null;
        }
    }

    // Recorder thread. False when no encoder input buffer came free in time: the frame is dropped.
    private boolean encodeFrame(ByteBuffer frame, int width, int height,
                                int yOffset, int yStride, int uOffset, int uStride, int uPixelStride,
                                int vOffset, int vStride, int vPixelStride, long presentationTimeNs)
            throws IOException {
        int inputIndex = mEncoder.dequeueInputBuffer(0);
        if (inputIndex < 0) {
            drainEncoder(false);
            inputIndex = mEncoder.dequeueInputBuffer(INPUT_BUFFER_WAIT_US);
        }
        if (inputIndex < 0) {
            return false;
        }
        fillInputBuffer(inputIndex, frame, width, height, yOffset, yStride, uOffset, uStride, uPixelStride,
                        vOffset, vStride, vPixelStride);
        // Nominal 4:2:0 size — a size declaration, not a layout claim.
        int frameBytes = width * height * 3 / 2;
        mEncoder.queueInputBuffer(inputIndex, 0, frameBytes, presentationTimeNs / 1000, 0);
        mFramesEncoded++;
        drainEncoder(false);
        return true;
    }

    // COLOR_FormatYUV420Flexible promises 8-bit 4:2:0, not a byte layout — the real
    // one is device-specific (commonly NV12 semi-planar, padded row stride). So go
    // through getInputImage(), which exposes the encoder's actual planes and strides.
    private void fillInputBuffer(int inputIndex, ByteBuffer frame, int width, int height,
                                 int yOffset, int yStride, int uOffset, int uStride, int uPixelStride,
                                 int vOffset, int vStride, int vPixelStride) {
        Image image = null;
        try {
            image = mEncoder.getInputImage(inputIndex);
        } catch (Exception e) {
            // Same as unsupported Image mode: fall through to the packed path.
            Log.w(TAG, "ARSessionRecorder: getInputImage failed, using packed fallback", e);
        }

        int cw = width / 2, ch = height / 2;
        if (image != null) {
            Image.Plane[] planes = image.getPlanes();
            copyPlane(frame, yOffset, yStride, 1, planes[0], width, height);
            copyPlane(frame, uOffset, uStride, uPixelStride, planes[1], cw, ch);
            copyPlane(frame, vOffset, vStride, vPixelStride, planes[2], cw, ch);
            return;
        }

        if (!mWarnedNoInputImage) {
            mWarnedNoInputImage = true;
            Log.w(TAG, "ARSessionRecorder: encoder has no input Image; falling back to packed "
                    + "I420, chroma may be incorrect on semi-planar encoders");
        }
        // Tightly-packed planar I420, which is right only for genuinely planar encoders.
        ByteBuffer input = mEncoder.getInputBuffer(inputIndex);
        input.clear();
        copyPlane(frame, yOffset, yStride, 1, input, 0, width, 1, width, height);
        copyPlane(frame, uOffset, uStride, uPixelStride, input, width * height, cw, 1, cw, ch);
        copyPlane(frame, vOffset, vStride, vPixelStride, input, width * height + cw * ch, cw, 1, cw, ch);
    }

    private static void copyPlane(ByteBuffer src, int srcOffset, int srcRowStride, int srcPixelStride,
                                  Image.Plane dst, int w, int h) {
        copyPlane(src, srcOffset, srcRowStride, srcPixelStride,
                  dst.getBuffer(), 0, dst.getRowStride(), dst.getPixelStride(), w, h);
    }

    // Both sides carry their own row/pixel stride; neither is assumed packed. Native when it
    // can be: a per-byte loop through ByteBuffer is too slow for 30 fps in a debuggable app.
    static void copyPlane(ByteBuffer src, int srcOffset, int srcRowStride, int srcPixelStride,
                          ByteBuffer dst, int dstOffset, int dstRowStride, int dstPixelStride, int w, int h) {
        if (sNativeCopy) {
            try {
                if (nativeCopyPlane(src, srcOffset, srcRowStride, srcPixelStride,
                                    dst, dstOffset, dstRowStride, dstPixelStride, w, h)) {
                    return;
                }
            } catch (UnsatisfiedLinkError e) {
                sNativeCopy = false;
            }
        }
        for (int row = 0; row < h; row++) {
            int s = srcOffset + row * srcRowStride;
            int d = dstOffset + row * dstRowStride;
            for (int col = 0; col < w; col++) {
                dst.put(d + col * dstPixelStride, src.get(s + col * srcPixelStride));
            }
        }
    }

    private static native boolean nativeCopyPlane(ByteBuffer src, int srcOffset, int srcRowStride,
                                                  int srcPixelStride, ByteBuffer dst, int dstOffset,
                                                  int dstRowStride, int dstPixelStride, int w, int h);

    private void initEncoder(int width, int height) throws IOException {
        mWidth = width;
        mHeight = height;
        String mime = mHevc ? MediaFormat.MIMETYPE_VIDEO_HEVC : MediaFormat.MIMETYPE_VIDEO_AVC;
        try {
            mEncoder = createEncoder(mime, width, height);
        } catch (Exception e) {
            if (!mHevc) {
                throw e;
            }
            Log.w(TAG, "ARSessionRecorder: HEVC encoder failed (" + e.getMessage() + "), recording H.264");
            mHevc = false;
            mEncoder = createEncoder(MediaFormat.MIMETYPE_VIDEO_AVC, width, height);
        }

        try {
            mMuxer = new MediaMuxer(mOutputDir + "/video.mp4", MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
            // Container-level only: players show it upright while the frames stay
            // sensor-native, so they still match session.jsonl's intrinsics. Consumers
            // decoding for tracking must pass ffmpeg -noautorotate.
            mMuxer.setOrientationHint(getSensorOrientationDegrees());
        } catch (IOException | RuntimeException e) {
            // No half-built pair: the next frame builds both again.
            releaseVideo(true);
            throw e;
        }
        mMuxerStarted = false;
        mVideoTrackIndex = -1;
    }

    private MediaCodec createEncoder(String mime, int width, int height) throws IOException {
        MediaFormat format = MediaFormat.createVideoFormat(mime, width, height);
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
        format.setInteger(MediaFormat.KEY_BIT_RATE, mBitrate);
        format.setInteger(MediaFormat.KEY_FRAME_RATE, 30);
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        MediaCodec encoder = MediaCodec.createEncoderByType(mime);
        try {
            encoder.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            encoder.start();
        } catch (RuntimeException e) {
            encoder.release();
            throw e;
        }
        return encoder;
    }

    // Degrees to rotate the sensor image upright on a device held portrait. Read from
    // the rear camera rather than hardcoded; 90 is the fallback and the common value.
    private int getSensorOrientationDegrees() {
        try {
            CameraManager cm = (CameraManager) mContext.getSystemService(Context.CAMERA_SERVICE);
            if (cm != null) {
                for (String id : cm.getCameraIdList()) {
                    CameraCharacteristics cc = cm.getCameraCharacteristics(id);
                    Integer facing = cc.get(CameraCharacteristics.LENS_FACING);
                    if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) {
                        Integer orientation = cc.get(CameraCharacteristics.SENSOR_ORIENTATION);
                        if (orientation != null) {
                            return orientation;
                        }
                    }
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "ARSessionRecorder: could not read SENSOR_ORIENTATION, assuming 90", e);
        }
        return 90;
    }

    private void drainEncoder(boolean endOfStream) {
        boolean waitForEnd = endOfStream && queueEndOfStream();
        long deadline = System.nanoTime() + END_OF_STREAM_TIMEOUT_NS;
        MediaCodec.BufferInfo info = mBufferInfo;
        while (true) {
            // Between frames only what is ready is taken; the end of the stream is waited for.
            int outputIndex = mEncoder.dequeueOutputBuffer(info, waitForEnd ? 10_000 : 0);
            if (outputIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                mVideoTrackIndex = mMuxer.addTrack(mEncoder.getOutputFormat());
                mMuxer.start();
                mMuxerStarted = true;
            } else if (outputIndex >= 0) {
                ByteBuffer encodedData = mEncoder.getOutputBuffer(outputIndex);
                if (encodedData != null && info.size > 0 && mMuxerStarted) {
                    encodedData.position(info.offset);
                    encodedData.limit(info.offset + info.size);
                    mMuxer.writeSampleData(mVideoTrackIndex, encodedData, info);
                }
                mEncoder.releaseOutputBuffer(outputIndex, false);
                if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                    break;
                }
            } else if (waitForEnd && System.nanoTime() < deadline) {
                continue; // the encoder is still flushing the frames before the end
            } else {
                if (waitForEnd) {
                    reportError("encoder did not finish; the last frames may be missing");
                }
                break; // INFO_TRY_AGAIN_LATER or INFO_OUTPUT_BUFFERS_CHANGED (deprecated path, ignored)
            }
        }
    }

    /**
     * Frames go in as byte buffers, so the stream ends with an empty buffer
     * flagged end-of-stream: signalEndOfInputStream() is only for an input
     * Surface, and throws here. False when no input buffer came free in time.
     */
    private boolean queueEndOfStream() {
        long deadline = System.nanoTime() + END_OF_STREAM_TIMEOUT_NS;
        while (System.nanoTime() < deadline) {
            int inputIndex = mEncoder.dequeueInputBuffer(10_000);
            if (inputIndex >= 0) {
                mEncoder.queueInputBuffer(inputIndex, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                return true;
            }
            drainEncoder(false);
        }
        Log.w(TAG, "ARSessionRecorder: no encoder input buffer to end the stream; the last frames may be missing");
        return false;
    }
}
