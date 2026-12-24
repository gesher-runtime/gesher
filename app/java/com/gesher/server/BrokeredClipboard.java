/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.nio.ByteBuffer;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.ScheduledThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;

/**
 * Windows' clipboard for the installed device's private system server. Its AppContainer
 * may not read the desktop user's clipboard in the background, nor open the process that
 * owns the foreground window, so binderd relays compat/windows/brokered_clipboard_wire.h
 * to the desktop-user media host, which makes only the Windows calls. Every Android
 * decision (focus, default IME, AppOps, device lock) stays in {@link ClipboardService}.
 * The host carries text and HTML; images copied in Windows are not read through it.
 * A write tells the host whether the app marked the clip sensitive, so that Windows keeps
 * it out of clipboard history and cloud clipboard sync.
 */
final class BrokeredClipboard implements ClipboardService.Host {
    static final int STATE = 1;
    static final int READ = 2;
    static final int WRITE = 3;
    static final int CLEAR = 4;
    /** WRITE's flags, before its snapshot: the clip is sensitive (EXTRA_IS_SENSITIVE). */
    static final int WRITE_SENSITIVE = 1;
    private static final byte[] EMPTY = new byte[0];
    private static final int STATE_BYTES = 3 * Integer.BYTES + Long.BYTES;

    // A connection with no request for this long, while no Android listener is registered,
    // is closed: its host and binderd's relay poll the pipe while it is open. The host ends
    // when its pipe breaks; the next request opens a new connection.
    static final long IDLE_CLOSE_MS = 30_000;

    private final BooleanSupplier mHasListeners;
    private final long mIdleCloseMs;
    private ScheduledExecutorService mExecutor;  // guarded by this
    private ScheduledFuture<?> mEvents;  // guarded by this
    private ScheduledFuture<?> mIdleClose;  // guarded by this
    private boolean mClosed;  // guarded by this

    BrokeredClipboard(BooleanSupplier hasListeners) {
        this(hasListeners, IDLE_CLOSE_MS);
    }

    BrokeredClipboard(BooleanSupplier hasListeners, long idleCloseMs) {
        mHasListeners = hasListeners;
        mIdleCloseMs = idleCloseMs;
    }

    /** The host's sample: lock 0 unlocked, 1 locked, -1 unknown; pid 0 when unknown. */
    record State(int sequence, int locked, long pid, long sampled) { }

    private byte[] exchange(int op, byte[] payload) {
        try {
            return WindowsHost.brokeredClipboardExchange(op, payload);
        } finally {
            scheduleIdleClose(mIdleCloseMs);
        }
    }

    private State state() {
        byte[] data = exchange(STATE, EMPTY);
        if (data == null || data.length != STATE_BYTES) return null;
        ByteBuffer frame = ByteBuffer.wrap(data);
        return new State(frame.getInt(), frame.getInt(), frame.getInt() & 0xffffffffL, frame.getLong());
    }

    private static int sequenceFrom(byte[] data) {
        return data == null || data.length != Integer.BYTES ? 0 : ByteBuffer.wrap(data).getInt();
    }

    /**
     * The foreground window's process as {pid, creation time}. The host sees the window;
     * the creation time is this server's own record of the process it started, confirmed
     * running by the authority ({@link Zygote#startTime}). A process created after the
     * host's sample may have taken the id of the window's owner, so it is not accepted.
     */
    static long[] foreground(State state) {
        if (state == null || state.pid() <= 0 || state.pid() > Integer.MAX_VALUE || state.sampled() <= 0) {
            return null;
        }
        long created = Zygote.startTime((int) state.pid());
        if (created <= 0 || created >= state.sampled()) return null;
        return new long[] {state.pid(), created};
    }

    @Override public boolean available() { return true; }

    @Override public long[] foregroundProcess() { return foreground(state()); }

    @Override public int sessionLockState() {
        State state = state();
        return state == null ? -1 : state.locked();
    }

