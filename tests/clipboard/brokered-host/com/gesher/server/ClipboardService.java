/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

/**
 * Stand-in for the production ClipboardService: only the boundary BrokeredClipboard
 * implements (Host, ReadView, Snapshot, Sample), with the production signatures.
 */
final class ClipboardService {
    record Snapshot(int sequence, String text, String html, byte[] image) { }
    record Sample(int sequence, Snapshot contents) { }

    interface Host {
        boolean available();
        default long[] foregroundProcess() { return null; }
        int sessionLockState();
        Sample sample(int previousSequence);
        default int sequence() {
            Sample current = sample(0);
            return current == null ? 0 : current.sequence();
        }
        int write(String text, String html, byte[] image, boolean sensitive);
        int clear();
        void addListener(WindowsHost.Listener listener);
        void removeListener(WindowsHost.Listener listener);
        default ReadView readView() {
            return new ReadView() {
                @Override public long[] foregroundProcess() { return Host.this.foregroundProcess(); }
                @Override public int sessionLockState() { return Host.this.sessionLockState(); }
            };
        }
    }

    interface ReadView {
        long[] foregroundProcess();
        int sessionLockState();
    }
}
