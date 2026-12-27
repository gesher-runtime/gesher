/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

/** Host boundary: the parts of android.os.IBinder the broker uses. */
public interface IBinder {
    int FIRST_CALL_TRANSACTION = 1;
    int FLAG_ONEWAY = 1;

    interface DeathRecipient {
        void binderDied();
    }

    boolean transact(int code, Parcel data, Parcel reply, int flags) throws RemoteException;

    boolean isBinderAlive();

    /** Whether the binder's process answers (a transaction to it): false once it died. */
    boolean pingBinder();

    void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException;

    boolean unlinkToDeath(DeathRecipient recipient, int flags);
}
