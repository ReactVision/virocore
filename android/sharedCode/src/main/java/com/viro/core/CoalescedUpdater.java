//
//  CoalescedUpdater.java
//  ViroCore
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.

package com.viro.core;

import java.util.ArrayList;

/**
 * Collapses many requests to update the same target into one update. Requests are held until
 * either the posted flush runs or {@link #flush()} is invoked directly, whichever comes first, so
 * a caller about to read state derived from the update can force it to be current.
 * <p>
 * Has no Android dependencies so that it can be unit tested on the JVM.
 *
 * @hide
 */
final class CoalescedUpdater<T> {

    /**
     * Runs the given Runnable later (e.g. on the next turn of a Looper).
     */
    interface Poster {
        void post(Runnable runnable);
    }

    /**
     * Performs the update on a target.
     */
    interface Action<T> {
        void update(T target);
    }

    private final Poster mPoster;
    private final Action<T> mAction;

    // Guarded by this
    private final ArrayList<T> mPending = new ArrayList<T>();
    private boolean mFlushPosted = false;

    // Held for the duration of a flush, so that a second thread asking for a flush does not
    // return until the updates it asked for have been performed.
    private final Object mFlushLock = new Object();

    private final Runnable mPostedFlush = new Runnable() {
        @Override
        public void run() {
            synchronized (CoalescedUpdater.this) {
                mFlushPosted = false;
            }
            flush();
        }
    };

    CoalescedUpdater(Poster poster, Action<T> action) {
        mPoster = poster;
        mAction = action;
    }

    /**
     * Ask for the given target to be updated. The update is performed once, no matter how many
     * times it is requested before the next flush. Targets are compared by identity.
     */
    void request(T target) {
        boolean post = false;
        synchronized (this) {
            boolean pending = false;
            for (int i = 0; i < mPending.size(); i++) {
                if (mPending.get(i) == target) {
                    pending = true;
                    break;
                }
            }
            if (!pending) {
                mPending.add(target);
            }
            if (!mFlushPosted) {
                mFlushPosted = true;
                post = true;
            }
        }
        if (post) {
            mPoster.post(mPostedFlush);
        }
    }

    /**
     * Perform all pending updates now, in the order they were first requested. Does nothing if
     * no updates are pending.
     */
    void flush() {
        synchronized (mFlushLock) {
            ArrayList<T> targets;
            synchronized (this) {
                if (mPending.isEmpty()) {
                    return;
                }
                targets = new ArrayList<T>(mPending);
                mPending.clear();
            }
            for (int i = 0; i < targets.size(); i++) {
                mAction.update(targets.get(i));
            }
        }
    }
}
