/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.nio.ByteBuffer;

/**
 * Stand-in: the production CohostClipboard's snapshot layout for encode (big-endian
 * {sequence, text units, HTML units, image bytes}, -1 for an absent part, then UTF-16
 * units and image bytes), so a write's frame can be checked byte for byte. Its limits and
 * decode are checked in broker_wire_test.cc, not here.
 */
final class CohostClipboard {
    static byte[] encode(ClipboardService.Snapshot clipboard) {
        String text = clipboard.text(), html = clipboard.html();
        byte[] image = clipboard.image();
        int size = 4 * Integer.BYTES + Character.BYTES * ((text == null ? 0 : text.length())
                + (html == null ? 0 : html.length())) + (image == null ? 0 : image.length);
        ByteBuffer frame = ByteBuffer.allocate(size).putInt(clipboard.sequence())
                .putInt(text == null ? -1 : text.length()).putInt(html == null ? -1 : html.length())
                .putInt(image == null ? -1 : image.length);
        for (String part : new String[] {text, html}) {
            if (part != null) for (int i = 0; i < part.length(); i++) frame.putChar(part.charAt(i));
        }
        if (image != null) frame.put(image);
        return frame.array();
    }

    static ClipboardService.Snapshot decode(byte[] frame) { return null; }
}
