/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.FileNotFoundException;
import java.util.Properties;

/** Windows consents belong to the authenticated private generation on this PC. */
final class PortableContext {
    private PortableContext() {}
    private static final String CONTEXT = System.getenv("GESHER_PORTABLE_CONTEXT");
    private static final boolean VALID = CONTEXT == null || CONTEXT.matches("[0-9a-f]{32}");
    private static final boolean LEGACY = "1".equals(System.getenv("GESHER_PORTABLE_LEGACY_CONTEXT"));

    static String current() {
        if (CONTEXT == null) return null;
        if (!VALID) throw new SecurityException("Invalid portable consent context");
        return CONTEXT;
    }
    static boolean acceptsLegacy() { return current() == null || LEGACY; }
    static String receipt(String value) {
        String context = current();
        return context == null ? value : "pc-" + context + ":" + value;
    }
    static boolean matchesReceipt(String stored, String value) {
        return receipt(value).equals(stored) || acceptsLegacy() && value.equals(stored);
    }
    /**
     * Whether {@code stored} is a receipt that this context could match: its own, or,
     * where it accepts them, one stored before portable contexts. Another context's
     * receipts are not this context's to change.
     */
    static boolean ownsReceipt(String stored) {
        if (stored == null) return false;
        String context = current();
        if (context != null && stored.startsWith("pc-" + context + ":")) return true;
        return acceptsLegacy() && !stored.startsWith("pc-");
    }
    static boolean acceptsSettings(Properties props) {
        String context = current(), stored = props.getProperty("portable_context");
        return context == null || context.equals(stored) || stored == null && acceptsLegacy();
    }
    static void bindSettings(Properties props) {
        String context = current();
        if (context != null) props.setProperty("portable_context", context);
    }
    static String documentId(String canonicalPath) { return receipt(canonicalPath); }
    static String documentPath(String id) throws FileNotFoundException {
        String context = current();
        if (context != null && id != null && id.startsWith("pc-" + context + ":/"))
            return id.substring(36);
        if (acceptsLegacy() && id != null && id.startsWith("/")) return id;
        throw new FileNotFoundException("Windows document belongs to another portable consent context");
    }
}
