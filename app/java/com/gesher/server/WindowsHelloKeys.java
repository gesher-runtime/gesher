/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

/**
 * {@link WindowsHelloKeyBackend} over Windows' KeyCredentialManager (ADR 0102 step 2;
 * compat/devices/hello_key_jni.cc and hello_key_win.cc). Every result is Windows' own
 * KeyCredentialStatus, or FAILED with its HRESULT.
 *
 * <p>No JNI callbacks: each create or sign has a daemon thread that blocks in
 * {@code nativeAwait}, releases the native operation and then reports, once, through
 * the completion. Nothing calls this yet; the root of ADR 0102 step 3 will, in the system
 * server of the desktop runtime only.
 */
final class WindowsHelloKeys implements WindowsHelloKeyBackend {
    /** E_UNEXPECTED and E_OUTOFMEMORY, for failures found on this side of the natives. */
    private static final int E_UNEXPECTED = 0x8000FFFF;
    private static final int E_OUTOFMEMORY = 0x8007000E;

    private final Object mLock = new Object();
    private int mNextId;

    private WindowsHelloKeys() {
    }

    /**
     * The backend, or null when the natives are not in this runtime (host tests, old
     * builds). Asks Windows nothing.
     */
    static WindowsHelloKeys create() {
        try {
            nativeCancel(0);  // a no-op that links the natives
            return new WindowsHelloKeys();
        } catch (UnsatisfiedLinkError unavailable) {
            return null;
        }
    }

    @Override
    public int supported() {
        int value = nativeSupported(new int[1]);
        return value == SUPPORTED || value == NOT_SUPPORTED ? value : FAILED;
    }

    @Override
    public Result open(String name) {
        checkName(name);
        int[] out = new int[2];
        byte[] spki = nativeOpen(name, out);
        if (out[0] == SUCCESS && spki == null) return new Result(FAILED, E_UNEXPECTED, null);
        return result(out[0], out[1], spki);
    }

    @Override
    public Result delete(String name) {
        checkName(name);
        int[] hr = new int[1];
        int status = nativeDelete(name, hr);
        return result(status, hr[0], null);
    }

    @Override
    public Operation create(int pid, String name, boolean replace, Completion completion) {
        checkName(name);
        int[] out = new int[2];
        long handle = nativeStartCreate(pid, name, replace, out);
        return run(handle, out, completion);
    }

    @Override
    public Operation sign(int pid, String name, byte[] data, Completion completion) {
        checkName(name);
        if (data == null || data.length == 0 || data.length > MAX_SIGN_BYTES) {
            throw new IllegalArgumentException("data to sign must be 1 to " + MAX_SIGN_BYTES
                    + " bytes");
        }
        int[] out = new int[2];
        long handle = nativeStartSign(pid, name, data, out);
        return run(handle, out, completion);
    }

    private static void checkName(String name) {
        if (name == null || name.isEmpty() || name.length() > MAX_NAME_LENGTH) {
            throw new IllegalArgumentException("a credential name must be 1 to "
                    + MAX_NAME_LENGTH + " characters");
        }
    }

    /** A result as reported; a status unknown here is FAILED. */
    private static Result result(int status, int hresult, byte[] bytes) {
        if (status < FAILED || status > NOT_FOREGROUND) {
            return new Result(FAILED, E_UNEXPECTED, null);
        }
        if (status != SUCCESS) return new Result(status, hresult, null);
        return new Result(SUCCESS, hresult, bytes);
    }

    private Operation run(long handle, int[] out, Completion completion) {
        int id;
        synchronized (mLock) {
            id = ++mNextId;
        }
        if (handle == 0) {
            int status = out[0] == SUCCESS ? FAILED : out[0];
            Result failed = result(status, out[1], null);
            // The interface forbids completing before create or sign returns.
            Thread t = new Thread(() -> completion.onResult(failed), "hello-key-" + id);
            t.setDaemon(true);
            t.start();
            return () -> { };
        }
        Session session = new Session(handle);
        Thread t = new Thread(() -> completion.onResult(session.await()), "hello-key-" + id);
        t.setDaemon(true);
        t.start();
        return session;
    }

    /** One native operation: awaited once, released once, cancel safe until then. */
    private static final class Session implements Operation {
        private final long mHandle;
        private boolean mReleased;

        Session(long handle) {
            mHandle = handle;
        }

        Result await() {
            int[] out = {FAILED, E_UNEXPECTED};
            byte[] bytes = null;
            try {
                bytes = nativeAwait(mHandle, out);
            } catch (OutOfMemoryError noRoom) {
                // The native operation ended; only its bytes could not be handed over.
                out[0] = FAILED;
                out[1] = E_OUTOFMEMORY;
                bytes = null;
            } finally {
                synchronized (this) {
                    mReleased = true;
                    nativeRelease(mHandle);
                }
            }
            if (out[0] == SUCCESS && bytes == null) return new Result(FAILED, E_UNEXPECTED, null);
            return result(out[0], out[1], bytes);
        }

        @Override
        public void cancel() {
            synchronized (this) {
                if (!mReleased) nativeCancel(mHandle);
            }
        }
    }

    /** IsSupportedAsync: 1, 0, or -1 with hr[0]. */
    private static native int nativeSupported(int[] hr);

    /** OpenAsync and the public key: the SPKI on SUCCESS, else null; out = {result, hr}. */
    private static native byte[] nativeOpen(String name, int[] out);

    /** DeleteAsync: a result value, hr[0]. */
    private static native int nativeDelete(String name, int[] hr);

    /** RequestCreateAsync for pid's foreground window: a handle, or 0 with out = {result, hr}. */
    private static native long nativeStartCreate(int pid, String name, boolean replace, int[] out);

    /** OpenAsync, then RequestSignAsync for pid's foreground window: as nativeStartCreate. */
    private static native long nativeStartSign(int pid, String name, byte[] data, int[] out);

    /** Blocks until the dialog ends: the key or signature on SUCCESS; out = {result, hr}. */
    private static native byte[] nativeAwait(long handle, int[] out);

    /** Asks Windows to cancel; a no-op for 0. */
    private static native void nativeCancel(long handle);

    private static native void nativeRelease(long handle);
}
