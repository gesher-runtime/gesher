/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

/**
 * Host boundary: a process as binderd sees it. A binder of another process is reached
 * through a proxy that sets the calling pid and uid, runs FLAG_ONEWAY calls in order on the
 * target process's own thread (the caller does not wait), hands a local binder in the data
 * on as a proxy of the calling process, and fails with DeadObjectException once the
 * target's process has died, when its death recipients run. As binderd, it refuses a
 * transaction whose data or reply is larger than {@link #transactionLimit}
 * (TransactionTooLargeException; the target lives on), and unlinkToDeath of a link that is
 * not there (the target died, its recipients ran) throws NoSuchElementException.
 */
public final class HostProcess {
    /**
     * The largest transaction (data or reply) the harness passes: well under binder's 1 MB
     * buffer, which a process's transactions in flight share, so that every broker
     * transaction is checked against a size that leaves room for the others.
     */
    public static final int DEFAULT_TRANSACTION_LIMIT = 192 * 1024;
    public static volatile int transactionLimit = DEFAULT_TRANSACTION_LIMIT;

    public final int pid;
    public final int uid;
    /** The largest transaction this process takes (its binders' own buffer; tests lower it). */
    public volatile int incomingLimit = Integer.MAX_VALUE;
    /** The transactions this process has made (to any process's binder). */
    public final java.util.concurrent.atomic.AtomicLong transactions =
            new java.util.concurrent.atomic.AtomicLong();
    private volatile boolean mDead;
    private final ExecutorService mOneway;
    private final List<IBinder.DeathRecipient> mRecipients = new ArrayList<>();

    public HostProcess(int pid, int uid) {
        this.pid = pid;
        this.uid = uid;
        mOneway = Executors.newSingleThreadExecutor(r -> {
            Thread t = new Thread(r, "oneway:" + pid);
            t.setDaemon(true);
            return t;
        });
    }

    public boolean dead() {
        return mDead;
    }

    /** {@code target}, living in this process, as {@code caller} reaches it. */
    public IBinder export(Binder target, HostProcess caller) {
        return new Proxy(target, this, caller);
    }

    /**
     * The process dies: its binders' death recipients run (on another thread, as binderd's).
     * What a recipient throws is thrown here (an AssertionError), after every recipient ran.
     */
    public void kill() throws InterruptedException {
        List<IBinder.DeathRecipient> recipients;
        synchronized (mRecipients) {
            mDead = true;
            recipients = new ArrayList<>(mRecipients);
            mRecipients.clear();
        }
        List<Throwable> thrown = new ArrayList<>();
        Thread t = new Thread(() -> {
            for (IBinder.DeathRecipient r : recipients) {
                try {
                    r.binderDied();
                } catch (Throwable x) {
                    synchronized (thrown) {
                        thrown.add(x);
                    }
                }
            }
        }, "death:" + pid);
        t.start();
        t.join(5000);
        mOneway.shutdown();
        synchronized (thrown) {
            if (!thrown.isEmpty()) {
                AssertionError e = new AssertionError("a death recipient of process " + pid + " threw",
                        thrown.get(0));
                for (int i = 1; i < thrown.size(); i++) e.addSuppressed(thrown.get(i));
                throw e;
            }
        }
    }

    /** Waits until the oneway calls queued for this process so far have run. */
    public void drainOneway() throws Exception {
        if (mDead) return;
        mOneway.submit(() -> { }).get(5, TimeUnit.SECONDS);
    }

    private static final class Proxy implements IBinder {
        private final Binder mTarget;
        private final HostProcess mOwner;
        private final HostProcess mCaller;

        Proxy(Binder target, HostProcess owner, HostProcess caller) {
            mTarget = target;
            mOwner = owner;
            mCaller = caller;
        }

        private Parcel cross(Parcel data) {
            Parcel copy = Parcel.obtain();
            for (Object v : data.values) {
                if (v instanceof Binder) v = mCaller.export((Binder) v, mOwner);
                copy.values.add(v);
            }
            return copy;
        }

        @Override
        public boolean transact(int code, Parcel data, Parcel reply, int flags)
                throws RemoteException {
            mCaller.transactions.incrementAndGet();
            if (mOwner.mDead) throw new DeadObjectException();
            if (data.dataSize() > Math.min(transactionLimit, mOwner.incomingLimit)) {
                throw new TransactionTooLargeException("data of " + data.dataSize() + " bytes");
            }
            Parcel crossed = cross(data);
            if ((flags & FLAG_ONEWAY) != 0) {
                try {
                    mOwner.mOneway.execute(() -> call(code, crossed, null, flags));
                } catch (java.util.concurrent.RejectedExecutionException e) {
                    throw new DeadObjectException();
                }
                return true;
            }
            Parcel answer = Parcel.obtain();
            boolean handled = call(code, crossed, answer, flags);
            if (mOwner.mDead) throw new DeadObjectException();
            if (answer.dataSize() > transactionLimit) {
                throw new TransactionTooLargeException("a reply of " + answer.dataSize() + " bytes");
            }
            if (reply != null) {
                reply.values.clear();
                reply.values.addAll(answer.values);
                reply.setDataPosition(0);
            }
            return handled;
        }

        private boolean call(int code, Parcel data, Parcel reply, int flags) {
            int[] saved = Binder.CALLER.get();
            Binder.CALLER.set(new int[] {mCaller.pid, mCaller.uid});
            try {
                return mTarget.transact(code, data, reply, flags);
            } catch (RemoteException e) {
                return false;
            } finally {
                Binder.CALLER.set(saved);
            }
        }

        @Override
        public boolean isBinderAlive() {
            return !mOwner.mDead;
        }

        @Override
        public boolean pingBinder() {
            return !mOwner.mDead;
        }

        @Override
        public void linkToDeath(DeathRecipient recipient, int flags) throws RemoteException {
            synchronized (mOwner.mRecipients) {
                if (mOwner.mDead) throw new DeadObjectException();
                mOwner.mRecipients.add(recipient);
            }
        }

        @Override
        public boolean unlinkToDeath(DeathRecipient recipient, int flags) {
            synchronized (mOwner.mRecipients) {
                // As BinderProxy: a link that is not there (the target died) is an error.
                if (!mOwner.mRecipients.remove(recipient)) {
                    throw new java.util.NoSuchElementException("death link does not exist");
                }
                return true;
            }
        }
    }
}
