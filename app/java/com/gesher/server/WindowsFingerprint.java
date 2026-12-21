/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.SystemClock;

import java.util.ArrayList;
import java.util.List;

/**
 * {@link WindowsFingerprintBackend} over the Windows Biometric Framework (ADR 0100;
 * compat/devices/winbio_jni.cc and winbio_win.cc). The prompt is the system server's own
 * window, owned by the requesting app's foreground window, so the framework gives its
 * fingerprint samples to this process; every result is WinBioVerify's own.
 *
 * <p>No JNI callbacks: each verification has a daemon thread that blocks in
 * {@code nativeNext} for the next event (a finger that did not match, or the result).
 */
final class WindowsFingerprint implements WindowsFingerprintBackend {
    /** nativeNext's event for a finger that did not match; results are 0..6 or FAILED. */
    private static final int EVENT_FAILED_ATTEMPT = 100;
    /** nativeStart's out[1]: why no prompt was shown. */
    private static final int REASON_NOT_FOREGROUND = 1;
    /** Availability answers are cached this long (enumeration talks to the biometric service). */
    private static final long AVAILABILITY_CACHE_MS = 5000;
    /**
     * How long the system server's start waits for the first availability query. The
     * Windows Biometric Service starts on demand and can take a few seconds; a query that
     * takes longer goes on in the background, and until it answers the reader is FAILED
     * (no FEATURE_FINGERPRINT for this boot).
     */
    static final long BOOT_QUERY_MS = 5000;

    private final Object mLock = new Object();
    private long mAvailabilityAt;  // mLock: SystemClock.elapsedRealtime() of the answer, 0 = none
    private int mAvailability = FAILED;  // mLock
    private boolean mReaderSeen;  // mLock: availability answered AVAILABLE or NOT_ENROLLED
    private boolean mQuerying;    // mLock: a nativeAvailability is running
    private int mActiveSessions;  // mLock: native prompts started and not yet released
    /**
     * mLock: the requests of the native prompts starting or shown and not yet released.
     * nativeStart shows the prompt before it returns, so a request is listed from before
     * the start: an app re-authenticating meanwhile finds its prompt in front.
     */
    private final List<Request> mLivePrompts = new ArrayList<>();
    private int mNextId;

    private static boolean sSystemDecided;
    private static WindowsFingerprint sSystem;

    private WindowsFingerprint() {
    }

    /**
     * The system server's one reader, shared by {@code auth}, {@code fingerprint} and
     * FEATURE_FINGERPRINT so they cannot disagree; null without natives, and null in the
     * protected runtime. There the system server runs under a private service identity, and
     * WinBioVerify would match fingers against that account, not the desktop user's
     * (the same reason {@link DeviceCredential#forRuntime} offers no credential there).
     */
    static synchronized WindowsFingerprint system() {
        if (!sSystemDecided) {
            boolean protectedRuntime;
            try {
                protectedRuntime = ProtectedRuntime.enabled();
            } catch (UnsatisfiedLinkError unavailable) {
                // Without native startup state the verifying identity is unestablished.
                protectedRuntime = true;
            }
            sSystem = protectedRuntime ? null : create();
            sSystemDecided = true;
        }
        return sSystem;
    }

    /** The backend, or null when the natives are not in this runtime (host tests, old builds). */
    static WindowsFingerprint create() {
        return create(BOOT_QUERY_MS);
    }

