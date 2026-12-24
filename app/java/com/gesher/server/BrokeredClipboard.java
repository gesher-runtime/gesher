/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.nio.ByteBuffer;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;

/**
 * Windows' clipboard for the installed device's private system server. Its AppContainer
 * may not read the desktop user's clipboard in the background, nor open the process that
 * owns the foreground window, so binderd relays compat/windows/brokered_clipboard_wire.h
 * to the desktop-user media host, which makes only the Windows calls. Every Android
 * decision (focus, default IME, AppOps, device lock) stays in {@link ClipboardService}.
 * The host carries text and HTML; images copied in Windows are not read through it.
 */
final class BrokeredClipboard implements ClipboardService.Host {
    static final int STATE = 1;
    static final int READ = 2;
    static final int WRITE = 3;
    static final int CLEAR = 4;
    private static final byte[] EMPTY = new byte[0];
    private static final int STATE_BYTES = 3 * Integer.BYTES + Long.BYTES;

    private final BooleanSupplier mHasListeners;
    private ScheduledExecutorService mEvents;  // guarded by this

    BrokeredClipboard(BooleanSupplier hasListeners) {
        mHasListeners = hasListeners;
    }

    /** The host's sample: lock 0 unlocked, 1 locked, -1 unknown; pid 0 when unknown. */
    record State(int sequence, int locked, long pid, long sampled) { }

    private static State state() {
        byte[] data = WindowsHost.brokeredClipboardExchange(STATE, EMPTY);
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

    @Override public int sequence() {
        State state = state();
        return state == null ? 0 : state.sequence();
    }

    @Override public ClipboardService.Sample sample(int previousSequence) {
        byte[] data = WindowsHost.brokeredClipboardExchange(READ,
                ByteBuffer.allocate(Integer.BYTES).putInt(previousSequence).array());
        // Four bytes: the sequence is still the one already imported.
        if (data == null || data.length == Integer.BYTES) return null;
        ClipboardService.Snapshot clip = CohostClipboard.decode(data);
        if (clip == null || clip.sequence() == 0 || clip.sequence() == previousSequence) return null;
        return new ClipboardService.Sample(clip.sequence(), clip);
    }

    @Override public int write(String text, String html, byte[] image) {
        byte[] frame = CohostClipboard.encode(new ClipboardService.Snapshot(0, text, html, image));
        return frame == null ? 0 : sequenceFrom(WindowsHost.brokeredClipboardExchange(WRITE, frame));
    }

    @Override public int clear() {
        return sequenceFrom(WindowsHost.brokeredClipboardExchange(CLEAR, EMPTY));
    }

    @Override public synchronized void addListener(WindowsHost.Listener listener) {
        if (mEvents != null) return;
        mEvents = Executors.newSingleThreadScheduledExecutor(task -> {
            Thread thread = new Thread(task, "brokered-clipboard");
            thread.setDaemon(true);
            return thread;
        });
        // The system server's hidden window does not get the desktop's clipboard
        // broadcasts here. Poll the sequence only while Android listeners are
        // registered; reads import the current clip on demand.
        mEvents.scheduleWithFixedDelay(() -> {
            if (mHasListeners.getAsBoolean()) {
                try {
                    listener.onWindowsEvents(WindowsHost.EVENT_CLIPBOARD);
                } catch (RuntimeException unavailable) {
                    SystemServer.log("brokered clipboard event: " + unavailable.getClass().getSimpleName());
                }
            }
        }, 250, 250, TimeUnit.MILLISECONDS);
    }

    @Override public synchronized void removeListener(WindowsHost.Listener listener) {
        if (mEvents == null) return;
        mEvents.shutdownNow();
        mEvents = null;
    }
}
