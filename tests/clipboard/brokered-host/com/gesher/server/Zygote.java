/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

/** Stand-in: the creation times of the processes this server started and the authority confirms. */
final class Zygote {
    static final Map<Integer, Long> STARTED = new ConcurrentHashMap<>();

    public static long startTime(int pid) {
        return pid <= 0 ? 0 : STARTED.getOrDefault(pid, 0L);
    }
}
