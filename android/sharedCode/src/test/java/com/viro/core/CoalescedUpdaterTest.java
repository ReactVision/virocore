//
//  CoalescedUpdaterTest.java
//  ViroCore
//
//  Copyright © 2026 ReactVision. All rights reserved.
//  MIT License — see LICENSE file.

package com.viro.core;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import org.junit.Before;
import org.junit.Test;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * JVM tests for the coalescing behind {@link Node}'s umbrella bounds updates: many transform
 * changes in one main thread task must cost one bounds update per root, and a read must never
 * observe bounds older than the last change.
 */
public class CoalescedUpdaterTest {

    private final List<Runnable> mPosted = new ArrayList<Runnable>();
    private final List<Object> mUpdated = new ArrayList<Object>();
    private CoalescedUpdater<Object> mUpdater;

    @Before
    public void setUp() {
        mUpdater = new CoalescedUpdater<Object>(
                new CoalescedUpdater.Poster() {
                    @Override
                    public void post(Runnable runnable) {
                        mPosted.add(runnable);
                    }
                },
                new CoalescedUpdater.Action<Object>() {
                    @Override
                    public void update(Object target) {
                        mUpdated.add(target);
                    }
                });
    }

    private void runPosted() {
        List<Runnable> posted = new ArrayList<Runnable>(mPosted);
        mPosted.clear();
        for (Runnable runnable : posted) {
            runnable.run();
        }
    }

    @Test
    public void requestDoesNotUpdateImmediately() {
        mUpdater.request(new Object());
        assertTrue(mUpdated.isEmpty());
        assertEquals(1, mPosted.size());
    }

    @Test
    public void manyRequestsForOneTargetUpdateOnce() {
        Object root = new Object();
        for (int i = 0; i < 100; i++) {
            mUpdater.request(root);
        }
        assertEquals(1, mPosted.size());

        runPosted();
        assertEquals(Arrays.asList(root), mUpdated);
    }

    @Test
    public void distinctTargetsEachUpdateOnceInRequestOrder() {
        Object a = new Object();
        Object b = new Object();
        mUpdater.request(a);
        mUpdater.request(b);
        mUpdater.request(a);
        assertEquals(1, mPosted.size());

        runPosted();
        assertEquals(Arrays.asList(a, b), mUpdated);
    }

    @Test
    public void targetsAreComparedByIdentity() {
        String a = new String("root");
        String b = new String("root");
        mUpdater.request(a);
        mUpdater.request(b);

        runPosted();
        assertEquals(2, mUpdated.size());
    }

    @Test
    public void flushUpdatesBeforePostedRunAndPostedRunThenDoesNothing() {
        Object root = new Object();
        mUpdater.request(root);
        mUpdater.request(root);

        mUpdater.flush();
        assertEquals(Arrays.asList(root), mUpdated);

        runPosted();
        assertEquals(Arrays.asList(root), mUpdated);
    }

    @Test
    public void flushWithNothingPendingDoesNothing() {
        mUpdater.flush();
        assertTrue(mUpdated.isEmpty());
        assertTrue(mPosted.isEmpty());
    }

    @Test
    public void requestAfterFlushIsUpdatedByTheAlreadyPostedRun() {
        Object root = new Object();
        mUpdater.request(root);
        mUpdater.flush();

        // The first posted run is still outstanding, so no second one is needed
        mUpdater.request(root);
        assertEquals(1, mPosted.size());

        runPosted();
        assertEquals(Arrays.asList(root, root), mUpdated);
    }

    @Test
    public void requestAfterPostedRunPostsAgain() {
        Object root = new Object();
        mUpdater.request(root);
        runPosted();

        mUpdater.request(root);
        assertEquals(1, mPosted.size());
        runPosted();
        assertEquals(Arrays.asList(root, root), mUpdated);
    }

    @Test
    public void requestMadeDuringAnUpdateIsNotLost() {
        final Object root = new Object();
        final List<Object> updated = new ArrayList<Object>();
        final List<Runnable> posted = new ArrayList<Runnable>();
        final List<CoalescedUpdater<Object>> holder = new ArrayList<CoalescedUpdater<Object>>();
        CoalescedUpdater<Object> updater = new CoalescedUpdater<Object>(
                new CoalescedUpdater.Poster() {
                    @Override
                    public void post(Runnable runnable) {
                        posted.add(runnable);
                    }
                },
                new CoalescedUpdater.Action<Object>() {
                    @Override
                    public void update(Object target) {
                        updated.add(target);
                        if (updated.size() == 1) {
                            holder.get(0).request(target);
                        }
                    }
                });
        holder.add(updater);

        updater.request(root);
        while (!posted.isEmpty()) {
            posted.remove(0).run();
        }
        assertEquals(Arrays.asList(root, root), updated);
    }
}
