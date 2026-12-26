/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.util;

/** Host boundary: android.util.Log to stderr. */
public final class Log {
    public static int i(String tag, String text) { System.err.println("I/" + tag + ": " + text); return 0; }
    public static int w(String tag, String text) { System.err.println("W/" + tag + ": " + text); return 0; }
    public static int w(String tag, String text, Throwable t) { return w(tag, text + ": " + t); }
    public static int e(String tag, String text) { System.err.println("E/" + tag + ": " + text); return 0; }
}
