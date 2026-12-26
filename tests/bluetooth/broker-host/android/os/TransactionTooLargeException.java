/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

/** Host boundary: a transaction that does not fit binder's buffer (the target lives on). */
public class TransactionTooLargeException extends RemoteException {
    public TransactionTooLargeException() {
    }

    public TransactionTooLargeException(String message) {
        super(message);
    }
}
