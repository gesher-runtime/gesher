/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

/**
 * Elapsed-time lines for the system server's startup phases that run before the device
 * is ready (issue #964): private data recovery, restoring each installation with the
 * protected authority, and external storage access. The system server's own stdout
 * lines carry no timestamps, so each line states its own elapsed milliseconds.
 *
 * <p>Lines hold fixed words, numbers and at most a package name (never a label ending
 * in "name", a path or an account), so filtered diagnostics export keeps them. Phase
 * names stay shorter than 16 characters, which the filter would read as encoded data.
 * The protected authority adds a line of its own for a slow restore
 * ({@code protected authority: install-restore ...}, protected_runtime_session.cc).
 */
final class StartupTiming {
    /** A restore of one installation at least this long is logged by its package. */
    static final long SLOW_INSTALLATION_MS = 250;

    static final String PREFIX = "startup timing: ";

    private StartupTiming() {
    }

    /** One startup phase's elapsed time. */
    static String phase(String phase, long elapsedMs) {
        return PREFIX + phase + " elapsed_ms=" + elapsedMs;
    }

    /** A slow installation restore, or null when it took less than the threshold. */
    static String slowInstallation(String packageName, long elapsedMs) {
        if (elapsedMs < SLOW_INSTALLATION_MS) return null;
        return PREFIX + "install-restore " + packageName + " elapsed_ms=" + elapsedMs;
    }

    /** All installation restores: their total time, count, and how many were slow. */
    static String restoreTotal(long elapsedMs, int packages, int slow) {
        return PREFIX + "install-restore elapsed_ms=" + elapsedMs + " packages=" + packages
                + " slow=" + slow;
    }
}
