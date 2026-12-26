/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.util.function.IntFunction;

/**
 * Stand-in for WindowsHost's brokered-clipboard natives, modelling
 * brokered_clipboard_jni.cc's connection: an exchange opens it (or uses the open
 * one), and the idle close shuts it once no request has used it for idleMs.
 */
public final class WindowsHost {
    public static final int EVENT_CLIPBOARD = 1;

    public interface Listener {
        void onWindowsEvents(int events);
    }

    static volatile IntFunction<byte[]> answer = op -> null;
    private static byte[] lastPayload;  // guarded by WindowsHost.class
    private static boolean open;  // guarded by WindowsHost.class
    private static long used;  // guarded by WindowsHost.class
    private static int exchanges, opens, closes;  // guarded by WindowsHost.class

    static synchronized byte[] brokeredClipboardExchange(int op, byte[] payload) {
        ++exchanges;
        lastPayload = payload == null ? null : payload.clone();
        if (!open) ++opens;
        open = true;
        byte[] reply = answer.apply(op);
        used = System.nanoTime();
        return reply;
    }

    static synchronized long closeIdleBrokeredClipboard(long idleMs) {
        if (!open) return 0;
        long idle = (System.nanoTime() - used) / 1_000_000;
        if (idleMs <= 0 || idle >= idleMs) {
            open = false;
            ++closes;
            return 0;
        }
        return idleMs - idle;
    }

    static synchronized int exchanges() { return exchanges; }
    static synchronized byte[] lastPayload() { return lastPayload == null ? null : lastPayload.clone(); }
    static synchronized int opens() { return opens; }
    static synchronized int closes() { return closes; }
    static synchronized boolean open() { return open; }
}
