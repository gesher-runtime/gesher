/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

/** Stand-in: BrokeredClipboardHost does not exercise the snapshot layout (broker_wire_test.cc does). */
final class CohostClipboard {
    static byte[] encode(ClipboardService.Snapshot clipboard) { return null; }
    static ClipboardService.Snapshot decode(byte[] frame) { return null; }
}
