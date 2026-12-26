/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.BadParcelableException;
import android.os.Binder;
import android.os.DeadObjectException;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.util.Log;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.LinkedBlockingQueue;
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
 * <p><b>Handles.</b> What an app opens here (an LE scan, a GATT connection, an RFCOMM socket
 * or listener) is a handle of this service, owned
 * by the calling process (its pid and uid): no other process may use or close it, and all of
 * a process's handles close when it dies (the death of the sink binder it attached). A
 * process holds at most {@link #MAX_SCANS_PER_APP} scans, {@link #MAX_GATT_PER_APP} GATT
 * connections, {@link #MAX_SOCKETS_PER_APP} RFCOMM sockets and {@link #MAX_LISTENERS_PER_APP}
 * listeners; an app (its uid, all its processes) {@link #MAX_HANDLES_PER_UID} handles.
 *
 * <p><b>No waiting on binder threads.</b> The system server's binder threads serve every
 * system service, so no transaction here calls the radio: an operation that may take
 * long (opening a scan or a connection, a GATT request) runs on the handle's own worker, in
 * order, and the call answers a ticket at once; a closed handle's native handle closes on
 * one of a few closing threads (CLOSE answers at once; until it has closed, the handle
 * still counts against the limits, and an opening of the same device's GATT or the same
 * listener's UUID waits for it); the adapter is read on a worker into a cache ({@code
 * ADAPTER} answers the last reading while a worker reads it again, and "ask again" only
 * before the first); a GATT connection's MTU is the newest its connect and its MTU events
 * reported. What the radio reports by itself
 * (advertisements, GATT notifications and connection events, an RFCOMM socket's bytes, a
 * listener's connections) is read by the handle's
 * own pump thread into a bounded queue (a socket's pump stops reading while the app has not
 * read {@link #RFCOMM_BUFFER} bytes). The app's process then collects the ticket's result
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

    /** {read (false: no reading yet, ask again), then present, on, name, flags, max advertising data}. */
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
    /** handle, operation, its arguments: {known, ticket (0: too many waiting or not collected)}. */
    static final int SUBMIT = IBinder.FIRST_CALL_TRANSACTION + 6;
    /**
     * handle, what: {known, the answer} for what the service knows without the radio (a GATT
     * connection's MTU, a socket's bytes read ahead).
     */
    static final int QUERY = IBinder.FIRST_CALL_TRANSACTION + 7;
    static final int LAST = QUERY;

    /** The sink's one call: handle (oneway). */
    static final int RING = IBinder.FIRST_CALL_TRANSACTION;

    static final int KIND_SCAN = 1;
    static final int KIND_GATT = 2;
    /** An RFCOMM socket: a client's, or one a listener accepted. */
    static final int KIND_RFCOMM = 3;
    static final int KIND_LISTENER = 4;

    // GATT operations (SUBMIT), each one native call.
    static final int OP_GATT_CONNECT = 1;
    static final int OP_GATT_DISCOVER = 2;
    static final int OP_GATT_READ = 3;
    static final int OP_GATT_WRITE = 4;
    static final int OP_GATT_NOTIFY = 5;
    static final int OP_GATT_PHY = 6;

    // RFCOMM operations (SUBMIT).
    static final int OP_RFCOMM_CONNECT = 1;
    static final int OP_RFCOMM_WRITE = 2;

    // QUERY's questions.
    static final int QUERY_GATT_MTU = 1;
    static final int QUERY_RFCOMM_AVAILABLE = 2;

    /** Per process, as Android bounds an app's scanners. */
    static final int MAX_SCANS_PER_APP = 4;
    /** Per process, as Android's GATT client registrations (GATT_MAX_APPS). */
    static final int MAX_GATT_PER_APP = 32;
    /** Operations waiting on one handle (an app runs one GATT request at a time). */
    static final int MAX_PENDING_OPS = 16;
    /** GATT events kept for a connection the app has not pulled, as the native queue. */
    static final int GATT_QUEUE = 4096;
    /** GATT events per PULL. */
    static final int GATT_BATCH = 64;
    /** Per process: RFCOMM sockets (connected or accepted), and listeners. */
    static final int MAX_SOCKETS_PER_APP = 32;
    static final int MAX_LISTENERS_PER_APP = 8;
    /** Bytes a socket's pump reads ahead of the app; it then waits, and the peer with it. */
    static final int RFCOMM_BUFFER = 64 * 1024;
    /** Bytes per native read of the pump. */
    static final int RFCOMM_CHUNK = 16 * 1024;
    /**
     * Connections a listener's pump accepts ahead of the app (in the service; the app's process
     * pulls them all, so up to {@code ACCEPT_QUEUE - 1} more wait there for accept()).
     */
    static final int ACCEPT_QUEUE = 4;
    /** HRESULT_FROM_WIN32(WSAETIMEDOUT): an accept's wait ended. */
    static final int ACCEPT_TIMED_OUT = 0x8007274C;
    // Negated Winsock errors, as the natives answer a read or write.
    static final int WSAENOBUFS = -10055;
    static final int WSAENOTCONN = -10057;
    /** Every process's handles together. */
    static final int MAX_HANDLES = 512;
    /**
     * An app's (one uid's) handles in all its processes, so that a multi-process app cannot
     * take every one of {@link #MAX_HANDLES}.
     */
    static final int MAX_HANDLES_PER_UID = 128;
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
    /** Bytes in one transaction's data. */
    static final int MAX_TRANSFER = 64 * 1024;
    /**
     * Bytes of reports in one PULL's reply (advertisements' or GATT events' data, with
     * {@link #REPORT_OVERHEAD} each), well under binder's transaction buffer; one report
     * always goes.
     */
    static final int MAX_PULL_BYTES = 64 * 1024;
    /** What a report costs in a PULL's reply besides its data. */
    static final int REPORT_OVERHEAD = 48;
    /**
     * Bytes of a discovery's lines in its result, as a Parcel lays them out ({@link
     * #wireBytes}: UTF-16 with a length and a terminator), the same bound as a PULL's; the
     * attributes past them are cut, as those past {@link #MAX_GATT_LINES}.
     */
    static final int MAX_GATT_DISCOVERY_BYTES = 64 * 1024;
    /**
     * How long the service's reading of the adapter is fresh. An older one still answers
     * ADAPTER while a worker reads the adapter again.
     */
    static final int ADAPTER_MAX_AGE_MS = 1000;
    /** After a reading of the adapter failed, how long until a worker tries again. */
    static final int ADAPTER_FAILED_RETRY_MS = 1000;
    /**
     * How long the app's process asks again while the service has no reading of the adapter
     * yet (only before its first).
     */
    static final int ADAPTER_WAIT_MS = 5000;
    /** How often the app's process asks again (the adapter, a place held by a closing handle). */
    static final int ASK_AGAIN_MS = 10;
    /** Threads that close native handles (a close may wait). */
    static final int CLOSE_THREADS = 4;
    /** An attribute value (512 bytes at most in ATT, with room for a vendor's longer ones). */
    static final int MAX_GATT_VALUE = 4096;
    /** Discovered attributes, and the length of each one's line. */
    static final int MAX_GATT_LINES = 4096;
    static final int MAX_GATT_LINE = 128;
    /** A GATT connection's wait for the device (BluetoothGatt asks 30 s). */
    static final int MAX_GATT_CONNECT_MS = 120_000;

    static final int MAX_SERVICE_NAME = 256;
    static final int MAX_RFCOMM_CHANNEL = 30;

    // GATT statuses (bluetooth.h).
    static final int GATT_FAILURE = 0x101;
    static final int GATT_MTU_DEFAULT = 23;
    static final int EVENT_MTU = 3;
    static final int EVENT_CLOSED = 5;

    // HRESULTs the app's process sees where Windows' would be.
    static final int E_HANDLE = 0x80070006;
    static final int E_ABORT = 0x80004004;
    static final int E_ACCESSDENIED = 0x80070005;
    /** HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES): a process's or the service's limit. */
    static final int E_TOO_MANY = 0x80070004;
    /**
     * E_PENDING, OPEN's refusal when only handles still closing hold the limit's place: the
     * app's process asks again for up to {@link #CLOSING_WAIT_MS}, then answers E_TOO_MANY.
     */
    static final int E_CLOSING = 0x8000000A;
    static final int CLOSING_WAIT_MS = 1000;
    /**
     * How long the service's own threads wait for closed handles' native closes (an opening
     * of the same resource, an accepted connection at the app's limit) before they give up
     * as on a busy radio: a close the radio never ends does not hold them for good.
     */
    static final int CLOSES_GIVE_UP_MS = 30_000;
    /** HRESULT_FROM_WIN32(ERROR_SERVICE_NOT_ACTIVE): the system server could not be asked. */
    static final int E_NO_SERVICE = 0x80070426;
    /** Not a UUID, as the natives answer it. */
    static final int E_INVALIDARG = 0x80070057;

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

        long gattOpen(long address, int addressType, int[] hr);

        int gattConnect(long gatt, int timeoutMs, int[] mtu);

        String[] gattDiscover(long gatt, int[] status);

        byte[] gattRead(long gatt, int kind, int handle, int[] status);

        int gattWrite(long gatt, int kind, int handle, byte[] value, boolean withResponse);

        int gattNotify(long gatt, int handle, int mode);

        byte[] gattNext(long gatt, int timeoutMs, int[] meta);

        int gattPhy(long gatt, int[] phy);

        void gattClose(long gatt);

        long rfcommOpen(long address, String uuid, int channel, boolean secure, int[] hr);

        int rfcommConnect(long socket, int[] channel);

        int rfcommRead(long socket, byte[] buffer, int offset, int length);

        int rfcommWrite(long socket, byte[] buffer, int offset, int length);

        void rfcommClose(long socket);

        long rfcommListen(String name, String uuid, boolean secure, int[] out);

        long rfcommAccept(long server, int timeoutMs, long[] out);

        void rfcommServerClose(long server);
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
        byte[] bytes;
        String[] lines;

        Result(int code, int... ints) {
            this.code = code;
            this.ints = ints;
        }

        Result with(byte[] value) {
            bytes = value;
            return this;
        }

        Result with(String[] value) {
            lines = value;
            return this;
        }

        void write(Parcel out) {
            out.writeInt(code);
            out.writeInt(ints.length);
            for (int i : ints) out.writeInt(i);
            out.writeByteArray(bytes);
            out.writeInt(lines == null ? -1 : lines.length);
            if (lines != null) for (String line : lines) out.writeString(line);
        }

        /** null when the reply is not one. */
        static Result read(Parcel in) {
            int code = in.readInt();
            int count = in.readInt();
            if (count < 0 || count > MAX_RESULT_INTS) return null;
            int[] ints = new int[count];
            for (int i = 0; i < count; i++) ints[i] = in.readInt();
            Result result = new Result(code, ints);
            result.bytes = in.createByteArray();
            if (result.bytes != null && result.bytes.length > MAX_TRANSFER) return null;
            int lines = in.readInt();
            if (lines < -1 || lines > MAX_GATT_LINES) return null;
            if (lines >= 0) {
                result.lines = new String[lines];
                int bytes = 0;
                for (int i = 0; i < lines; i++) {
                    String line = in.readString();
                    if (line == null || line.length() > MAX_GATT_LINE) return null;
                    bytes += wireBytes(line);
                    if (bytes > MAX_GATT_DISCOVERY_BYTES) return null;
                    result.lines[i] = line;
                }
            }
            return result;
        }
    }

    /** The bytes a Parcel lays {@code s} out in: its length, UTF-16 and a terminator, aligned to 4. */
    static int wireBytes(String s) {
        return 4 + ((2 * (s.length() + 1) + 3) & ~3);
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

        /** Its open handles of the kind (guarded by mLock). */
        int count(int kind) {
            int n = 0;
            for (Entry e : entries.values()) if (e.kind == kind) n++;
            return n;
        }

        /** Its handles of the kind still closing (guarded by mLock). */
        int closing(int kind) {
            int n = 0;
            for (Entry e : mClosing) if (e.owner == this && e.kind == kind) n++;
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
        // An RFCOMM socket's bytes read ahead (in reports), and how far the first is taken.
        int buffered;
        int taken;
        /** An RFCOMM socket is connected (or accepted) and its pump runs; its channel. */
        boolean pumping;
        int channel;
        /** A GATT connection's MTU, as its connect and its MTU events reported it. */
        int mtu = GATT_MTU_DEFAULT;
        /** The MTU events its pump took: a connect's MTU is not newer than one of them. */
        long mtuEvents;
        /**
         * The radio's resource that a new opening of the same must wait for while this one
         * closes (a GATT connection's device, a listener's UUID); null for none.
         */
        final String resource;
        /**
         * What a closed handle still waits for (its native close, its worker): while it does,
         * it is in mClosing and counts against the limits.
         */
        int closing;

        Entry(long handle, int kind, Owner owner, String resource) {
            this.handle = handle;
            this.kind = kind;
            this.owner = owner;
            this.resource = resource;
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

    /** A GATT event as the native connection reports it. */
    private static final class GattEvent {
        final int type;
        final int attribute;
        final int value;
        final byte[] data;

        GattEvent(int type, int attribute, int value, byte[] data) {
            this.type = type;
            this.attribute = attribute;
            this.value = value;
            this.data = data;
        }
    }

    /** A connection a listener accepted: its socket's handle, the remote device, the channel. */
    private static final class Accepted {
        final long handle;
        final long remote;
        final long channel;

        Accepted(long handle, long remote, long channel) {
            this.handle = handle;
            this.remote = remote;
            this.channel = channel;
        }
    }

    private final Radio mRadio;
    private final Callers mCallers;
    private final Object mLock = new Object();
    private final Map<Integer, Owner> mOwners = new HashMap<>();
    private final Map<Long, Entry> mEntries = new HashMap<>();
    /**
     * Closed handles whose native close or worker has not finished: they still count against
     * the limits, and an opening of the same resource waits for them.
     */
    private final Set<Entry> mClosing = new HashSet<>();
    /** {@link #CLOSES_GIVE_UP_MS}; tests shorten it. */
    volatile int closesGiveUpMs = CLOSES_GIVE_UP_MS;
    private long mNextHandle = 1;
    // The adapter as a worker last read it, and when a failed reading may be tried again
    // (guarded by mLock).
    private AdapterInfo mAdapter;
    private long mAdapterAt;
    private boolean mAdapterReading;
    private long mAdapterRetryAt;
    /** A handle's worker, a reading of the adapter: at most one per handle, and one reading. */
    private final ExecutorService mWorkers = new ThreadPoolExecutor(0, Integer.MAX_VALUE, 30,
            TimeUnit.SECONDS, new SynchronousQueue<>(), r -> {
                Thread t = new Thread(r, "gesher-bt-broker");
                t.setDaemon(true);
                return t;
            });
    /**
     * Native closes, on {@link #CLOSE_THREADS} threads; those waiting are bounded by the
     * handles, since a closing one still counts.
     */
    private final ThreadPoolExecutor mClosers = new ThreadPoolExecutor(CLOSE_THREADS,
            CLOSE_THREADS, 30, TimeUnit.SECONDS, new LinkedBlockingQueue<>(), r -> {
                Thread t = new Thread(r, "gesher-bt-broker-close");
                t.setDaemon(true);
                return t;
            });

    /** A null {@code callers} trusts every caller (tests). */
    public BluetoothBroker(Radio radio, Callers callers) {
        super(DESCRIPTOR);
        mRadio = radio;
        mCallers = callers;
        mClosers.allowCoreThreadTimeOut(true);
        mAdapterRetryAt = System.nanoTime() / 1_000_000;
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
                    AdapterInfo a = cachedAdapter();
                    reply.writeNoException();
                    if (a == null) {
                        reply.writeBoolean(false);  // being read: ask again
                        return true;
                    }
                    // getName() needs BLUETOOTH_CONNECT (BLUETOOTH below 31); the features none.
                    String name = mayConnect() ? a.name : "";
                    reply.writeBoolean(true);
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
                    pull(handle, data, reply);
                    return true;
                }
                case CLOSE: {
                    long handle = data.readLong();
                    Entry e = entry(handle);
                    if (e != null) close(e);
                    reply.writeNoException();
                    return true;
                }
                case SUBMIT: {
                    long handle = data.readLong();
                    int op = data.readInt();
                    Entry e = entry(handle);
                    if (e == null) {
                        reply.writeNoException();
                        reply.writeBoolean(false);
                        return true;
                    }
                    long ticket = submit(e, operation(e, op, data));
                    reply.writeNoException();
                    reply.writeBoolean(ticket >= 0);
                    reply.writeLong(Math.max(ticket, 0));
                    return true;
                }
                case QUERY: {
                    long handle = data.readLong();
                    int what = data.readInt();
                    if (what != QUERY_GATT_MTU && what != QUERY_RFCOMM_AVAILABLE) {
                        throw new IllegalArgumentException("no such question: " + what);
                    }
                    Entry e = entry(handle);
                    long nat;
                    synchronized (mLock) {
                        nat = e == null ? 0 : e.nat;
                    }
                    reply.writeNoException();
                    if (e == null || nat == 0) {
                        reply.writeBoolean(false);
                        return true;
                    }
                    if (what == QUERY_GATT_MTU && e.kind == KIND_GATT) {
                        int mtu;
                        synchronized (mLock) {
                            mtu = e.mtu;
                        }
                        reply.writeBoolean(true);
                        reply.writeInt(mtu);
                        return true;
                    }
                    if (what == QUERY_RFCOMM_AVAILABLE && e.kind == KIND_RFCOMM) {
                        int buffered;
                        synchronized (mLock) {
                            buffered = e.buffered;
                        }
                        reply.writeBoolean(true);
                        reply.writeInt(buffered);
                        return true;
                    }
                    reply.writeBoolean(false);  // a question for another kind of handle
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

    // --- the adapter ----------------------------------------------------------------------

    /**
     * The adapter as a worker last read it, also when that reading is older than {@link
     * #ADAPTER_MAX_AGE_MS}: then a worker reads it again (one at a time, and not within
     * {@link #ADAPTER_FAILED_RETRY_MS} of a failed reading), so that no binder thread waits
     * for the radio. Null only before the first reading.
     */
    private AdapterInfo cachedAdapter() {
        AdapterInfo a;
        synchronized (mLock) {
            a = mAdapter;
            long now = System.nanoTime() / 1_000_000;
            if (a != null && now - mAdapterAt <= ADAPTER_MAX_AGE_MS) return a;
            if (mAdapterReading || now - mAdapterRetryAt < 0) return a;
            mAdapterReading = true;
        }
        try {
            mWorkers.execute(this::readAdapter);
        } catch (RuntimeException | Error x) {
            synchronized (mLock) {
                mAdapterReading = false;
            }
            throw x;
        }
        return a;
    }

    private void readAdapter() {
        AdapterInfo a = null;
        try {
            a = mRadio.adapter();
        } catch (RuntimeException x) {
            Log.w(TAG, "could not read the adapter", x);
        } finally {
            synchronized (mLock) {
                mAdapterReading = false;
                long now = System.nanoTime() / 1_000_000;
                if (a != null) {
                    mAdapter = a;
                    mAdapterAt = now;
                } else {
                    // A failed reading: the last good one (if any) still answers meanwhile.
                    mAdapterRetryAt = now + ADAPTER_FAILED_RETRY_MS;
                }
            }
        }
    }

    /** Forgets the adapter's reading (tests change their radio's). */
    void invalidateAdapter() {
        synchronized (mLock) {
            mAdapter = null;
            mAdapterRetryAt = System.nanoTime() / 1_000_000;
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
        if (!entries.isEmpty()) {
            Log.i(TAG, "process " + owner.pid + " " + why + ": closing its " + entries.size()
                    + " Bluetooth handle(s)");
        }
        // The handles first, so that nothing keeps them open (no handle of a gone owner is
        // made after the snapshot: open() and the accept pump check owner.gone).
        for (Entry e : entries) close(e);
        try {
            owner.sink.unlinkToDeath(owner, 0);
        } catch (RuntimeException x) {
            // NoSuchElementException: the sink died, and its link went with it.
        }
    }

    /** Handles of the uid's processes in {@code entries} (guarded by mLock). */
    private static int handlesOf(int uid, Iterable<Entry> entries) {
        int n = 0;
        for (Entry e : entries) if (e.owner.uid == uid) n++;
        return n;
    }

    /**
     * Whether the owner may have one more handle of the kind (guarded by mLock): 0;
     * E_TOO_MANY when its process's, its app's (uid's) or every app's open handles are at
     * their limit; E_CLOSING when they are only with the handles still closing, which count
     * until their native close has finished (the place frees then).
     */
    private int room(Owner owner, int kind, int limit) {
        int process = owner.count(kind);
        int app = handlesOf(owner.uid, mEntries.values());
        if (process >= limit || app >= MAX_HANDLES_PER_UID || mEntries.size() >= MAX_HANDLES) {
            return E_TOO_MANY;
        }
        if (process + owner.closing(kind) >= limit
                || app + handlesOf(owner.uid, mClosing) >= MAX_HANDLES_PER_UID
                || mEntries.size() + mClosing.size() >= MAX_HANDLES) {
            return E_CLOSING;
        }
        return 0;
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
        String resource = null;
        switch (kind) {
            case KIND_SCAN: {
                boolean active = data.readBoolean();
                // As BluetoothLeScanner.startScan: BLUETOOTH_SCAN, or BLUETOOTH_ADMIN below 31.
                require(SCAN, ADMIN);
                limit = MAX_SCANS_PER_APP;
                opening = (e, nat) -> {
                    int[] hr = new int[1];
                    long scan = mRadio.scanStart(active, hr);
                    return opened(e, scan, new Result(hr[0], scan != 0 ? 1 : 0), true);
                };
                break;
            }
            case KIND_GATT: {
                long address = address(data.readLong());
                int addressType = data.readInt();
                if (addressType < 0 || addressType > 0xFFFF) {
                    throw new IllegalArgumentException("address type " + addressType);
                }
                // As BluetoothDevice.connectGatt: BLUETOOTH_CONNECT, or BLUETOOTH below 31.
                require(CONNECT, LEGACY);
                limit = MAX_GATT_PER_APP;
                resource = "gatt " + Long.toHexString(address);
                opening = (e, nat) -> {
                    // After a closing connection to the device: its session goes first.
                    int busy = afterCloses(e, E_ABORT);
                    if (busy != 0) return new Result(busy, 0);
                    int[] hr = new int[1];
                    long gatt = mRadio.gattOpen(address, addressType, hr);
                    return opened(e, gatt, new Result(hr[0], gatt != 0 ? 1 : 0), true);
                };
                break;
            }
            case KIND_RFCOMM: {
                long address = address(data.readLong());
                String uuid = data.readString();
                int channel = data.readInt();
                boolean secure = data.readBoolean();
                if (channel < -1 || channel > MAX_RFCOMM_CHANNEL) {
                    throw new IllegalArgumentException("channel " + channel);
                }
                // As BluetoothSocket.connect: BLUETOOTH_CONNECT, or BLUETOOTH below 31.
                require(CONNECT, LEGACY);
                // As the native: a UUID it cannot parse is E_INVALIDARG (none: by channel).
                if (uuid != null && !isUuid(uuid)) return new long[] {0, 0, E_INVALIDARG};
                limit = MAX_SOCKETS_PER_APP;
                opening = (e, nat) -> {
                    int[] hr = new int[1];
                    long socket = mRadio.rfcommOpen(address, uuid, channel, secure, hr);
                    // The socket's pump starts once it is connected.
                    return opened(e, socket, new Result(hr[0], socket != 0 ? 1 : 0), false);
                };
                break;
            }
            case KIND_LISTENER: {
                String name = data.readString();
                String uuid = data.readString();
                boolean secure = data.readBoolean();
                if (name == null) name = "";
                if (name.length() > MAX_SERVICE_NAME) throw new IllegalArgumentException("name");
                // As listenUsingRfcommWithServiceRecord: BLUETOOTH_CONNECT, or BLUETOOTH below 31.
                require(CONNECT, LEGACY);
                // As the native: no UUID, or one it cannot parse, is E_INVALIDARG.
                if (uuid == null || !isUuid(uuid)) return new long[] {0, 0, E_INVALIDARG};
                limit = MAX_LISTENERS_PER_APP;
                resource = "listener " + uuid.toLowerCase(Locale.ROOT);
                String serviceName = name;
                opening = (e, nat) -> {
                    // After a closing listener of the UUID: its SDP record goes first.
                    int busy = afterCloses(e, E_ABORT);
                    if (busy != 0) return new Result(busy, 0, 0);
                    int[] out = new int[2];
                    long server = mRadio.rfcommListen(serviceName, uuid, secure, out);
                    return opened(e, server, new Result(out[0], server != 0 ? 1 : 0, out[1]), true);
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
            int room = room(owner, kind, limit);
            if (room == E_CLOSING) return new long[] {0, 0, E_CLOSING};  // the app asks again
            if (room != 0) {
                Log.w(TAG, "process " + pid + " (uid " + uid + ") has too many Bluetooth handles"
                        + " (kind " + kind + ")");
                return new long[] {0, 0, E_TOO_MANY};
            }
            e = new Entry(mNextHandle++, kind, owner, resource);
            mEntries.put(e.handle, e);
            owner.entries.put(e.handle, e);
        }
        long ticket = submit(e, opening);
        if (ticket <= 0) return new long[] {0, 0, E_ABORT};
        return new long[] {e.handle, ticket, 0};
    }

    private static long address(long address) {
        if (address < 0 || address > 0xFFFFFFFFFFFFL) {
            throw new IllegalArgumentException("not a Bluetooth address");
        }
        return address;
    }

    private static int attribute(int handle) {
        if (handle < 0 || handle > 0xFFFF) throw new IllegalArgumentException("attribute " + handle);
        return handle;
    }

    /** SUBMIT's operation on {@code e}, its arguments read and checked, the caller's too. */
    private Op operation(Entry e, int op, Parcel data) {
        switch (e.kind) {
            case KIND_GATT:
                // Each of BluetoothGatt's requests needs BLUETOOTH_CONNECT (BLUETOOTH below 31).
                require(CONNECT, LEGACY);
                return gattOperation(op, data);
            case KIND_RFCOMM:
                // A socket's own streams need no permission, as an Android socket's fd.
                return rfcommOperation(op, data);
            default:
                throw new IllegalArgumentException("no operation " + op + " on kind " + e.kind);
        }
    }

    private Op gattOperation(int op, Parcel data) {
        switch (op) {
            case OP_GATT_CONNECT: {
                int timeout = Math.max(0, Math.min(data.readInt(), MAX_GATT_CONNECT_MS));
                return (e, nat) -> {
                    if (nat == 0) return new Result(E_HANDLE, GATT_MTU_DEFAULT);
                    // After a closing connection to the device, as its opening (a connect's
                    // answer is an HRESULT: E_ABORT when the closes did not end).
                    int busy = afterCloses(e, E_HANDLE);
                    if (busy != 0) return new Result(busy, GATT_MTU_DEFAULT);
                    int[] mtu = {GATT_MTU_DEFAULT};
                    long events;
                    synchronized (mLock) {
                        events = e.mtuEvents;
                    }
                    int hr = mRadio.gattConnect(nat, timeout, mtu);
                    if (hr >= 0) {
                        synchronized (mLock) {
                            // An MTU event the pump took meanwhile is newer than the connect's.
                            if (e.mtuEvents == events) e.mtu = mtu[0];
                        }
                    }
                    return new Result(hr, mtu[0]);
                };
            }
            case OP_GATT_DISCOVER:
                return (e, nat) -> {
                    if (nat == 0) return new Result(GATT_FAILURE).with(new String[0]);
                    int[] status = {GATT_FAILURE};
                    String[] lines = mRadio.gattDiscover(nat, status);
                    if (lines == null) lines = new String[0];
                    if (lines.length > MAX_GATT_LINES) {
                        Log.w(TAG, "a GATT database of " + lines.length + " attributes: the first "
                                + MAX_GATT_LINES + " go to the app");
                        lines = java.util.Arrays.copyOf(lines, MAX_GATT_LINES);
                    }
                    int bytes = 0;
                    for (int i = 0; i < lines.length; i++) {
                        if (lines[i] == null || lines[i].length() > MAX_GATT_LINE) lines[i] = "";
                        bytes += wireBytes(lines[i]);
                        if (bytes > MAX_GATT_DISCOVERY_BYTES) {
                            Log.w(TAG, "a GATT database of " + lines.length + " attributes: the first "
                                    + i + " fit in a reply and go to the app");
                            lines = java.util.Arrays.copyOf(lines, i);
                            break;
                        }
                    }
                    return new Result(status[0]).with(lines);
                };
            case OP_GATT_READ: {
                int kind = data.readInt();
                int handle = attribute(data.readInt());
                return (e, nat) -> {
                    if (nat == 0) return new Result(GATT_FAILURE);
                    int[] status = {GATT_FAILURE};
                    byte[] value = mRadio.gattRead(nat, kind, handle, status);
                    if (value != null && value.length > MAX_GATT_VALUE) {
                        return new Result(GATT_FAILURE);
                    }
                    return new Result(status[0]).with(status[0] == 0 ? value : null);
                };
            }
            case OP_GATT_WRITE: {
                int kind = data.readInt();
                int handle = attribute(data.readInt());
                byte[] value = data.createByteArray();
                boolean withResponse = data.readBoolean();
                if (value != null && value.length > MAX_GATT_VALUE) {
                    throw new IllegalArgumentException("a value of " + value.length + " bytes");
                }
                return (e, nat) -> nat == 0 ? new Result(GATT_FAILURE)
                        : new Result(mRadio.gattWrite(nat, kind, handle, value, withResponse));
            }
            case OP_GATT_NOTIFY: {
                int handle = attribute(data.readInt());
                int mode = data.readInt();
                return (e, nat) -> nat == 0 ? new Result(GATT_FAILURE)
                        : new Result(mRadio.gattNotify(nat, handle, mode));
            }
            case OP_GATT_PHY:
                return (e, nat) -> {
                    if (nat == 0) return new Result(GATT_FAILURE, 0, 0);
                    int[] phy = new int[2];
                    int status = mRadio.gattPhy(nat, phy);
                    return new Result(status, phy[0], phy[1]);
                };
            default:
                throw new IllegalArgumentException("no GATT operation " + op);
        }
    }

    private Op rfcommOperation(int op, Parcel data) {
        switch (op) {
            case OP_RFCOMM_CONNECT:
                return (e, nat) -> {
                    if (nat == 0) return new Result(E_ABORT, 0);
                    synchronized (mLock) {
                        // Connected or accepted already: S_OK and its channel, as Windows'
                        // Connect() answers then; its one pump runs.
                        if (e.pumping) return new Result(0, e.channel);
                    }
                    int[] channel = new int[1];
                    int hr = mRadio.rfcommConnect(nat, channel);
                    if (hr >= 0) {
                        boolean start;
                        synchronized (mLock) {
                            start = !e.closed;
                            if (start) {
                                e.pumping = true;
                                e.channel = channel[0];
                            }
                        }
                        if (start) startPump(e, nat);
                    }
                    return new Result(hr, channel[0]);
                };
            case OP_RFCOMM_WRITE: {
                byte[] bytes = data.createByteArray();
                if (bytes == null || bytes.length > MAX_TRANSFER) {
                    throw new IllegalArgumentException("a write of " + (bytes == null ? -1 : bytes.length));
                }
                return (e, nat) -> new Result(nat == 0 ? WSAENOTCONN
                        : mRadio.rfcommWrite(nat, bytes, 0, bytes.length));
            }
            default:
                throw new IllegalArgumentException("no RFCOMM operation " + op);
        }
    }

    /**
     * An opening's end: the native handle is the entry's, and its pump starts; or, when the
     * entry was closed meanwhile, the native handle closes at once.
     */
    private Result opened(Entry e, long nat, Result result, boolean pump) {
        if (nat == 0) return result;
        boolean closed;
        synchronized (mLock) {
            closed = e.closed;
            if (closed) {
                e.closing++;  // its native close, as close()'s (it is closing: its worker runs)
            } else {
                e.nat = nat;
            }
        }
        if (closed) {
            closeLater(e, nat);
            return result;
        }
        if (pump) startPump(e, nat);
        return result;
    }

    /** Whether the natives parse {@code text} as a UUID (bt::ParseGuid: 8-4-4-4-12 hex digits). */
    static boolean isUuid(String text) {
        if (text.length() != 36) return false;
        for (int i = 0; i < 36; i++) {
            char c = text.charAt(i);
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (c != '-') return false;
            } else if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')
                    && !(c >= 'A' && c <= 'F')) {
                return false;
            }
        }
        return true;
    }

    /**
     * Queues {@code op} on the entry's worker: its ticket; 0 when the entry already has
     * {@link #MAX_PENDING_OPS} operations waiting, running or done and not collected; -1
     * when it is closed.
     */
    private long submit(Entry e, Op op) {
        long ticket;
        boolean start;
        synchronized (mLock) {
            if (e.closed) return -1;
            if (e.tickets.size() + (e.running != 0 ? 1 : 0) + e.done.size() >= MAX_PENDING_OPS) {
                return 0;
            }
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
                    // A handle closed while its worker ran waited for it (close()).
                    if (e.closed) closingDone(e);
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

    private void pull(long handle, Parcel data, Parcel reply) {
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
                    int bytes = 0;
                    while (batch.size() < SCAN_BATCH && !e.reports.isEmpty()) {
                        int size = ((Advertisement) e.reports.peek()).data.length + REPORT_OVERHEAD;
                        if (!batch.isEmpty() && bytes + size > MAX_PULL_BYTES) break;
                        bytes += size;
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
            case KIND_GATT: {
                List<GattEvent> batch = new ArrayList<>();
                boolean over;
                synchronized (mLock) {
                    e.armed = true;
                    int bytes = 0;
                    while (batch.size() < GATT_BATCH && !e.reports.isEmpty()) {
                        int size = ((GattEvent) e.reports.peek()).data.length + REPORT_OVERHEAD;
                        if (!batch.isEmpty() && bytes + size > MAX_PULL_BYTES) break;
                        bytes += size;
                        batch.add((GattEvent) e.reports.poll());
                    }
                    over = e.over && e.reports.isEmpty();
                }
                reply.writeNoException();
                reply.writeBoolean(true);
                reply.writeBoolean(over);
                reply.writeInt(batch.size());
                for (GattEvent g : batch) {
                    reply.writeInt(g.type);
                    reply.writeInt(g.attribute);
                    reply.writeInt(g.value);
                    reply.writeByteArray(g.data);
                }
                return;
            }
            case KIND_RFCOMM: {
                int max = Math.max(0, Math.min(data.readInt(), MAX_TRANSFER));
                byte[] out;
                boolean over;
                int ended;
                synchronized (mLock) {
                    e.armed = true;
                    out = new byte[Math.min(max, e.buffered)];
                    int filled = 0;
                    while (filled < out.length) {
                        byte[] head = (byte[]) e.reports.peek();
                        int n = Math.min(head.length - e.taken, out.length - filled);
                        System.arraycopy(head, e.taken, out, filled, n);
                        filled += n;
                        e.taken += n;
                        if (e.taken == head.length) {
                            e.reports.poll();
                            e.taken = 0;
                        }
                    }
                    e.buffered -= out.length;
                    if (out.length > 0) mLock.notifyAll();  // room for the pump
                    over = e.over && e.buffered == 0;
                    ended = e.ended;
                }
                reply.writeNoException();
                reply.writeBoolean(true);
                reply.writeBoolean(over);
                reply.writeInt(ended);
                reply.writeByteArray(out);
                return;
            }
            case KIND_LISTENER: {
                List<Accepted> batch = new ArrayList<>();
                boolean over;
                int ended;
                synchronized (mLock) {
                    e.armed = true;
                    while (!e.reports.isEmpty()) batch.add((Accepted) e.reports.poll());
                    if (!batch.isEmpty()) mLock.notifyAll();  // room for the pump
                    over = e.over;
                    ended = e.ended;
                }
                reply.writeNoException();
                reply.writeBoolean(true);
                reply.writeInt(over ? (ended != 0 ? ended : E_ABORT) : 0);
                reply.writeInt(batch.size());
                for (Accepted a : batch) {
                    reply.writeLong(a.handle);
                    reply.writeLong(a.remote);
                    reply.writeLong(a.channel);
                }
                return;
            }
            default:
                reply.writeNoException();
                reply.writeBoolean(false);
        }
    }

    /**
     * Closes a handle: at once for the app (no transaction knows it), and its native handle on
     * one of {@link #mClosers}, since a native close may wait (WinRT's Close under the
     * connection's lock, the watcher's Stop, the listener's SDP record); CLOSE answers at once.
     * It still ends a connect or a read waiting on the native handle. Until the native close
     * and the handle's worker have finished, it counts against the limits and an opening of
     * the same resource waits for it.
     */
    private void close(Entry e) {
        long nat;
        List<Entry> accepted = new ArrayList<>();
        synchronized (mLock) {
            if (e.closed) return;
            e.closed = true;
            mEntries.remove(e.handle);
            e.owner.entries.remove(e.handle);
            nat = e.nat;
            e.nat = 0;
            if (e.kind == KIND_LISTENER) {
                // Connections it accepted that the app never took close with it.
                for (Object o : e.reports) {
                    Entry child = mEntries.get(((Accepted) o).handle);
                    if (child != null) accepted.add(child);
                }
            }
            e.reports.clear();
            e.buffered = 0;
            e.done.clear();
            // An opening still running on its worker closes its native handle (opened()).
            if (nat != 0) e.closing++;
            if (e.working) e.closing++;
            if (e.closing > 0) mClosing.add(e);
            mLock.notifyAll();
        }
        if (nat != 0) closeLater(e, nat);
        for (Entry child : accepted) close(child);
    }

    /** Closes a closed handle's native handle on one of {@link #mClosers}, then {@link #closingDone}. */
    private void closeLater(Entry e, long nat) {
        int kind = e.kind;
        mClosers.execute(() -> {
            try {
                closeNative(kind, nat);
            } catch (RuntimeException x) {
                Log.w(TAG, "a Bluetooth handle did not close", x);
            } finally {
                synchronized (mLock) {
                    closingDone(e);
                }
            }
        });
    }

    /** One of what a closed handle waited for has finished (with mLock held). */
    private void closingDone(Entry e) {
        if (--e.closing == 0 && mClosing.remove(e)) mLock.notifyAll();
    }

    /** Whether a closed handle of the resource is still closing (guarded by mLock). */
    private boolean closing(String resource) {
        for (Entry c : mClosing) if (resource.equals(c.resource)) return true;
        return false;
    }

    /**
     * On the entry's worker: waits until no closed handle of its resource is still closing,
     * so that a listener's SDP record or a device's GATT session is gone before the same is
     * opened again. 0 when it may go on; {@code closed} when the entry closed meanwhile;
     * E_ABORT, as a busy radio's, when the closes have not ended within {@link
     * #closesGiveUpMs}.
     */
    private int afterCloses(Entry e, int closed) {
        if (e.resource == null) return 0;
        long end = System.nanoTime() / 1_000_000 + closesGiveUpMs;
        synchronized (mLock) {
            while (!e.closed && closing(e.resource)) {
                long left = end - System.nanoTime() / 1_000_000;
                if (left <= 0) {
                    Log.w(TAG, "a closed " + e.resource + " did not close within " + closesGiveUpMs
                            + " ms: process " + e.owner.pid + "'s use of it gave up");
                    return E_ABORT;
                }
                try {
                    mLock.wait(Math.min(left, PUMP_WAIT_MS));
                } catch (InterruptedException x) {
                    Thread.currentThread().interrupt();
                    return closed;
                }
            }
            return e.closed ? closed : 0;
        }
    }

    private void closeNative(int kind, long nat) {
        switch (kind) {
            case KIND_SCAN:
                mRadio.scanStop(nat);
                break;
            case KIND_GATT:
                mRadio.gattClose(nat);
                break;
            case KIND_RFCOMM:
                mRadio.rfcommClose(nat);
                break;
            case KIND_LISTENER:
                mRadio.rfcommServerClose(nat);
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
            // Only its death ends the process's handles; a ring that failed otherwise is lost,
            // and the app looks again within LOOK_AGAIN_MS.
            if (x instanceof DeadObjectException || !sink.isBinderAlive()) {
                drop(e.owner, "cannot be reached");
            }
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
            case KIND_GATT:
                pump = () -> gattPump(e, nat);
                break;
            case KIND_RFCOMM:
                pump = () -> rfcommPump(e, nat);
                break;
            case KIND_LISTENER:
                pump = () -> acceptPump(e, nat);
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

    private void gattPump(Entry e, long nat) {
        int[] meta = new int[3];
        while (!closed(e)) {
            meta[0] = 0;
            byte[] data = mRadio.gattNext(nat, PUMP_WAIT_MS, meta);
            if (meta[0] == 0) continue;  // the wait ended
            if (data != null && data.length > MAX_GATT_VALUE) continue;
            boolean last = meta[0] == EVENT_CLOSED;
            synchronized (mLock) {
                if (e.closed) return;
                if (meta[0] == EVENT_MTU) {
                    e.mtu = meta[2];
                    e.mtuEvents++;
                }
                if (e.reports.size() >= GATT_QUEUE) e.reports.poll();
                e.reports.add(new GattEvent(meta[0], meta[1], meta[2], data == null ? new byte[0] : data));
                if (last) e.over = true;
            }
            ring(e);
            if (last) return;
        }
    }

    /** Waits (with mLock held) until {@code room} is true or the entry closes; false: closed. */
    private boolean waitForRoom(Entry e, java.util.function.BooleanSupplier room) {
        while (!e.closed && !room.getAsBoolean()) {
            try {
                mLock.wait(PUMP_WAIT_MS);
            } catch (InterruptedException x) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
        return !e.closed;
    }

    /**
     * Reads a connected socket ahead of the app, up to {@link #RFCOMM_BUFFER} bytes; then it
     * waits for the app to read, so that the peer's flow control holds as with the socket's
     * own buffer. A read's end (0, or a negated Winsock error) ends the pump.
     */
    private void rfcommPump(Entry e, long nat) {
        byte[] chunk = new byte[RFCOMM_CHUNK];
        for (;;) {
            int room;
            synchronized (mLock) {
                if (!waitForRoom(e, () -> e.buffered < RFCOMM_BUFFER)) return;
                room = RFCOMM_BUFFER - e.buffered;
            }
            int n = mRadio.rfcommRead(nat, chunk, 0, Math.min(room, chunk.length));
            synchronized (mLock) {
                if (e.closed) return;
                if (n > 0) {
                    e.reports.add(java.util.Arrays.copyOf(chunk, n));
                    e.buffered += n;
                } else {
                    e.over = true;
                    e.ended = n;
                }
            }
            ring(e);
            if (n <= 0) return;
        }
    }

    /**
     * Accepts a listener's connections ahead of the app, up to {@link #ACCEPT_QUEUE}; each is
     * a socket handle of the listener's process, read by its own pump at once.
     */
    private void acceptPump(Entry e, long nat) {
        long[] out = new long[3];
        for (;;) {
            synchronized (mLock) {
                if (!waitForRoom(e, () -> e.reports.size() < ACCEPT_QUEUE)) return;
            }
            out[0] = 0;
            long socket = mRadio.rfcommAccept(nat, PUMP_WAIT_MS, out);
            if (socket == 0) {
                if ((int) out[0] == ACCEPT_TIMED_OUT) continue;
                synchronized (mLock) {
                    if (e.closed) return;
                    e.over = true;
                    e.ended = (int) out[0];
                }
                ring(e);
                return;
            }
            Entry child = null;
            boolean closed;
            boolean gaveUp = false;
            synchronized (mLock) {
                // A gone owner's handles are being closed: none is added (drop() would miss it).
                closed = e.closed || e.owner.gone;
                int room = closed ? E_TOO_MANY : room(e.owner, KIND_RFCOMM, MAX_SOCKETS_PER_APP);
                // Only closing handles hold the place: wait for their closes (this pump's own
                // thread; the peer waits meanwhile), for up to closesGiveUpMs, then refuse the
                // connection as at the limit.
                long end = System.nanoTime() / 1_000_000 + closesGiveUpMs;
                while (room == E_CLOSING) {
                    long left = end - System.nanoTime() / 1_000_000;
                    if (left <= 0) {
                        gaveUp = true;
                        room = E_TOO_MANY;
                        break;
                    }
                    try {
                        mLock.wait(Math.min(left, PUMP_WAIT_MS));
                    } catch (InterruptedException x) {
                        Thread.currentThread().interrupt();
                        room = E_TOO_MANY;
                        break;
                    }
                    closed = e.closed || e.owner.gone;
                    room = closed ? E_TOO_MANY : room(e.owner, KIND_RFCOMM, MAX_SOCKETS_PER_APP);
                }
                if (!closed && room == 0) {
                    child = new Entry(mNextHandle++, KIND_RFCOMM, e.owner, null);
                    child.nat = socket;
                    child.pumping = true;
                    child.channel = (int) out[2];
                    mEntries.put(child.handle, child);
                    e.owner.entries.put(child.handle, child);
                    e.reports.add(new Accepted(child.handle, out[1], out[2]));
                }
            }
            if (child == null) {
                if (gaveUp) {
                    Log.w(TAG, "process " + e.owner.pid + "'s closed Bluetooth handles did not close"
                            + " within " + closesGiveUpMs + " ms: a connection was refused");
                } else if (!closed) {
                    Log.w(TAG, "process " + e.owner.pid + " has too many Bluetooth handles: "
                            + "a connection was refused");
                }
                mRadio.rfcommClose(socket);
                if (closed) return;
                continue;
            }
            startPump(child, socket);
            ring(e);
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

        /**
         * A transaction failed: the service is lost only when it died. Another failure (a
         * TransactionTooLargeException, the binder buffer full) fails that call alone, as a
         * DeadObjectException does while the service still answers a ping (a transaction
         * binder refused, the service alive).
         *
         * <p>A lost reply may leave what the call made at the service: an OPEN's handle (this
         * process never learnt it) or a SUBMIT's result (it counts against the handle's
         * {@link #MAX_PENDING_OPS} until the handle closes). Both go when the process dies or
         * attaches again.
         */
        private static void failed(IBinder b, int code, RemoteException e) {
            if (!b.isBinderAlive() || (e instanceof DeadObjectException && !b.pingBinder())) {
                lost(b);
            } else {
                Log.w(TAG, NAME + " transaction " + code + " failed: " + e);
            }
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
                failed(b, ATTACH, e);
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

        /**
         * Waits for a ring after {@code seen} (or a close), up to {@code ms}. As the natives'
         * waits, the thread's interrupt does not end it (its callers would ask the service
         * again at once, over and over: BluetoothGatt's close() interrupts a connect's
         * thread); the interrupt stays set for the thread when it returns.
         */
        private static void await(Stream s, long seen, long ms) {
            long end = System.nanoTime() / 1_000_000 + ms;
            boolean interrupted = false;
            try {
                synchronized (s) {
                    while (s.gen == seen && !s.closed) {
                        long left = end - System.nanoTime() / 1_000_000;
                        if (left <= 0) return;
                        try {
                            s.wait(left);
                        } catch (InterruptedException e) {
                            interrupted = true;
                        }
                    }
                }
            } finally {
                if (interrupted) Thread.currentThread().interrupt();
            }
        }

        /** Sleeps {@code ms} as {@link #await} waits: through the thread's interrupt, kept set. */
        private static void pause(long ms) {
            long end = System.nanoTime() / 1_000_000 + ms;
            boolean interrupted = false;
            for (;;) {
                long left = end - System.nanoTime() / 1_000_000;
                if (left <= 0) break;
                try {
                    Thread.sleep(left);
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            }
            if (interrupted) Thread.currentThread().interrupt();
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
                failed(b, code, e);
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
            long end = System.nanoTime() / 1_000_000 + CLOSING_WAIT_MS;
            long[] opened;
            for (;;) {
                opened = call(b, OPEN, p -> {
                    p.writeInt(kind);
                    args.write(p);
                }, r -> new long[] {r.readLong(), r.readLong(), r.readInt()}, null);
                if (opened == null || opened[2] != E_CLOSING) break;
                // Only handles still closing hold the place: it frees once they have closed.
                if (System.nanoTime() / 1_000_000 >= end) {
                    opened[2] = E_TOO_MANY;
                    break;
                }
                pause(ASK_AGAIN_MS);
            }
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
                close(handle);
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
            List<Long> accepted = new ArrayList<>();
            synchronized (s) {
                // A listener's connections pulled but not taken by accept(): the service
                // closed those it still held; these are the app's, and close with it.
                for (Object o : s.local) if (o instanceof Accepted) accepted.add(((Accepted) o).handle);
                s.local.clear();
            }
            IBinder b = attachedService();
            if (b == null) return;
            call(b, CLOSE, p -> p.writeLong(handle), r -> Boolean.TRUE, Boolean.FALSE);
            for (long child : accepted) {
                call(b, CLOSE, p -> p.writeLong(child), r -> Boolean.TRUE, Boolean.FALSE);
            }
        }

        /**
         * The adapter as the system server reads it; null when it could not be asked, or had
         * no reading within {@link #ADAPTER_WAIT_MS}. While the service has no reading yet
         * this thread asks again every {@link #ASK_AGAIN_MS} (the service's binder threads
         * do not wait).
         */
        public static AdapterInfo adapter() {
            IBinder b = service();
            if (b == null) return null;
            long end = System.nanoTime() / 1_000_000 + ADAPTER_WAIT_MS;
            for (;;) {
                AdapterInfo[] got = call(b, ADAPTER, p -> { }, r -> {
                    if (!r.readBoolean()) return new AdapterInfo[1];  // being read
                    boolean present = r.readBoolean();
                    boolean on = r.readBoolean();
                    String name = r.readString();
                    int flags = r.readInt();
                    int maxAdv = r.readInt();
                    if (name == null || name.length() > MAX_NAME_CHARS || maxAdv < 0) return null;
                    return new AdapterInfo[] {new AdapterInfo(present, on, name, flags, maxAdv)};
                }, null);
                if (got == null) return null;
                if (got[0] != null) return got[0];
                if (System.nanoTime() / 1_000_000 >= end) {
                    Log.w(TAG, NAME + " had no reading of the adapter within " + ADAPTER_WAIT_MS + " ms");
                    return null;
                }
                pause(ASK_AGAIN_MS);
            }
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
                    int bytes = 0;
                    for (int i = 0; i < count; i++) {
                        long[] m = new long[6];
                        for (int k = 0; k < 5; k++) m[k] = r.readLong();
                        byte[] data = r.createByteArray();
                        if (data == null || data.length > MAX_ADVERTISEMENT_BYTES
                                || m[0] < 0 || m[0] > 0xFFFFFFFFFFFFL) {
                            return null;
                        }
                        bytes += data.length + REPORT_OVERHEAD;
                        if (i > 0 && bytes > MAX_PULL_BYTES) return null;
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
                    close(scan);  // unknown there, or no valid answer: it ends here and there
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

        // --- operations -----------------------------------------------------------------

        /** {@link #operate}'s answer when the handle already has too many operations waiting. */
        private static final Result BUSY = new Result(0);

        /**
         * Runs one operation on the handle's worker in the system server and waits for its
         * result; null when the handle is unknown, closed, or the service refused or could
         * not be asked; {@link #BUSY} when too many operations wait on it.
         */
        private static Result operate(long handle, int op, Writer args) {
            Stream s = stream(handle);
            IBinder b = attachedService();
            if (s == null || b == null) return null;
            long ticket = call(b, SUBMIT, p -> {
                p.writeLong(handle);
                p.writeInt(op);
                args.write(p);
            }, r -> r.readBoolean() ? r.readLong() : -2L, -1L);
            if (ticket == -2) {
                ended(handle, s);
                return null;
            }
            if (ticket < 0) return null;
            if (ticket == 0) return BUSY;
            return result(b, handle, s, ticket);
        }

        /** QUERY's answer; {@code unknown} for an unknown or closed handle. */
        private static int query(long handle, int what, int unknown) {
            Stream s = stream(handle);
            IBinder b = attachedService();
            if (s == null || b == null) return unknown;
            return call(b, QUERY, p -> {
                p.writeLong(handle);
                p.writeInt(what);
            }, r -> r.readBoolean() ? r.readInt() : unknown, unknown);
        }

        // --- GATT ---------------------------------------------------------------------------

        public static long gattOpen(long address, int addressType, int[] hr) {
            return open(KIND_GATT, p -> {
                p.writeLong(address);
                p.writeInt(addressType);
            }, hr, null);
        }

        public static int gattConnect(long gatt, int timeoutMs, int[] mtu) {
            Result r = operate(gatt, OP_GATT_CONNECT, p -> p.writeInt(timeoutMs));
            if (r == null) return E_HANDLE;
            if (r == BUSY) return E_ABORT;
            if (mtu != null && mtu.length > 0 && r.ints.length > 0) mtu[0] = r.ints[0];
            return r.code;
        }

        public static String[] gattDiscover(long gatt, int[] status) {
            Result r = operate(gatt, OP_GATT_DISCOVER, p -> { });
            if (r == null || r == BUSY) {
                status[0] = GATT_FAILURE;
                return new String[0];
            }
            status[0] = r.code;
            return r.lines != null ? r.lines : new String[0];
        }

        public static byte[] gattRead(long gatt, int kind, int handle, int[] status) {
            Result r = operate(gatt, OP_GATT_READ, p -> {
                p.writeInt(kind);
                p.writeInt(handle);
            });
            if (r == null || r == BUSY) {
                status[0] = GATT_FAILURE;
                return null;
            }
            status[0] = r.code;
            if (r.code != 0) return null;
            if (r.bytes != null && r.bytes.length > MAX_GATT_VALUE) {
                status[0] = GATT_FAILURE;
                return null;
            }
            return r.bytes != null ? r.bytes : new byte[0];
        }

        public static int gattWrite(long gatt, int kind, int handle, byte[] value,
                boolean withResponse) {
            if (value != null && value.length > MAX_GATT_VALUE) return GATT_FAILURE;
            Result r = operate(gatt, OP_GATT_WRITE, p -> {
                p.writeInt(kind);
                p.writeInt(handle);
                p.writeByteArray(value);
                p.writeBoolean(withResponse);
            });
            return r == null || r == BUSY ? GATT_FAILURE : r.code;
        }

        public static int gattNotify(long gatt, int handle, int mode) {
            Result r = operate(gatt, OP_GATT_NOTIFY, p -> {
                p.writeInt(handle);
                p.writeInt(mode);
            });
            return r == null || r == BUSY ? GATT_FAILURE : r.code;
        }

        public static int gattMtu(long gatt) {
            return query(gatt, QUERY_GATT_MTU, GATT_MTU_DEFAULT);
        }

        /**
         * As nativeGattNext: the next event's data (meta: type, attribute, value), null with
         * type 0 when none came within {@code timeoutMs}, and EVENT_CLOSED once the
         * connection is closed or unknown.
         */
        public static byte[] gattNext(long gatt, int timeoutMs, int[] meta) {
            Stream s = stream(gatt);
            long end = System.nanoTime() / 1_000_000 + Math.max(timeoutMs, 0);
            for (;;) {
                long seen;
                if (s != null) {
                    synchronized (s) {
                        Object next = s.local.poll();
                        if (next != null) {
                            GattEvent g = (GattEvent) next;
                            meta[0] = g.type;
                            meta[1] = g.attribute;
                            meta[2] = g.value;
                            return g.data;
                        }
                        if (s.over || s.closed) s = null;
                        seen = s == null ? 0 : s.gen;
                    }
                } else {
                    seen = 0;
                }
                if (s == null) {
                    meta[0] = EVENT_CLOSED;
                    meta[1] = 0;
                    meta[2] = 0;
                    return new byte[0];
                }
                final Stream stream = s;
                IBinder b = attachedService();
                Boolean known = b == null ? Boolean.FALSE : call(b, PULL, p -> p.writeLong(gatt), r -> {
                    if (!r.readBoolean()) return Boolean.FALSE;
                    boolean over = r.readBoolean();
                    int count = r.readInt();
                    if (count < 0 || count > GATT_BATCH) return null;
                    List<GattEvent> got = new ArrayList<>(count);
                    int bytes = 0;
                    for (int i = 0; i < count; i++) {
                        int type = r.readInt();
                        int attribute = r.readInt();
                        int value = r.readInt();
                        byte[] data = r.createByteArray();
                        if (type < 1 || type > EVENT_CLOSED || data == null
                                || data.length > MAX_GATT_VALUE) {
                            return null;
                        }
                        bytes += data.length + REPORT_OVERHEAD;
                        if (i > 0 && bytes > MAX_PULL_BYTES) return null;
                        got.add(new GattEvent(type, attribute, value, data));
                    }
                    synchronized (stream) {
                        stream.local.addAll(got);
                        if (over) stream.over = true;
                    }
                    return Boolean.TRUE;
                }, Boolean.FALSE);
                if (!known) {
                    close(gatt);
                    continue;
                }
                synchronized (stream) {
                    if (!stream.local.isEmpty() || stream.over) continue;
                }
                long left = end - System.nanoTime() / 1_000_000;
                if (left <= 0) {
                    meta[0] = 0;
                    return null;
                }
                await(stream, seen, Math.min(left, LOOK_AGAIN_MS));
            }
        }

        public static int gattPhy(long gatt, int[] phy) {
            Result r = operate(gatt, OP_GATT_PHY, p -> { });
            if (r == null || r == BUSY) return GATT_FAILURE;
            if (r.ints.length >= 2) {
                phy[0] = r.ints[0];
                phy[1] = r.ints[1];
            }
            return r.code;
        }

        public static void gattClose(long gatt) {
            close(gatt);
        }

        // --- RFCOMM -------------------------------------------------------------------------

        public static long rfcommOpen(long address, String uuid, int channel, boolean secure,
                int[] hr) {
            return open(KIND_RFCOMM, p -> {
                p.writeLong(address);
                p.writeString(uuid);
                p.writeInt(channel);
                p.writeBoolean(secure);
            }, hr, null);
        }

        /** As nativeRfcommConnect: blocks until connected or closed (from another thread). */
        public static int rfcommConnect(long socket, int[] channel) {
            Result r = operate(socket, OP_RFCOMM_CONNECT, p -> { });
            if (r == null || r == BUSY) return E_ABORT;
            if (r.code >= 0 && channel != null && channel.length > 0 && r.ints.length > 0) {
                channel[0] = r.ints[0];
            }
            return r.code;
        }

        /**
         * As nativeRfcommRead: blocks until bytes come (their count), or the connection ends
         * (0, or a negated Winsock error); 0 for an unknown or closed handle.
         */
        public static int rfcommRead(long socket, byte[] buffer, int offset, int length) {
            Stream s = stream(socket);
            if (s == null) return 0;
            int max = Math.min(length, MAX_TRANSFER);
            if (max <= 0) return 0;
            for (;;) {
                long seen;
                synchronized (s) {
                    if (s.over) return s.ended;
                    if (s.closed) return 0;
                    seen = s.gen;
                }
                IBinder b = attachedService();
                int[] got = b == null ? null : call(b, PULL, p -> {
                    p.writeLong(socket);
                    p.writeInt(max);
                }, r -> {
                    if (!r.readBoolean()) return new int[] {-1};
                    boolean over = r.readBoolean();
                    int ended = r.readInt();
                    byte[] bytes = r.createByteArray();
                    if (bytes == null || bytes.length > max || ended > 0) return null;
                    System.arraycopy(bytes, 0, buffer, offset, bytes.length);
                    if (bytes.length == 0 && over) {
                        synchronized (s) {
                            s.over = true;
                            s.ended = ended;
                        }
                    }
                    return new int[] {bytes.length};
                }, null);
                if (got == null || got[0] < 0) {
                    close(socket);
                    return 0;
                }
                if (got[0] > 0) return got[0];
                synchronized (s) {
                    if (s.over) return s.ended;
                }
                await(s, seen, LOOK_AGAIN_MS);
            }
        }

        /** As nativeRfcommWrite: the bytes written, or a negated Winsock error. */
        public static int rfcommWrite(long socket, byte[] buffer, int offset, int length) {
            if (stream(socket) == null) return WSAENOTCONN;
            int done = 0;
            while (done < length) {
                int n = Math.min(length - done, MAX_TRANSFER);
                final int from = offset + done;
                Result r = operate(socket, OP_RFCOMM_WRITE, p -> p.writeByteArray(buffer, from, n));
                if (r == null) return WSAENOTCONN;
                if (r == BUSY) return WSAENOBUFS;
                if (r.code < 0) return r.code;
                if (r.code == 0 || r.code > n) return WSAENOTCONN;
                done += r.code;
            }
            return done;
        }

        /** The bytes the system server has read ahead for this socket. */
        public static int rfcommAvailable(long socket) {
            return query(socket, QUERY_RFCOMM_AVAILABLE, 0);
        }

        public static void rfcommClose(long socket) {
            close(socket);
        }

        /** As nativeRfcommListen: the listener; out: HRESULT, channel. */
        public static long rfcommListen(String name, String uuid, boolean secure, int[] out) {
            int[] hr = new int[1];
            int[] channel = new int[1];
            long server = open(KIND_LISTENER, p -> {
                p.writeString(name);
                p.writeString(uuid);
                p.writeBoolean(secure);
            }, hr, channel);
            out[0] = hr[0];
            if (out.length > 1) out[1] = channel[0];
            return server;
        }

        /**
         * As nativeRfcommAccept: an accepted connection's socket (out: 0, remote address,
         * channel), or 0 with out[0] the HRESULT (WSAETIMEDOUT's when the wait ended).
         */
        public static long rfcommAccept(long server, int timeoutMs, long[] out) {
            Stream s = stream(server);
            if (s == null) {
                out[0] = E_ABORT;
                return 0;
            }
            long end = System.nanoTime() / 1_000_000 + Math.max(timeoutMs, 0);
            for (;;) {
                long seen;
                Accepted next;
                synchronized (s) {
                    next = (Accepted) s.local.poll();
                    if (next == null) {
                        if (s.over) {
                            out[0] = s.ended;
                            return 0;
                        }
                        if (s.closed) {
                            out[0] = E_ABORT;
                            return 0;
                        }
                    }
                    seen = s.gen;
                }
                if (next != null) {
                    addStream(next.handle);
                    out[0] = 0;
                    out[1] = next.remote;
                    out[2] = next.channel;
                    return next.handle;
                }
                IBinder b = attachedService();
                Boolean known = b == null ? Boolean.FALSE : call(b, PULL, p -> p.writeLong(server), r -> {
                    if (!r.readBoolean()) return Boolean.FALSE;
                    int ended = r.readInt();
                    int count = r.readInt();
                    if (count < 0 || count > ACCEPT_QUEUE) return null;
                    List<Accepted> got = new ArrayList<>(count);
                    for (int i = 0; i < count; i++) {
                        long handle = r.readLong();
                        long remote = r.readLong();
                        long channel = r.readLong();
                        if (handle <= 0 || remote < 0 || remote > 0xFFFFFFFFFFFFL) return null;
                        got.add(new Accepted(handle, remote, channel));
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
                    close(server);
                    continue;
                }
                synchronized (s) {
                    if (!s.local.isEmpty() || s.over) continue;
                }
                long left = end - System.nanoTime() / 1_000_000;
                if (left <= 0) {
                    out[0] = ACCEPT_TIMED_OUT;
                    return 0;
                }
                await(s, seen, Math.min(left, LOOK_AGAIN_MS));
            }
        }

        public static void rfcommServerClose(long server) {
            close(server);
        }
    }
}
