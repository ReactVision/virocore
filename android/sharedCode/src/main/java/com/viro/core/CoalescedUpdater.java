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
