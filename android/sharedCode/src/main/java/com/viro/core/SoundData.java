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

/**
 * @hide
 */
//#IFDEF 'viro_react'
public class SoundData {
    protected final long mNativeRef;
    protected final long mNativeDelegateRef;
    private SoundDataInitializeCallback mInitCallback;

    public SoundData(String path, SoundDataInitializeCallback callback) {
        mNativeRef = nativeCreateSoundData(path);
        mInitCallback = callback;

        if (mInitCallback != null) {
            mNativeDelegateRef = nativeSetSoundDataDelegate(mNativeRef);
        }
        else {
            // Don't reformat this block back to } else {, unless you know how to fix the regex in
            // preprocessor.gradle lines 23-27. I tried.
            mNativeDelegateRef = -1L;
        }
    }

    public void destroy() {
        if (mInitCallback != null) {
            nativeDestroySoundDataDelegate(mNativeDelegateRef);
            mInitCallback = null;
        }
        nativeDestroySoundData(mNativeRef);
    }

    private void dataError(String error) {
        if (mInitCallback != null) {
            mInitCallback.onDataError(error);
        }
    }

    private void dataIsReady() {
        if (mInitCallback != null) {
            mInitCallback.onDataIsReady();
        }
    }

    /** Distance rolloff models for {@link #playOneShot}. */
    public static final int ROLLOFF_NONE = 0;
    public static final int ROLLOFF_LINEAR = 1;
    public static final int ROLLOFF_LOGARITHMIC = 2;

    /**
     * Play this clip once and forget it: no Sound or SpatialSound to create, hold or
     * dispose. For cues fired often. The data should be ready (see
     * {@link SoundDataInitializeCallback}); for a clip that is not, nothing is played
     * and this returns false.
     * <p>
     * The clip is decoded into the audio engine the first time it is played and kept
     * there. A few plays of one clip can sound at once; beyond that the oldest ends.
     * Returns at once and does its work on a background thread, so it may be called
     * from the main thread.
     *
     * @param context      The ViroContext whose audio plays the clip.
     * @param position     Where it sounds, in world coordinates, or null to play it
     *                     head-locked, when the rolloff arguments are ignored.
     * @param volume       0 to 1.
     * @param rolloffModel One of the ROLLOFF_ constants.
     * @param minDistance  Distance at which the rolloff begins.
     * @param maxDistance  Distance at which the clip is silent.
     * @return false if it could not be handed to the audio engine (not loaded yet,
     *         or no context).
     */
    public boolean playOneShot(ViroContext context, Vector position, float volume,
                               int rolloffModel, float minDistance, float maxDistance) {
        if (context == null || context.mNativeRef == 0) {
            return false;
        }
        boolean spatial = position != null;
        return nativePlayOneShot(mNativeRef, context.mNativeRef, spatial,
                spatial ? position.x : 0, spatial ? position.y : 0, spatial ? position.z : 0,
                volume, rolloffModel, minDistance, maxDistance);
    }

    private native boolean nativePlayOneShot(long nativeRef, long contextRef, boolean spatial,
                                             float x, float y, float z, float volume,
                                             int rolloffModel, float minDistance, float maxDistance);
    private native long nativeCreateSoundData(String path);
    private native void nativeDestroySoundData(long nativeRef);
    private native long nativeSetSoundDataDelegate(long nativeRef);
    private native long nativeDestroySoundDataDelegate(long nativeRef);

    public interface SoundDataInitializeCallback {
        void onDataError(String error);
        void onDataIsReady();
    }
}
//#ENDIF
