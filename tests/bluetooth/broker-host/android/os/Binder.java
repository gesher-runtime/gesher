/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

/**
 * Host boundary: a local binder. As AOSP's Binder, transact() runs onTransact() on the
 * caller's thread (also for FLAG_ONEWAY); {@link HostProcess} supplies the process boundary
 * (calling pid and uid, asynchronous oneway calls, death).
 */
public class Binder implements IBinder {
    static final ThreadLocal<int[]> CALLER = ThreadLocal.withInitial(() -> new int[] {1, 1000});

    public Binder() {
    }

    public Binder(String descriptor) {
    }

    public static int getCallingPid() {
        return CALLER.get()[0];
    }

    public static int getCallingUid() {
        return CALLER.get()[1];
    }

    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
            throws RemoteException {
        return false;
    }

    @Override
    public final boolean transact(int code, Parcel data, Parcel reply, int flags)
            throws RemoteException {
        data.setDataPosition(0);
        boolean handled = onTransact(code, data, reply, flags);
        if (reply != null) reply.setDataPosition(0);
        return handled;
    }

    @Override
    public boolean isBinderAlive() {
        return true;
    }

    @Override
    public boolean pingBinder() {
        return true;
    }

    @Override
    public void linkToDeath(DeathRecipient recipient, int flags) {
    }

    @Override
    public boolean unlinkToDeath(DeathRecipient recipient, int flags) {
        return true;
    }
}
