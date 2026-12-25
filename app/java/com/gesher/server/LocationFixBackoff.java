/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.util.Objects;

/**
 * When {@link LocationManagerService}'s poll asks Windows for a position while Windows keeps
 * failing the same way (issue #964: HRESULT 0x800703F0 every second, each a desktop helper
 * round trip and a log line). After {@link #SAME_FAILURES} identical failures in a row,
 * Windows is not asked for 2 s, then 4, 8, 16 and at most 30 s between asks. A position, a
 * new or newly permitted request, or another answer from Windows' access and status check
 * starts over, so that a request is never answered later than without the backoff for those.
 * Only the position is held back: the poll's provider and location-mode reporting goes on.
 *
 * <p>Not thread-safe: the service calls it under its lock. Times are elapsed-realtime ms.
 */
final class LocationFixBackoff {
    /** Identical failures in a row before Windows is asked less often. */
    static final int SAME_FAILURES = 3;
    /** The first wait, doubled after each further identical failure. */
    static final long FIRST_WAIT_MS = 2_000;
    /** The longest wait between asks. */
    static final long MAX_WAIT_MS = 30_000;

    /** The access and status answer the failures were seen with. */
    private String mAccess;
    /** The last failure, its count in a row, the current wait (0: none) and its end. */
    private String mFailure;
    private int mCount;
    private long mWaitMs;
    private long mNextAskAt;

    /**
     * Whether to ask Windows for a position at {@code now}. {@code access}: Windows' access
     * and status, as WindowsLocation.describe gives them; another answer starts over.
     */
    boolean mayAsk(long now, String access) {
        if (!Objects.equals(access, mAccess)) {
            mAccess = access;
            reset();
        }
        return mWaitMs == 0 || now >= mNextAskAt;
    }

    /**
     * A failed ask, ended at {@code now}: returns the wait before Windows is asked again,
     * 0 when the next poll asks.
     */
    long failed(long now, String failure) {
        if (failure.equals(mFailure)) {
            if (mCount < SAME_FAILURES) mCount++;
        } else {
            mFailure = failure;
            mCount = 1;
            mWaitMs = 0;
        }
        if (mCount < SAME_FAILURES) return 0;
        mWaitMs = mWaitMs == 0 ? FIRST_WAIT_MS : Math.min(mWaitMs * 2, MAX_WAIT_MS);
        mNextAskAt = now + mWaitMs;
        return mWaitMs;
    }

    /** Windows gave a position: returns whether it was being asked less often. */
    boolean succeeded() {
        boolean was = mWaitMs != 0;
        reset();
        return was;
    }

    /** A new or newly permitted request: the next poll asks Windows. */
    void reset() {
        mFailure = null;
        mCount = 0;
        mWaitMs = 0;
        mNextAskAt = 0;
    }
}
