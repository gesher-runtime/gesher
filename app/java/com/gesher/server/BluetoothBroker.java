/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.BadParcelableException;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.util.Log;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * {@code gesher.bluetooth.broker}: the Bluetooth operations of the installed device's apps,
 * run in the system server (docs/bluetooth.md). An isolated app's AppContainer has no
 * {@code bluetooth} capability, so on that device an app's process asks this service for
 * what it would otherwise ask Windows itself ({@link WindowsBluetooth#radioFromSystemServer};
 * an app run unisolated asks here too). The system server's AppContainer has the capability.
 *
 * <p>The service checks its callers as the Bluetooth module does, by package and target SDK
 * ({@link Callers}); the app's own classes check them too, before they call.
 *
 * <p><b>Handles.</b> What an app opens here (an LE scan) is a handle of this service, owned
 * by the calling process (its pid and uid): no other process may use or close it, and all of
 * a process's handles close when it dies (the death of the sink binder it attached). A
 * process holds at most {@link #MAX_SCANS_PER_APP} scans.
 *
 * <p><b>No waiting on binder threads.</b> The system server's binder threads serve every
 * system service, so no transaction here waits for the radio: an operation that may take
 * long (opening a scan) runs on the handle's own worker, in order, and the call answers a
 * ticket at once; what the radio reports by itself (advertisements) is read by the handle's
 * own pump thread into a bounded queue. The app's process then collects the ticket's result
 * or pulls the queue. When a result or a report arrives and the app has looked since the
 * last one, the service rings the app's sink ({@code RING}, oneway): the app's process waits
 * on its own threads for a ring, and also looks again every second, so a lost ring or a dead
 * service costs at most that.
 *
 * <p>Natives are reached through {@link Radio} ({@link WindowsBluetooth#RADIO} in the system
 * server), so that tests can run the service over a fake radio.
 */
public final class BluetoothBroker extends Binder {
    public static final String NAME = "gesher.bluetooth.broker";
    static final String DESCRIPTOR = "com.gesher.server.IBluetoothBroker";
    static final String SINK_DESCRIPTOR = "com.gesher.server.IBluetoothBrokerSink";
    private static final String TAG = "BluetoothBroker";

    static final int ADAPTER = IBinder.FIRST_CALL_TRANSACTION;
    /** The calling process's sink: {@code RING}s go there; its death closes the process's handles. */
    static final int ATTACH = IBinder.FIRST_CALL_TRANSACTION + 1;
    /** kind, its arguments: {handle, ticket of the opening, refusal HRESULT}. */
    static final int OPEN = IBinder.FIRST_CALL_TRANSACTION + 2;
    /** handle, ticket: {known, state (1 done, 0 running, -1 no such ticket), result}. */
    static final int COLLECT = IBinder.FIRST_CALL_TRANSACTION + 3;
    /** handle: {known, then the kind's queued reports}. */
    static final int PULL = IBinder.FIRST_CALL_TRANSACTION + 4;
    /** handle: closes it (and its native handle). */
    static final int CLOSE = IBinder.FIRST_CALL_TRANSACTION + 5;
    static final int LAST = CLOSE;

    /** The sink's one call: handle (oneway). */
    static final int RING = IBinder.FIRST_CALL_TRANSACTION;

    static final int KIND_SCAN = 1;

    /** Per process, as Android bounds an app's scanners. */
    static final int MAX_SCANS_PER_APP = 4;
    /** Every process's handles together. */
    static final int MAX_HANDLES = 512;
    /** Advertisements kept for a scan the app has not pulled (the oldest go), as the native queue. */
    static final int SCAN_QUEUE = 2048;
    /** Advertisements per PULL. */
    static final int SCAN_BATCH = 64;
    /** How long a pump waits for the radio at a time (it then looks whether it was closed). */
    static final int PUMP_WAIT_MS = 500;

    /** Bounds the app's process checks a reply against. */
    static final int MAX_NAME_CHARS = 248;  // the Bluetooth name's 248 bytes
    static final int MAX_ADVERTISEMENT_BYTES = 1650;  // an extended advertisement's data
    static final int MAX_RESULT_INTS = 4;

    // HRESULTs the app's process sees where Windows' would be.
    static final int E_HANDLE = 0x80070006;
    static final int E_ABORT = 0x80004004;
    static final int E_ACCESSDENIED = 0x80070005;
    /** HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES): a process's or the service's limit. */
    static final int E_TOO_MANY = 0x80070004;
    /** HRESULT_FROM_WIN32(ERROR_SERVICE_NOT_ACTIVE): the system server could not be asked. */
    static final int E_NO_SERVICE = 0x80070426;

    static final String CONNECT = "android.permission.BLUETOOTH_CONNECT";
    static final String SCAN = "android.permission.BLUETOOTH_SCAN";
    static final String LEGACY = "android.permission.BLUETOOTH";
    static final String ADMIN = "android.permission.BLUETOOTH_ADMIN";
    static final String FINE = "android.permission.ACCESS_FINE_LOCATION";
    static final String COARSE = "android.permission.ACCESS_COARSE_LOCATION";

    /** The adapter's properties an app reads ({@code getName()} and the LE features). */
    public static final class AdapterInfo {
        public final boolean present;
        public final boolean on;
        public final String name;
        public final int flags;
        public final int maxAdvertisingDataLength;

        public AdapterInfo(boolean present, boolean on, String name, int flags, int maxAdv) {
            this.present = present;
            this.on = on;
            this.name = name == null ? "" : name;
            this.flags = flags;
            this.maxAdvertisingDataLength = maxAdv;
        }
    }

    /**
     * The system server's own radio: WindowsBluetooth's natives there (same signatures and
     * answers, see bluetooth_jni.cc), a fake in tests.
     */
    public interface Radio {
        AdapterInfo adapter();

        long scanStart(boolean active, int[] hr);

        byte[] scanNext(long scan, int timeoutMs, long[] meta);

        void scanStop(long scan);
    }

    /**
     * Who is calling, as the Bluetooth module checks it: the caller's package (null for the
     * system), its target SDK, its permissions, and whether it declared BLUETOOTH_SCAN with
     * {@code neverForLocation}.
     */
    public interface Callers {
        /** The calling package, or null when the system calls. */
        String callerPackage();

        int targetSdk(String packageName);

        boolean granted(String packageName, String permission);

        /** Whether the package's BLUETOOTH_SCAN carries {@code usesPermissionFlags="neverForLocation"}. */
        default boolean neverForLocation(String packageName) {
            return false;
        }
    }

    /** An operation's answer: a code (HRESULT or GATT status) and what goes with it. */
    static final class Result {
        final int code;
        final int[] ints;

        Result(int code, int... ints) {
            this.code = code;
            this.ints = ints;
        }

        void write(Parcel out) {
            out.writeInt(code);
            out.writeInt(ints.length);
            for (int i : ints) out.writeInt(i);
        }

        /** null when the reply is not one. */
        static Result read(Parcel in) {
            int code = in.readInt();
            int count = in.readInt();
            if (count < 0 || count > MAX_RESULT_INTS) return null;
            int[] ints = new int[count];
            for (int i = 0; i < count; i++) ints[i] = in.readInt();
            return new Result(code, ints);
        }
    }

    /** An operation run on a handle's worker with its native handle (0 before it is open). */
    private interface Op {
        Result run(Entry entry, long nat);
    }

    /** A calling process: its sink, and its handles. */
    private final class Owner implements IBinder.DeathRecipient {
        final int pid;
        final int uid;
        final IBinder sink;
        final Map<Long, Entry> entries = new LinkedHashMap<>();
        boolean gone;

        Owner(int pid, int uid, IBinder sink) {
            this.pid = pid;
            this.uid = uid;
            this.sink = sink;
        }

        @Override
        public void binderDied() {
            drop(this, "died");
        }

        int count(int kind) {
            int n = 0;
            for (Entry e : entries.values()) if (e.kind == kind) n++;
            return n;
        }
    }

    /** A handle. Its fields are guarded by mLock. */
    private final class Entry {
        final long handle;
        final int kind;
        final Owner owner;
        long nat;
        boolean closed;
        /** Ring the sink at the next result or report: the app has looked since the last ring. */
        boolean armed;
        // The worker: operations in order, and the results not collected yet.
        final ArrayDeque<Long> tickets = new ArrayDeque<>();
        final ArrayDeque<Op> ops = new ArrayDeque<>();
        boolean working;
        /** The ticket the worker runs now, 0 when none. */
        long running;
        long nextTicket = 1;
        final Map<Long, Result> done = new HashMap<>();
        // The pump's reports, and how the radio ended them (over, with its HRESULT).
        final ArrayDeque<Object> reports = new ArrayDeque<>();
        boolean over;
        int ended;

        Entry(long handle, int kind, Owner owner) {
            this.handle = handle;
            this.kind = kind;
            this.owner = owner;
        }
    }

    /** An advertisement as the native scan reports it. */
    private static final class Advertisement {
        final long[] meta;
        final byte[] data;

        Advertisement(long[] meta, byte[] data) {
            this.meta = meta;
            this.data = data;
        }
    }

    private final Radio mRadio;
    private final Callers mCallers;
    private final Object mLock = new Object();
    private final Map<Integer, Owner> mOwners = new HashMap<>();
    private final Map<Long, Entry> mEntries = new HashMap<>();
    private long mNextHandle = 1;
    private final ExecutorService mWorkers = new ThreadPoolExecutor(0, Integer.MAX_VALUE, 30,
            TimeUnit.SECONDS, new SynchronousQueue<>(), r -> {
                Thread t = new Thread(r, "gesher-bt-broker");
                t.setDaemon(true);
                return t;
            });

    /** A null {@code callers} trusts every caller (tests). */
    public BluetoothBroker(Radio radio, Callers callers) {
        super(DESCRIPTOR);
        mRadio = radio;
        mCallers = callers;
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
            throws RemoteException {
        if (code < ADAPTER || code > LAST) {
            return super.onTransact(code, data, reply, flags);
        }
        data.enforceInterface(DESCRIPTOR);
        try {
            switch (code) {
                case ADAPTER: {
                    AdapterInfo a = mRadio.adapter();
                    // getName() needs BLUETOOTH_CONNECT (BLUETOOTH below 31); the features none.
                    String name = mayConnect() ? a.name : "";
                    reply.writeNoException();
                    reply.writeBoolean(a.present);
                    reply.writeBoolean(a.on);
                    reply.writeString(name.length() > MAX_NAME_CHARS
                            ? name.substring(0, MAX_NAME_CHARS) : name);
                    reply.writeInt(a.flags);
                    reply.writeInt(a.maxAdvertisingDataLength);
                    return true;
                }
                case ATTACH: {
                    IBinder sink = data.readStrongBinder();
                    if (sink == null) throw new IllegalArgumentException("no sink");
                    attach(sink);
                    reply.writeNoException();
                    return true;
                }
                case OPEN: {
                    int kind = data.readInt();
                    long[] opened = open(kind, data);
                    reply.writeNoException();
                    reply.writeLong(opened[0]);
                    reply.writeLong(opened[1]);
                    reply.writeInt((int) opened[2]);
                    return true;
                }
                case COLLECT: {
                    long handle = data.readLong();
                    long ticket = data.readLong();
                    collect(handle, ticket, reply);
                    return true;
                }
                case PULL: {
                    long handle = data.readLong();
                    pull(handle, reply);
                    return true;
                }
                case CLOSE: {
                    long handle = data.readLong();
                    Entry e = entry(handle);
                    if (e != null) close(e);
                    reply.writeNoException();
                    return true;
                }
                default:
                    return false;
            }
        } catch (SecurityException | IllegalArgumentException | IllegalStateException e) {
            reply.writeException(e);
            return true;
        }
    }

    // --- callers --------------------------------------------------------------------------

    private String caller() {
        return mCallers == null ? null : mCallers.callerPackage();
    }

    private boolean has(String pkg, String modern, String legacy) {
        String permission = mCallers.targetSdk(pkg) >= 31 ? modern : legacy;
        return mCallers.granted(pkg, permission);
    }

    private void require(String modern, String legacy) {
        String pkg = caller();
        if (pkg == null) return;
        String permission = mCallers.targetSdk(pkg) >= 31 ? modern : legacy;
        if (!mCallers.granted(pkg, permission)) {
            throw new SecurityException("Need " + permission + " permission for " + pkg);
        }
    }

    private boolean mayConnect() {
        String pkg = caller();
        return pkg == null || has(pkg, CONNECT, LEGACY);
    }

    /**
     * Whether scan results may reach the caller, as the Bluetooth module filters them: on API
     * 31+ a BLUETOOTH_SCAN declared neverForLocation needs no location permission; otherwise
     * ACCESS_FINE_LOCATION (API 29+), or either location permission below.
     */
    private boolean mayReceiveScanResults() {
        String pkg = caller();
        if (pkg == null) return true;
        int target = mCallers.targetSdk(pkg);
        if (target >= 31 && mCallers.neverForLocation(pkg)) return true;
        if (mCallers.granted(pkg, FINE)) return true;
        return target < 29 && mCallers.granted(pkg, COARSE);
    }

    // --- processes and handles --------------------------------------------------------------

    private void attach(IBinder sink) {
        int pid = Binder.getCallingPid();
        int uid = Binder.getCallingUid();
        Owner owner = new Owner(pid, uid, sink);
        try {
            sink.linkToDeath(owner, 0);
        } catch (RemoteException e) {
            throw new IllegalStateException("the caller's sink is dead");
        }
        Owner old;
        synchronized (mLock) {
            old = mOwners.put(pid, owner);
        }
        // A process attaches once; a second sink (the process re-created its client)
        // replaces the first, whose handles close.
        if (old != null) drop(old, "attached again");
    }

    /** Closes every handle of a process that died or attached again. */
    private void drop(Owner owner, String why) {
        List<Entry> entries;
        synchronized (mLock) {
            if (owner.gone) return;
            owner.gone = true;
            if (mOwners.get(owner.pid) == owner) mOwners.remove(owner.pid);
            entries = new ArrayList<>(owner.entries.values());
        }
        owner.sink.unlinkToDeath(owner, 0);
        if (!entries.isEmpty()) {
            Log.i(TAG, "process " + owner.pid + " " + why + ": closing its " + entries.size()
                    + " Bluetooth handle(s)");
        }
        for (Entry e : entries) close(e);
    }

    /** The caller's own open handle, or null (unknown, closed, or another process's). */
    private Entry entry(long handle) {
        int pid = Binder.getCallingPid();
        int uid = Binder.getCallingUid();
        synchronized (mLock) {
            Entry e = mEntries.get(handle);
            if (e == null || e.closed) return null;
            if (e.owner.pid != pid || e.owner.uid != uid) {
                Log.w(TAG, "process " + pid + " used handle " + handle + " of process " + e.owner.pid);
                return null;
            }
            return e;
        }
    }

    /** {handle, ticket, refusal}: OPEN's answer. */
    private long[] open(int kind, Parcel data) {
        Op opening;
        int limit;
        switch (kind) {
            case KIND_SCAN: {
                boolean active = data.readBoolean();
                // As BluetoothLeScanner.startScan: BLUETOOTH_SCAN, or BLUETOOTH_ADMIN below 31.
                require(SCAN, ADMIN);
                limit = MAX_SCANS_PER_APP;
                opening = (e, nat) -> {
                    int[] hr = new int[1];
                    long scan = mRadio.scanStart(active, hr);
                    return opened(e, scan, new Result(hr[0], scan != 0 ? 1 : 0));
                };
                break;
            }
            default:
                throw new IllegalArgumentException("no such kind: " + kind);
        }
        int pid = Binder.getCallingPid();
        int uid = Binder.getCallingUid();
        Entry e;
        synchronized (mLock) {
            Owner owner = mOwners.get(pid);
            if (owner == null || owner.uid != uid || owner.gone) {
                throw new IllegalStateException("process " + pid + " has not attached");
            }
            if (owner.count(kind) >= limit || mEntries.size() >= MAX_HANDLES) {
                Log.w(TAG, "process " + pid + " has too many Bluetooth handles of kind " + kind);
                return new long[] {0, 0, E_TOO_MANY};
            }
            e = new Entry(mNextHandle++, kind, owner);
            mEntries.put(e.handle, e);
            owner.entries.put(e.handle, e);
        }
        long ticket = submit(e, opening);
        return new long[] {e.handle, ticket, 0};
    }

    /**
     * An opening's end: the native handle is the entry's, and its pump starts; or, when the
     * entry was closed meanwhile, the native handle closes at once.
     */
    private Result opened(Entry e, long nat, Result result) {
        if (nat == 0) return result;
        boolean closed;
        synchronized (mLock) {
            closed = e.closed;
            if (!closed) e.nat = nat;
        }
        if (closed) {
            closeNative(e.kind, nat);
            return result;
        }
        startPump(e, nat);
        return result;
    }

    /** Queues {@code op} on the entry's worker: its ticket, or 0 when the entry is closed. */
    private long submit(Entry e, Op op) {
        long ticket;
        boolean start;
        synchronized (mLock) {
            if (e.closed) return 0;
            ticket = e.nextTicket++;
            e.tickets.add(ticket);
            e.ops.add(op);
            start = !e.working;
            e.working = true;
        }
        if (start) mWorkers.execute(() -> work(e));
        return ticket;
    }

    private void work(Entry e) {
        for (;;) {
            long ticket;
            Op op;
            long nat;
            synchronized (mLock) {
                if (e.closed) {
                    e.ops.clear();
                    e.tickets.clear();
                }
                Long next = e.tickets.poll();
                if (next == null) {
                    e.working = false;
                    return;
                }
                ticket = next;
                op = e.ops.poll();
                nat = e.nat;
                e.running = ticket;
            }
            Result result;
            try {
                result = op.run(e, nat);
            } catch (RuntimeException x) {
                Log.w(TAG, "a Bluetooth operation failed", x);
                result = new Result(E_ABORT, 0);
            }
            synchronized (mLock) {
                e.running = 0;
                if (e.closed) continue;
                e.done.put(ticket, result);
            }
            ring(e);
        }
    }

    private void collect(long handle, long ticket, Parcel reply) {
        Entry e = entry(handle);
        reply.writeNoException();
        if (e == null) {
            reply.writeBoolean(false);
            return;
        }
        Result result;
        int state;
        synchronized (mLock) {
            e.armed = true;
            result = e.done.remove(ticket);
            if (result != null) {
                state = 1;
            } else {
                state = e.running == ticket || e.tickets.contains(ticket) ? 0 : -1;
            }
        }
        reply.writeBoolean(true);
        reply.writeInt(state);
        if (result != null) result.write(reply);
    }

    private void pull(long handle, Parcel reply) {
        Entry e = entry(handle);
        if (e == null) {
            reply.writeNoException();
            reply.writeBoolean(false);
            return;
        }
        switch (e.kind) {
            case KIND_SCAN: {
                boolean results = mayReceiveScanResults();
                List<Advertisement> batch = new ArrayList<>();
                boolean over;
                int ended;
                synchronized (mLock) {
                    e.armed = true;
                    while (batch.size() < SCAN_BATCH && !e.reports.isEmpty()) {
                        batch.add((Advertisement) e.reports.poll());
                    }
                    over = e.over && e.reports.isEmpty();
                    ended = e.ended;
                }
                // Without location (and no neverForLocation) the scan runs, but its results
                // never reach the app, as the Bluetooth module filters them.
                if (!results) batch.clear();
                reply.writeNoException();
                reply.writeBoolean(true);
                reply.writeInt(over ? (ended != 0 ? ended : E_ABORT) : 0);
                reply.writeInt(batch.size());
                for (Advertisement a : batch) {
                    for (int i = 0; i < 5; i++) reply.writeLong(a.meta[i]);
                    reply.writeByteArray(a.data);
                }
                return;
            }
            default:
                reply.writeNoException();
                reply.writeBoolean(false);
        }
    }

    private void close(Entry e) {
        long nat;
        synchronized (mLock) {
            if (e.closed) return;
            e.closed = true;
            mEntries.remove(e.handle);
            e.owner.entries.remove(e.handle);
            nat = e.nat;
            e.nat = 0;
            e.reports.clear();
            e.done.clear();
            mLock.notifyAll();
        }
        if (nat != 0) closeNative(e.kind, nat);
    }

    private void closeNative(int kind, long nat) {
        switch (kind) {
            case KIND_SCAN:
                mRadio.scanStop(nat);
                break;
            default:
                break;
        }
    }

    /** Tells the app's process that something arrived for the handle, once per look. */
    private void ring(Entry e) {
        IBinder sink;
        synchronized (mLock) {
            if (!e.armed || e.closed || e.owner.gone) return;
            e.armed = false;
            sink = e.owner.sink;
        }
        Parcel data = Parcel.obtain();
        try {
            data.writeInterfaceToken(SINK_DESCRIPTOR);
            data.writeLong(e.handle);
            sink.transact(RING, data, null, IBinder.FLAG_ONEWAY);
        } catch (RemoteException x) {
            drop(e.owner, "cannot be reached");
        } finally {
            data.recycle();
        }
    }

    // --- pumps ----------------------------------------------------------------------------

    private void startPump(Entry e, long nat) {
        Runnable pump;
        switch (e.kind) {
            case KIND_SCAN:
                pump = () -> scanPump(e, nat);
                break;
            default:
                return;
        }
        Thread t = new Thread(pump, "gesher-bt-broker-pump-" + e.handle);
        t.setDaemon(true);
        t.start();
    }

    private boolean closed(Entry e) {
        synchronized (mLock) {
            return e.closed;
        }
    }

    private void scanPump(Entry e, long nat) {
        long[] meta = new long[6];
        while (!closed(e)) {
            meta[5] = 0;
            byte[] data = mRadio.scanNext(nat, PUMP_WAIT_MS, meta);
            if (data != null) {
                if (data.length > MAX_ADVERTISEMENT_BYTES) continue;
                synchronized (mLock) {
                    if (e.closed) return;
                    if (e.reports.size() >= SCAN_QUEUE) e.reports.poll();
                    e.reports.add(new Advertisement(meta.clone(), data));
                }
                ring(e);
            } else if (meta[5] != 0) {
                synchronized (mLock) {
                    e.over = true;
                    e.ended = (int) meta[5];
                }
                ring(e);
                return;
            }
        }
    }

    // --- the app side ------------------------------------------------------------------------

    /**
     * The app's process's calls to the service: {@link WindowsBluetooth}'s natives there, with
     * the same signatures and answers (bluetooth_jni.cc), so that the android.bluetooth
     * classes run unchanged. Handles are the service's; one this process did not get from
     * the service, or closed, answers as the natives answer an unknown one.
     */
    public static final class Client {
        private static volatile IBinder sService;
        /** The service the sink is attached to. Guarded by sStreams. */
        private static IBinder sAttached;
        private static final Sink SINK = new Sink();
        private static final Map<Long, Stream> sStreams = new HashMap<>();
        /** Longest wait for a ring before looking again. */
        static final int LOOK_AGAIN_MS = 1000;

        private Client() {
        }

        /** A handle as this process sees it: its rings, and what it pulled but not used. */
        static final class Stream {
            long gen;
            boolean closed;
            final ArrayDeque<Object> local = new ArrayDeque<>();
            boolean over;
            int ended;
        }

        private static final class Sink extends Binder {
            Sink() {
                super(SINK_DESCRIPTOR);
            }

            @Override
            protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws RemoteException {
                if (code != RING) return super.onTransact(code, data, reply, flags);
                data.enforceInterface(SINK_DESCRIPTOR);
                long handle = data.readLong();
                Stream s;
                synchronized (sStreams) {
                    s = sStreams.get(handle);
                }
                if (s != null) {
                    synchronized (s) {
                        s.gen++;
                        s.notifyAll();
                    }
                }
                return true;
            }
        }

        static IBinder service() {
            IBinder b = sService;
            if (b != null && b.isBinderAlive()) return b;
            try {
                b = ServiceManager.getService(NAME);
            } catch (RuntimeException e) {
                b = null;
            }
            sService = b;
            return b;
        }

        /** Forgets the service and this process's handles (a service replaced, tests). */
        public static void forget() {
            sService = null;
            closeAll();
        }

        private static void lost(IBinder b) {
            if (sService == b) sService = null;
            boolean attached;
            synchronized (sStreams) {
                attached = sAttached == b;
            }
            if (attached) closeAll();
        }

        /** Every handle of this process ends: the service is gone or replaced. */
        private static void closeAll() {
            List<Stream> streams;
            synchronized (sStreams) {
                sAttached = null;
                streams = new ArrayList<>(sStreams.values());
                sStreams.clear();
            }
            for (Stream s : streams) {
                synchronized (s) {
                    s.closed = true;
                    s.notifyAll();
                }
            }
        }

        /** Held while attaching: a second ATTACH would replace the first and close its handles. */
        private static final Object ATTACHING = new Object();

        /** The service with this process's sink attached; null when it cannot be asked. */
        private static IBinder attached() {
            IBinder b = service();
            if (b == null) return null;
            synchronized (sStreams) {
                if (sAttached == b) return b;
            }
            synchronized (ATTACHING) {
                synchronized (sStreams) {
                    if (sAttached == b) return b;
                }
                return attach(b);
            }
        }

        private static IBinder attach(IBinder b) {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                data.writeStrongBinder(SINK);
                b.transact(ATTACH, data, reply, 0);
                reply.readException();
            } catch (RemoteException e) {
                lost(b);
                return null;
            } catch (RuntimeException e) {
                Log.w(TAG, "could not attach to " + NAME + ": " + e);
                return null;
            } finally {
                data.recycle();
                reply.recycle();
            }
            List<Stream> stale;
            synchronized (sStreams) {
                // Handles of a service this process was attached to before are gone.
                stale = sAttached != b ? new ArrayList<>(sStreams.values()) : new ArrayList<>();
                if (sAttached != b) sStreams.clear();
                sAttached = b;
            }
            for (Stream s : stale) {
                synchronized (s) {
                    s.closed = true;
                    s.notifyAll();
                }
            }
            return b;
        }

        private static IBinder attachedService() {
            synchronized (sStreams) {
                return sAttached;
            }
        }

        private static Stream stream(long handle) {
            synchronized (sStreams) {
                return sStreams.get(handle);
            }
        }

        private static Stream addStream(long handle) {
            Stream s = new Stream();
            synchronized (sStreams) {
                sStreams.put(handle, s);
            }
            return s;
        }

        private static void ended(long handle, Stream s) {
            synchronized (sStreams) {
                if (sStreams.get(handle) == s) sStreams.remove(handle);
            }
            synchronized (s) {
                s.closed = true;
                s.notifyAll();
            }
        }

        /** Waits for a ring after {@code seen} (or a close), up to {@code ms}. */
        private static void await(Stream s, long seen, long ms) {
            long end = System.nanoTime() / 1_000_000 + ms;
            synchronized (s) {
                while (s.gen == seen && !s.closed) {
                    long left = end - System.nanoTime() / 1_000_000;
                    if (left <= 0) return;
                    try {
                        s.wait(left);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return;
                    }
                }
            }
        }

        /** Whether this thread's last call failed because the service refused the caller. */
        private static final ThreadLocal<Boolean> sRefused = ThreadLocal.withInitial(() -> false);

        private interface Writer {
            void write(Parcel p);
        }

        private interface Reader<T> {
            T read(Parcel p);
        }

        /**
         * One call; {@code failed} when the service could not be asked, refused the caller
         * (SecurityException: the app's own checks passed, the service's did not) or answered
         * something that is not an answer.
         */
        private static <T> T call(IBinder b, int code, Writer writer, Reader<T> reader, T failed) {
            sRefused.set(false);
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                writer.write(data);
                b.transact(code, data, reply, 0);
                reply.readException();
                T answer = reader.read(reply);
                return answer != null ? answer : failed;
            } catch (RemoteException e) {
                lost(b);
                return failed;
            } catch (SecurityException e) {
                Log.w(TAG, NAME + " refused: " + e.getMessage());
                sRefused.set(true);
                return failed;
            } catch (BadParcelableException | IllegalArgumentException | IllegalStateException e) {
                Log.w(TAG, NAME + " gave no valid answer: " + e);
                return failed;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        /**
         * Opens a handle of {@code kind}: the handle when its opening succeeded, else 0 with
         * {@code hr[0]} the HRESULT; {@code out} receives the opening's other answers.
         */
        private static long open(int kind, Writer args, int[] hr, int[] out) {
            IBinder b = attached();
            if (b == null) {
                hr[0] = E_NO_SERVICE;
                return 0;
            }
            long[] opened = call(b, OPEN, p -> {
                p.writeInt(kind);
                args.write(p);
            }, r -> new long[] {r.readLong(), r.readLong(), r.readInt()}, null);
            if (opened == null) {
                hr[0] = sRefused.get() ? E_ACCESSDENIED : E_NO_SERVICE;
                return 0;
            }
            if (opened[0] <= 0 || opened[1] <= 0) {
                hr[0] = opened[2] != 0 ? (int) opened[2] : E_NO_SERVICE;
                return 0;
            }
            long handle = opened[0];
            Stream s = addStream(handle);
            Result r = result(b, handle, s, opened[1]);
            if (r == null) {
                ended(handle, s);
                hr[0] = E_ABORT;
                return 0;
            }
            hr[0] = r.code;
            if (out != null) {
                for (int i = 1; i < r.ints.length && i - 1 < out.length; i++) out[i - 1] = r.ints[i];
            }
            if (r.ints.length == 0 || r.ints[0] != 1) {
                close(handle);
                return 0;
            }
            return handle;
        }

        /** The ticket's result, once it is there; null when the handle was closed or lost. */
        private static Result result(IBinder b, long handle, Stream s, long ticket) {
            for (;;) {
                long seen;
                synchronized (s) {
                    if (s.closed) return null;
                    seen = s.gen;
                }
                Object[] answer = call(b, COLLECT, p -> {
                    p.writeLong(handle);
                    p.writeLong(ticket);
                }, r -> {
                    if (!r.readBoolean()) return new Object[] {-1};
                    int state = r.readInt();
                    if (state != 1) return new Object[] {state};
                    Result result = Result.read(r);
                    return result == null ? null : new Object[] {1, result};
                }, new Object[] {-1});
                int state = (Integer) answer[0];
                if (state == 1) return (Result) answer[1];
                if (state != 0) return null;
                await(s, seen, LOOK_AGAIN_MS);
            }
        }

        /** Closes a handle here and at the service. */
        static void close(long handle) {
            Stream s = stream(handle);
            if (s == null) return;
            ended(handle, s);
            IBinder b = attachedService();
            if (b == null) return;
            call(b, CLOSE, p -> p.writeLong(handle), r -> Boolean.TRUE, Boolean.FALSE);
        }

        /** The adapter as the system server reads it; null when it could not be asked. */
        public static AdapterInfo adapter() {
            IBinder b = service();
            if (b == null) return null;
            return call(b, ADAPTER, p -> { }, r -> {
                boolean present = r.readBoolean();
                boolean on = r.readBoolean();
                String name = r.readString();
                int flags = r.readInt();
                int maxAdv = r.readInt();
                if (name == null || name.length() > MAX_NAME_CHARS || maxAdv < 0) return null;
                return new AdapterInfo(present, on, name, flags, maxAdv);
            }, null);
        }

        // --- LE scan ------------------------------------------------------------------------

        public static long scanStart(boolean active, int[] hr) {
            return open(KIND_SCAN, p -> p.writeBoolean(active), hr, null);
        }

        /** As nativeScanNext: the next advertisement's data and meta, or null (meta[5]: why). */
        public static byte[] scanNext(long scan, int timeoutMs, long[] meta) {
            Stream s = stream(scan);
            if (s == null) {
                meta[5] = E_HANDLE;
                return null;
            }
            long end = System.nanoTime() / 1_000_000 + Math.max(timeoutMs, 0);
            for (;;) {
                long seen;
                synchronized (s) {
                    Object next = s.local.poll();
                    if (next != null) {
                        Advertisement a = (Advertisement) next;
                        System.arraycopy(a.meta, 0, meta, 0, 5);
                        meta[5] = 0;
                        return a.data;
                    }
                    if (s.over) {
                        meta[5] = s.ended;
                        return null;
                    }
                    if (s.closed) {
                        meta[5] = E_HANDLE;
                        return null;
                    }
                    seen = s.gen;
                }
                IBinder b = attachedService();
                Boolean known = b == null ? Boolean.FALSE : call(b, PULL, p -> p.writeLong(scan), r -> {
                    if (!r.readBoolean()) return Boolean.FALSE;
                    int ended = r.readInt();
                    int count = r.readInt();
                    if (count < 0 || count > SCAN_BATCH) return null;
                    List<Advertisement> got = new ArrayList<>(count);
                    for (int i = 0; i < count; i++) {
                        long[] m = new long[6];
                        for (int k = 0; k < 5; k++) m[k] = r.readLong();
                        byte[] data = r.createByteArray();
                        if (data == null || data.length > MAX_ADVERTISEMENT_BYTES
                                || m[0] < 0 || m[0] > 0xFFFFFFFFFFFFL) {
                            return null;
                        }
                        got.add(new Advertisement(m, data));
                    }
                    synchronized (s) {
                        s.local.addAll(got);
                        if (ended != 0) {
                            s.over = true;
                            s.ended = ended;
                        }
                    }
                    return Boolean.TRUE;
                }, Boolean.FALSE);
                if (!known) {
                    ended(scan, s);
                    continue;
                }
                synchronized (s) {
                    if (!s.local.isEmpty() || s.over) continue;
                }
                long left = end - System.nanoTime() / 1_000_000;
                if (left <= 0) {
                    meta[5] = 0;
                    return null;
                }
                await(s, seen, Math.min(left, LOOK_AGAIN_MS));
            }
        }

        public static void scanStop(long scan) {
            close(scan);
        }
    }
}