    /** One STATE exchange, made on the first query, answers both of a read access's queries. */
    @Override public ClipboardService.ReadView readView() {
        return new ClipboardService.ReadView() {
            private State mState;
            private boolean mSampled;

            private State sampled() {
                if (!mSampled) {
                    mState = state();
                    mSampled = true;
                }
                return mState;
            }

            @Override public long[] foregroundProcess() { return foreground(sampled()); }

            @Override public int sessionLockState() {
                State state = sampled();
                return state == null ? -1 : state.locked();
            }
        };
    }

    @Override public int sequence() {
        State state = state();
        return state == null ? 0 : state.sequence();
    }

    @Override public ClipboardService.Sample sample(int previousSequence) {
        byte[] data = exchange(READ, ByteBuffer.allocate(Integer.BYTES).putInt(previousSequence).array());
        // Four bytes: the sequence is still the one already imported.
        if (data == null || data.length == Integer.BYTES) return null;
        ClipboardService.Snapshot clip = CohostClipboard.decode(data);
        if (clip == null || clip.sequence() == 0 || clip.sequence() == previousSequence) return null;
        return new ClipboardService.Sample(clip.sequence(), clip);
    }

    /** WRITE's payload: {flags} then CohostClipboard's snapshot; null when it is too large. */
    static byte[] writeFrame(String text, String html, byte[] image, boolean sensitive) {
        byte[] snapshot = CohostClipboard.encode(new ClipboardService.Snapshot(0, text, html, image));
        if (snapshot == null) return null;
        return ByteBuffer.allocate(Integer.BYTES + snapshot.length)
                .putInt(sensitive ? WRITE_SENSITIVE : 0).put(snapshot).array();
    }

    @Override public int write(String text, String html, byte[] image, boolean sensitive) {
        byte[] frame = writeFrame(text, html, image, sensitive);
        return frame == null ? 0 : sequenceFrom(exchange(WRITE, frame));
    }

    @Override public int clear() {
        return sequenceFrom(exchange(CLEAR, EMPTY));
    }

    private ScheduledExecutorService executor() {  // within this
        if (mExecutor == null) {
            ScheduledThreadPoolExecutor executor = new ScheduledThreadPoolExecutor(1, task -> {
                Thread thread = new Thread(task, "brokered-clipboard");
                thread.setDaemon(true);
                return thread;
            });
            executor.setRemoveOnCancelPolicy(true);
            mExecutor = executor;
        }
        return mExecutor;
    }

    private synchronized void scheduleIdleClose(long delayMs) {
        if (mClosed) {
            // The service is closed: nothing will ask again, so the connection goes now.
            WindowsHost.closeIdleBrokeredClipboard(0);
            return;
        }
        if (mIdleClose == null) {
            mIdleClose = executor().schedule(this::closeIfIdle, delayMs, TimeUnit.MILLISECONDS);
        }
    }

    private void closeIfIdle() {
        synchronized (this) {
            mIdleClose = null;
            if (mClosed) return;
        }
        // Registered listeners keep the connection: their poll asks every 250 ms.
        long remaining = mHasListeners.getAsBoolean() ? mIdleCloseMs
                : WindowsHost.closeIdleBrokeredClipboard(mIdleCloseMs);
        if (remaining > 0) scheduleIdleClose(remaining);
    }

    @Override public synchronized void addListener(WindowsHost.Listener listener) {
        if (mEvents != null || mClosed) return;
        // The system server's hidden window does not get the desktop's clipboard
        // broadcasts here. Poll the sequence only while Android listeners are
        // registered; reads import the current clip on demand.
        mEvents = executor().scheduleWithFixedDelay(() -> {
            if (mHasListeners.getAsBoolean()) {
                try {
                    listener.onWindowsEvents(WindowsHost.EVENT_CLIPBOARD);
                } catch (RuntimeException unavailable) {
                    SystemServer.log("brokered clipboard event: " + unavailable.getClass().getSimpleName());
                }
            }
        }, 250, 250, TimeUnit.MILLISECONDS);
    }

    /** The service's close: polling stops and the connection is closed. */
    @Override public synchronized void removeListener(WindowsHost.Listener listener) {
        mClosed = true;
        mEvents = null;
        mIdleClose = null;
        if (mExecutor != null) mExecutor.shutdownNow();
        mExecutor = null;
        WindowsHost.closeIdleBrokeredClipboard(0);
    }
}
