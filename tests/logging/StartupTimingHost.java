/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.util.regex.Pattern;

/**
 * StartupTiming's lines, as SystemServer.log writes them to system_server.log: their
 * fields, the slow-restore threshold, and the shape that filtered diagnostics keeps
 * (no "name" label, path separator, or run of 16 letters, digits, '_' or '-').
 */
public final class StartupTimingHost {
    private static int checks;

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
        checks++;
    }

    private static final Pattern SHAPE = Pattern.compile(
            "startup timing: [a-z-]{1,15}( [A-Za-z0-9_.]+)? elapsed_ms=\\d+( packages=\\d+ slow=\\d+)?");
    private static final Pattern ENCODED_RUN = Pattern.compile("[A-Za-z0-9+/_-]{16,}");

    private static void shape(String line) {
        String logged = "system_server: " + line;
        check(SHAPE.matcher(line).matches(), "unexpected shape: " + line);
        check(!logged.contains("/") && !logged.contains("\\"), "path separator: " + line);
        check(!logged.matches("(?i).*name\\s*[:=].*"), "a name label: " + line);
        check(!ENCODED_RUN.matcher(logged).find(), "an encoded-looking run: " + line);
    }

    public static void main(String[] args) {
        String recovery = StartupTiming.phase("data-recovery", 12);
        check(recovery.equals("startup timing: data-recovery elapsed_ms=12"), recovery);
        shape(recovery);
        shape(StartupTiming.phase("storage-sync", 0));

        check(StartupTiming.slowInstallation("com.waze", 249) == null, "below the threshold is quiet");
        String slow = StartupTiming.slowInstallation("com.waze", StartupTiming.SLOW_INSTALLATION_MS);
        check("startup timing: install-restore com.waze elapsed_ms=250".equals(slow), String.valueOf(slow));
        shape(slow);
        shape(StartupTiming.slowInstallation("com.ideomobile.hapoalim", 14023));

        String total = StartupTiming.restoreTotal(13950, 14, 3);
        check(total.equals("startup timing: install-restore elapsed_ms=13950 packages=14 slow=3"), total);
        shape(total);
        System.out.println("PASS StartupTimingHost (" + checks + " checks)");
    }
}
