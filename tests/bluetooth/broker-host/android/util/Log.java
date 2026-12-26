/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.util;

import java.util.function.Consumer;

/**
 * Host boundary: android.util.Log to stderr. A test may watch the lines (on the logging
 * thread), to hold that thread at a point it logs.
 */
public final class Log {
    public static volatile Consumer<String> watcher;

    private static int line(String text) {
        System.err.println(text);
        Consumer<String> w = watcher;
        if (w != null) w.accept(text);
        return 0;
    }

    public static int i(String tag, String text) { return line("I/" + tag + ": " + text); }
    public static int w(String tag, String text) { return line("W/" + tag + ": " + text); }
    public static int w(String tag, String text, Throwable t) { return w(tag, text + ": " + t); }
    public static int e(String tag, String text) { return line("E/" + tag + ": " + text); }
}
