//
//  PassthroughRecordingSource.java
//  ViroCore
//
//  Feeds ARSessionRecorder on a Quest headset: frames from the passthrough camera
//  (PassthroughCameraFeed), each posed with the head pose at its exposure time
//  times the lens's pose on the headset. The recording is then the same
//  video.mp4 + session.jsonl a phone writes, so ViroScan and the replay tools
//  read it as is.
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.
//
package com.viro.core.internal;

import android.content.Context;
import android.media.Image;
import android.util.Log;

import java.util.Locale;

public class PassthroughRecordingSource implements PassthroughCameraFeed.Listener {

    private static final String TAG = "ViroPassthroughRec";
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

    private final PassthroughCameraFeed mFeed;
    private final ARSessionRecorder mRecorder;
    private final HeadLocator mHeadLocator;
    private final Listener mListener;
    private volatile boolean mRunning;
    private boolean mStartedReported;
    private boolean mWroteHeaderExtra;
    private long mLastFrameNs = Long.MIN_VALUE;
    private int mPoselessFrames;

    public PassthroughRecordingSource(Context context, ARSessionRecorder recorder,
                                      HeadLocator headLocator, Listener listener) {
        mFeed = PassthroughCameraFeed.get(context);
        mRecorder = recorder;
        mHeadLocator = headLocator;
        mListener = listener;
    }

    public void start() {
        mRunning = true;
        mFeed.addListener(this);
    }

    public void stop() {
        mRunning = false;
        mFeed.removeListener(this);
    }

    @Override
    public void onError(String message) {
        mRunning = false;
        mListener.onError(message);
    }

    @Override
    public void onFrame(Image image, long monotonicNs, PassthroughCameraFeed feed) {
        if (!mRunning) return;
        if (mLastFrameNs != Long.MIN_VALUE && monotonicNs - mLastFrameNs < MIN_FRAME_INTERVAL_NS) return;
        float[] head = mHeadLocator.locateHeadAt(monotonicNs);
        if (head == null) {
            // Tracking lost, or the headset cannot place this moment: the frame is dropped
            // rather than recorded with a guessed pose.
            if (++mPoselessFrames == 30) Log.w(TAG, "No head pose for 30 frames; are the headset's timestamps converted?");
            return;
        }
        mPoselessFrames = 0;
        mLastFrameNs = monotonicNs;
        if (!mWroteHeaderExtra) {
            mWroteHeaderExtra = true;
            float[] r = feed.lensRotation(), t = feed.lensTranslation();
            mRecorder.setHeaderExtra(String.format(Locale.US,
                    "\"source\":\"quest_passthrough\",\"lens_pose\":{\"rotation\":[%.6f,%.6f,%.6f,%.6f],"
                            + "\"translation\":[%.6f,%.6f,%.6f]},\"pose_is\":\"head_x_lens\"",
                    r[0], r[1], r[2], r[3], t[0], t[1], t[2]));
        }

        float[] cam = feed.cameraPose(head);
        float[] k = feed.intrinsics();
        float[] pose = {cam[0], cam[1], cam[2], cam[3], cam[4], cam[5], cam[6], k[0], k[1], k[2], k[3]};
        Image.Plane[] p = image.getPlanes();
        int[] dims = {image.getWidth(), image.getHeight(),
                p[0].getRowStride(), p[1].getRowStride(), p[1].getPixelStride(),
                p[2].getRowStride(), p[2].getPixelStride()};
        mRecorder.onRecordingFrame(PassthroughCameraFeed.bytes(p[0].getBuffer()),
                PassthroughCameraFeed.bytes(p[1].getBuffer()), PassthroughCameraFeed.bytes(p[2].getBuffer()),
                dims, monotonicNs, pose, null, null, null, null, 0, null);
        if (!mStartedReported) {
            mStartedReported = true;
            mListener.onStarted();
        }
    }
}
