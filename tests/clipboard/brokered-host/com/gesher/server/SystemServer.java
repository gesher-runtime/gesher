/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

/** Stand-in for the production log. */
final class SystemServer {
    static void log(String message) { System.err.println(message); }
}
