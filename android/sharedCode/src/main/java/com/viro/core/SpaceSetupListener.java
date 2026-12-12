// Copyright © 2026 ReactVision. All rights reserved.
// MIT License — see LICENSE file.

package com.viro.core;

/**
 * Told how a Space Setup request ({@link ViroViewOpenXR#requestSpaceSetup}) ended.
 * Called once per request, on the UI thread.
 */
public interface SpaceSetupListener {

    /** Space Setup finished: the completion event carried {@code XR_SUCCESS}. */
    int STATUS_COMPLETED = 0;
    /**
     * Space Setup did not finish (the wearer cancelled it, or the runtime refused),
     * or the request could not be made. {@code xrResult} is the {@code XrResult}.
     */
    int STATUS_FAILED = 1;
    /**
     * Space Setup cannot be requested here: the runtime does not offer
     * {@code XR_FB_scene_capture}, or there is no room-model session.
     */
    int STATUS_UNSUPPORTED = 2;
    /** A request from this session is already waiting for Space Setup to end. */
    int STATUS_BUSY = 3;

    /** {@code XR_ERROR_SESSION_LOST}: the session ended while a request was waiting. */
    int XR_ERROR_SESSION_LOST = -17;

    /**
     * @param status   one of the {@code STATUS_} constants.
     * @param xrResult the {@code XrResult} for {@link #STATUS_COMPLETED} and
     *                 {@link #STATUS_FAILED}; 0 otherwise.
     */
    void onSpaceSetupResult(int status, int xrResult);
}
