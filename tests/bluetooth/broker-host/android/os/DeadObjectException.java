/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

/** Host boundary: a transaction to a process that has died. */
public class DeadObjectException extends RemoteException {
    public DeadObjectException() {
    }
}
