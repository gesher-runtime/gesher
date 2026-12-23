/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

/** Host stand-in for the two process calls Device links against; the test never reaches them. */
final class Zygote {
    private Zygote() {
    }

    static boolean alive(int pid, long startTime) {
        throw new AssertionError("Device process state is outside the staging test");
    }

    static boolean kill(int pid) {
        throw new AssertionError("Device process state is outside the staging test");
    }
}
