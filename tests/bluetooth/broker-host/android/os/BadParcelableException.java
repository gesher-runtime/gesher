/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

/** Host boundary: android.os.BadParcelableException. */
public class BadParcelableException extends RuntimeException {
    public BadParcelableException(String message) {
        super(message);
    }
}
