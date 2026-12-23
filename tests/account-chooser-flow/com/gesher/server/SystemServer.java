/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

/** Test-only log sink for the production AccountChooser, never packaged. */
final class SystemServer {
    static final StringBuilder LOG = new StringBuilder();
    static void log(String message) { LOG.append(message).append('\n'); }
}