    /**
     * The backend, its availability cache seeded by the first query, which also shows
     * whether the natives are linked: boot asks WinBio once, not once to probe and again
     * for FEATURE_FINGERPRINT. The caller waits at most {@code boundMs} for it.
     */
    static WindowsFingerprint create(long boundMs) {
        WindowsFingerprint reader = new WindowsFingerprint();
        synchronized (reader.mLock) {
            reader.mQuerying = true;
        }
        UnsatisfiedLinkError[] unlinked = new UnsatisfiedLinkError[1];
        Thread probe = new Thread(() -> {
            int value = FAILED;
            try {
                value = nativeAvailability(new int[1]);
            } catch (UnsatisfiedLinkError e) {
                unlinked[0] = e;
            } finally {
                reader.store(value);
            }
        }, "fingerprint-availability");
        probe.setDaemon(true);
        probe.start();
        try {
            probe.join(boundMs);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        if (probe.isAlive()) {
            // Linkage errors are immediate, so the natives are there; the service is slow.
            SystemServer.log("fingerprint: the first availability query is still running after "
                    + boundMs + " ms; the reader is unavailable until it answers");
            return reader;
        }
        if (unlinked[0] != null) {
            // The next log check can tell whether the sensor exists at all: without this,
            // a missing reader and missing natives look identical (both answer NO_HARDWARE).
            SystemServer.log("fingerprint unavailable: " + unlinked[0].getMessage());
            return null;
        }
        return reader;
    }

    @Override
    public int availability() {
        long now = SystemClock.elapsedRealtime();
        synchronized (mLock) {
            boolean fresh = mAvailabilityAt != 0 && now - mAvailabilityAt < AVAILABILITY_CACHE_MS;
            // A query already running, or a prompt using the reader (its asynchronous WinBio
            // session open): the last answer stands. A binder thread or the service thread
            // never opens a second, synchronous session behind a prompt and waits on it.
            if (fresh || mQuerying || mActiveSessions > 0) return mAvailability;
            mQuerying = true;
        }
        int value = FAILED;
        try {
            value = nativeAvailability(new int[1]);
        } finally {
            value = store(value);
        }
        return value;
    }

    /** Records an availability answer and ends the query that produced it. */
    private int store(int value) {
        if (value < AVAILABLE || value > NOT_ENROLLED) value = FAILED;
        long now = SystemClock.elapsedRealtime();
        synchronized (mLock) {
            mAvailability = value;
            mAvailabilityAt = now == 0 ? 1 : now;
            mQuerying = false;
            if (value == AVAILABLE || value == NOT_ENROLLED) mReaderSeen = true;
        }
        return value;
    }

    @Override
    public boolean readerSeen() {
        synchronized (mLock) {
            return mReaderSeen;
        }
    }

    /** A native prompt for {@code request} was released, or never started. */
    private void sessionEnded(Request request) {
        synchronized (mLock) {
            mActiveSessions--;
            mLivePrompts.remove(request);
        }
    }

    @Override
    public boolean promptInFrontOwnedBy(int uid, int pid) {
        if (pid <= 0) return false;
        synchronized (mLock) {
            boolean live = false;
            for (Request request : mLivePrompts) {
                if (request.uid == uid && request.pid == pid) {
                    live = true;
                    break;
                }
            }
            if (!live) return false;
        }
        // Whose window owns the prompt with the focus: Windows' answer, now.
        return nativeForegroundPromptOwner() == pid;
    }

    @Override
    public Verification verify(Request request, Listener listener) {
        int id;
        synchronized (mLock) {
            id = ++mNextId;
            mActiveSessions++;  // nativeStart opens the prompt's WinBio session
            mLivePrompts.add(request);  // and shows the prompt before it returns
        }
        int[] out = new int[2];
        long handle;
        try {
            handle = nativeStart(request.pid, request.title, request.subtitle,
                    request.description, request.negativeText, request.credentialAllowed,
                    request.attemptsLeft, out);
        } catch (OutOfMemoryError e) {
            // The prompt's texts could not be handed to Windows: no prompt, FAILED.
            SystemServer.log("fingerprint: the prompt's text did not reach Windows: " + e);
            handle = 0;
            out[1] = 0;
        } catch (RuntimeException | Error e) {
            sessionEnded(request);
            throw e;
        }
        if (handle == 0) {
            sessionEnded(request);
            // The interface forbids reporting before verify returns.
            int result = out[1] == REASON_NOT_FOREGROUND ? NOT_FOREGROUND : FAILED;
            Thread t = new Thread(() -> listener.onResult(result), "auth-fingerprint-" + id);
            t.setDaemon(true);
            t.start();
            return () -> { };
        }
        Session session = new Session(handle, request);
        Thread t = new Thread(() -> session.run(listener), "auth-fingerprint-" + id);
        t.setDaemon(true);
        t.start();
        return session;
    }

    /** One native prompt: events read until its result, released once, cancel safe until then. */
    private final class Session implements Verification {
        private final long mHandle;
        private final Request mRequest;
        private boolean mReleased;

        Session(long handle, Request request) {
            mHandle = handle;
            mRequest = request;
        }

        void run(Listener listener) {
            int event;
            while ((event = nativeNext(mHandle)) == EVENT_FAILED_ATTEMPT) {
                listener.onFailedAttempt();
            }
            synchronized (this) {
                // Wait for any nativeCancel already using the handle, then make later
                // cancellation a no-op before release can delete the native state.
                mReleased = true;
            }
            // WinBioCloseSession may block. A late cancel must not hold up the service
            // thread waiting for a prompt that has already produced its terminal event.
            nativeRelease(mHandle);
            sessionEnded(mRequest);
            listener.onResult(event < VERIFIED || event > NOT_FOREGROUND ? FAILED : event);
        }

        @Override
        public void cancel() {
            synchronized (this) {
                if (!mReleased) nativeCancel(mHandle);
            }
        }
    }

    private static native int nativeAvailability(int[] hr);

    /** {@code attemptsLeft}: fingers that may fail before LOCKOUT, 1..5, or 0 for five. */
    private static native long nativeStart(int pid, String title, String subtitle,
            String description, String negativeText, boolean credentialAllowed,
            int attemptsLeft, int[] out);

    /** The process whose window owns the reader prompt in front, or 0 for none. */
    private static native int nativeForegroundPromptOwner();

    /** Blocks for the next event: EVENT_FAILED_ATTEMPT, then exactly one result. */
    private static native int nativeNext(long handle);

    private static native void nativeCancel(long handle);

    private static native void nativeRelease(long handle);
}
