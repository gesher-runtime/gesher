/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;

/**
 * The system server's radio as the broker's tests drive it, with the natives' answers
 * (bluetooth_jni.cc): handles from 1000 up, and an unknown handle answered as there.
 */
class FakeRadio implements BluetoothBroker.Radio {
    volatile BluetoothBroker.AdapterInfo adapter =
            new BluetoothBroker.AdapterInfo(true, true, "DESK-PC", 0x7f, 1650);
    final AtomicLong next = new AtomicLong(1000);
    /** Holds scanStart until released (null: none). */
    volatile CountDownLatch holdScanStart;
    volatile int scanStartHr;
    /** The scans the radio was asked to start. */
    final java.util.concurrent.atomic.AtomicInteger scanStarts = new java.util.concurrent.atomic.AtomicInteger();
    /** Holds every native close until released (null: none). */
    volatile CountDownLatch holdClose;
    /** Native closes held now, and at most at once. */
    final java.util.concurrent.atomic.AtomicInteger closesHeld = new java.util.concurrent.atomic.AtomicInteger();
    final java.util.concurrent.atomic.AtomicInteger maxClosesHeld = new java.util.concurrent.atomic.AtomicInteger();
    /** What the radio was asked to open, connect and close, in order. */
    final java.util.List<String> log = java.util.Collections.synchronizedList(new java.util.ArrayList<>());

    private void holdingClose() {
        CountDownLatch hold = holdClose;
        if (hold == null) return;
        maxClosesHeld.accumulateAndGet(closesHeld.incrementAndGet(), Math::max);
        try {
            hold.await(10, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        } finally {
            closesHeld.decrementAndGet();
        }
    }

    static final class Ad {
        final long address;
        final byte[] data;
        final int rssi;

        Ad(long address, int rssi, byte... data) {
            this.address = address;
            this.rssi = rssi;
            this.data = data;
        }
    }

    static final class Scan {
        final LinkedBlockingQueue<Object> queue = new LinkedBlockingQueue<>();
        volatile int ended;
        volatile boolean stopped;
    }

    final Map<Long, Scan> scans = new ConcurrentHashMap<>();

    /** Holds adapter() until released (null: none); its readings. */
    volatile CountDownLatch holdAdapter;
    final java.util.concurrent.atomic.AtomicInteger adapterReads = new java.util.concurrent.atomic.AtomicInteger();
    /** What a reading of the adapter throws (null: none); the Error only once. */
    volatile RuntimeException adapterThrows;
    volatile Error adapterError;

    @Override
    public BluetoothBroker.AdapterInfo adapter() {
        CountDownLatch hold = holdAdapter;
        if (hold != null) {
            try {
                hold.await(10, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
        }
        adapterReads.incrementAndGet();
        RuntimeException x = adapterThrows;
        if (x != null) throw x;
        Error error = adapterError;
        if (error != null) {
            adapterError = null;  // once
            throw error;
        }
        return adapter;
    }

    @Override
    public long scanStart(boolean active, int[] hr) {
        scanStarts.incrementAndGet();
        CountDownLatch hold = holdScanStart;
        if (hold != null) {
            try {
                hold.await(10, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
        }
        hr[0] = scanStartHr;
        if (scanStartHr != 0) return 0;
        long id = next.getAndIncrement();
        scans.put(id, new Scan());
        return id;
    }

    @Override
    public byte[] scanNext(long scan, int timeoutMs, long[] meta) {
        Scan s = scans.get(scan);
        if (s == null || s.stopped) {
            meta[5] = BluetoothBroker.E_HANDLE;
            return null;
        }
        if (s.ended != 0 && s.queue.isEmpty()) {
            meta[5] = s.ended;
            return null;
        }
        Object o;
        try {
            o = s.queue.poll(timeoutMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
        if (!(o instanceof Ad)) {
            meta[5] = s.ended;
            return null;
        }
        Ad a = (Ad) o;
        meta[0] = a.address;
        meta[1] = 0;
        meta[2] = a.rssi;
        meta[3] = 127;
        meta[4] = 1 | 4;
        meta[5] = 0;
        return a.data;
    }

    @Override
    public void scanStop(long scan) {
        holdingClose();
        Scan s = scans.get(scan);
        if (s != null) {
            s.stopped = true;
            s.queue.add(Boolean.FALSE);  // wakes a waiting scanNext
        }
    }

    /** Ends a scan as Windows does (the watcher aborted). */
    void endScan(long scan, int hr) {
        Scan s = scans.get(scan);
        s.ended = hr;
        s.queue.add(Boolean.FALSE);
    }

    // --- GATT -------------------------------------------------------------------------------

    static final class Gatt {
        final long address;
        final int addressType;
        final LinkedBlockingQueue<int[]> events = new LinkedBlockingQueue<>();
        final Map<int[], byte[]> eventData = new ConcurrentHashMap<>();
        final Map<Integer, byte[]> values = new ConcurrentHashMap<>();
        final java.util.List<String> writes = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        volatile boolean closed;
        volatile int notifyMode = -1;
        /** Holds connect until released or closed. */
        volatile CountDownLatch holdConnect;
        /** Runs in connect before it answers (null: none). */
        volatile Runnable duringConnect;
        /** A connect's failure (with an MTU of 99 written anyway); 0: it connects. */
        volatile int connectHr;

        Gatt(long address, int addressType) {
            this.address = address;
            this.addressType = addressType;
        }

        void event(int type, int attribute, int value, byte... data) {
            int[] meta = {type, attribute, value};
            eventData.put(meta, data);
            events.add(meta);
        }
    }

    final Map<Long, Gatt> gatts = new ConcurrentHashMap<>();
    volatile int gattOpenHr;
    volatile CountDownLatch holdConnect;
    static final String[] DATABASE = {"0\t0000180f-0000-1000-8000-00805f9b34fb\t1\t0",
            "1\t00002a19-0000-1000-8000-00805f9b34fb\t3\t18",
            "2\t00002902-0000-1000-8000-00805f9b34fb\t4\t0"};

    private Gatt gatt(long handle) {
        Gatt g = gatts.get(handle);
        return g == null || g.closed ? null : g;
    }

    @Override
    public long gattOpen(long address, int addressType, int[] hr) {
        hr[0] = gattOpenHr;
        if (gattOpenHr < 0) return 0;
        log.add("gatt-open " + Long.toHexString(address));
        long id = next.getAndIncrement();
        Gatt g = new Gatt(address, addressType);
        g.values.put(3, new byte[] {42});
        g.holdConnect = holdConnect;
        gatts.put(id, g);
        return id;
    }

    @Override
    public int gattConnect(long handle, int timeoutMs, int[] mtu) {
        Gatt g = gatt(handle);
        if (g == null) return BluetoothBroker.E_HANDLE;
        CountDownLatch hold = g.holdConnect;
        if (hold != null) {
            try {
                while (!hold.await(10, TimeUnit.MILLISECONDS)) {
                    if (g.closed) return 0x80070079;  // the semaphore timeout: closed
                }
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
        }
        log.add("gatt-connect " + Long.toHexString(g.address));
        if (g.connectHr < 0) {
            mtu[0] = 99;
            return g.connectHr;
        }
        Runnable during = g.duringConnect;
        if (during != null) during.run();
        mtu[0] = 247;
        return 0;
    }

    /** What discovery answers (DATABASE unless a test sets another). */
    volatile String[] database = DATABASE;

    @Override
    public String[] gattDiscover(long handle, int[] status) {
        Gatt g = gatt(handle);
        status[0] = g == null ? BluetoothBroker.GATT_FAILURE : 0;
        return g == null ? new String[0] : database.clone();
    }

    @Override
    public byte[] gattRead(long handle, int kind, int attribute, int[] status) {
        Gatt g = gatt(handle);
        byte[] v = g == null ? null : g.values.get(attribute);
        status[0] = g == null ? BluetoothBroker.GATT_FAILURE : v == null ? 0x0a : 0;
        return status[0] == 0 ? v : null;
    }

    @Override
    public int gattWrite(long handle, int kind, int attribute, byte[] value, boolean withResponse) {
        Gatt g = gatt(handle);
        if (g == null) return BluetoothBroker.GATT_FAILURE;
        g.writes.add(kind + ":" + attribute + ":" + java.util.Arrays.toString(value) + ":" + withResponse);
        g.values.put(attribute, value);
        return 0;
    }

    @Override
    public int gattNotify(long handle, int attribute, int mode) {
        Gatt g = gatt(handle);
        if (g == null) return BluetoothBroker.GATT_FAILURE;
        g.notifyMode = mode;
        return 0;
    }

    @Override
    public byte[] gattNext(long handle, int timeoutMs, int[] meta) {
        Gatt g = gatts.get(handle);
        if (g == null || g.closed) {
            meta[0] = 5;
            return new byte[0];
        }
        int[] e;
        try {
            e = g.events.poll(timeoutMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException x) {
            throw new AssertionError(x);
        }
        if (e == null) {
            meta[0] = 0;
            return null;
        }
        System.arraycopy(e, 0, meta, 0, 3);
        byte[] data = g.eventData.remove(e);
        return data == null ? new byte[0] : data;
    }

    @Override
    public int gattPhy(long handle, int[] phy) {
        if (gatt(handle) == null) return BluetoothBroker.GATT_FAILURE;
        phy[0] = 2;
        phy[1] = 1;
        return 0;
    }

    @Override
    public void gattClose(long handle) {
        holdingClose();
        Gatt g = gatts.get(handle);
        if (g != null) {
            log.add("gatt-close " + Long.toHexString(g.address));
            g.closed = true;
            g.events.add(new int[] {5, 0, 0});
        }
    }

    long onlyGatt() {
        if (gatts.size() != 1) throw new AssertionError("gatts: " + gatts.keySet());
        return gatts.keySet().iterator().next();
    }

    // --- RFCOMM -----------------------------------------------------------------------------

    static final class Socket {
        final long remote;
        final String uuid;
        final int channel;
        final boolean secure;
        final LinkedBlockingQueue<Object> incoming = new LinkedBlockingQueue<>();
        final java.io.ByteArrayOutputStream written = new java.io.ByteArrayOutputStream();
        final java.util.concurrent.atomic.AtomicLong delivered = new java.util.concurrent.atomic.AtomicLong();
        /** Reads running at once now, and at most (one pump reads a socket). */
        final java.util.concurrent.atomic.AtomicInteger readers = new java.util.concurrent.atomic.AtomicInteger();
        final java.util.concurrent.atomic.AtomicInteger maxReaders = new java.util.concurrent.atomic.AtomicInteger();
        private byte[] head;
        private int headAt;
        volatile boolean closed;
        volatile boolean connected;
        volatile CountDownLatch holdConnect;
        volatile int connectHr;
        /** The native connects this socket was asked for. */
        final java.util.concurrent.atomic.AtomicInteger connects = new java.util.concurrent.atomic.AtomicInteger();

        Socket(long remote, String uuid, int channel, boolean secure) {
            this.remote = remote;
            this.uuid = uuid;
            this.channel = channel;
            this.secure = secure;
        }

        /** The peer sends bytes. */
        void send(byte[] data) {
            incoming.add(data);
        }

        /** The peer's end: 0 (an orderly close) or a negated Winsock error. */
        void end(int code) {
            incoming.add(code);
        }

        synchronized byte[] written() {
            return written.toByteArray();
        }
    }

    final Map<Long, Socket> sockets = new ConcurrentHashMap<>();
    volatile int rfcommOpenHr;

    @Override
    public long rfcommOpen(long address, String uuid, int channel, boolean secure, int[] hr) {
        hr[0] = rfcommOpenHr;
        if (rfcommOpenHr < 0) return 0;
        long id = next.getAndIncrement();
        Socket socket = new Socket(address, uuid, channel, secure);
        socket.holdConnect = holdConnect;
        sockets.put(id, socket);
        return id;
    }

    @Override
    public int rfcommConnect(long handle, int[] channel) {
        Socket s = sockets.get(handle);
        if (s == null || s.closed) return BluetoothBroker.E_ABORT;
        s.connects.incrementAndGet();
        CountDownLatch hold = s.holdConnect;
        if (hold != null) {
            try {
                while (!hold.await(10, TimeUnit.MILLISECONDS)) {
                    if (s.closed) return 0x80072714;  // WSAEINTR: closed while connecting
                }
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
        }
        if (s.connectHr < 0) return s.connectHr;
        s.connected = true;
        channel[0] = s.channel > 0 ? s.channel : 5;
        return 0;
    }

    @Override
    public int rfcommRead(long handle, byte[] buffer, int offset, int length) {
        Socket s = sockets.get(handle);
        if (s == null) return 0;
        s.maxReaders.accumulateAndGet(s.readers.incrementAndGet(), Math::max);
        try {
            return read(s, buffer, offset, length);
        } finally {
            s.readers.decrementAndGet();
        }
    }

    private static int read(Socket s, byte[] buffer, int offset, int length) {
        for (;;) {
            if (s.closed) return -10004;  // WSAEINTR
            if (s.head == null) {
                Object next;
                try {
                    next = s.incoming.poll(20, TimeUnit.MILLISECONDS);
                } catch (InterruptedException e) {
                    throw new AssertionError(e);
                }
                if (next == null) continue;
                if (next instanceof Integer) {
                    s.incoming.add(next);  // ends every later read too
                    return (Integer) next;
                }
                s.head = (byte[]) next;
                s.headAt = 0;
            }
            int n = Math.min(length, s.head.length - s.headAt);
            System.arraycopy(s.head, s.headAt, buffer, offset, n);
            s.headAt += n;
            if (s.headAt == s.head.length) s.head = null;
            s.delivered.addAndGet(n);
            return n;
        }
    }

    @Override
    public int rfcommWrite(long handle, byte[] buffer, int offset, int length) {
        Socket s = sockets.get(handle);
        if (s == null || s.closed) return -10057;
        synchronized (s) {
            s.written.write(buffer, offset, length);
        }
        return length;
    }

    @Override
    public void rfcommClose(long handle) {
        holdingClose();
        Socket s = sockets.get(handle);
        if (s != null) s.closed = true;
    }

    static final class Server {
        final String name;
        final String uuid;
        final boolean secure;
        final LinkedBlockingQueue<Long> pending = new LinkedBlockingQueue<>();
        volatile boolean closed;
        volatile int ended;

        Server(String name, String uuid, boolean secure) {
            this.name = name;
            this.uuid = uuid;
            this.secure = secure;
        }
    }

    final Map<Long, Server> servers = new ConcurrentHashMap<>();

    @Override
    public long rfcommListen(String name, String uuid, boolean secure, int[] out) {
        log.add("listen " + uuid);
        long id = next.getAndIncrement();
        servers.put(id, new Server(name, uuid, secure));
        out[0] = 0;
        out[1] = 12;
        return id;
    }

    /** A peer connects to the listener: the socket the listener will accept. */
    long connectTo(long server, long remote) {
        long id = next.getAndIncrement();
        Socket socket = new Socket(remote, null, 12, false);
        socket.connected = true;
        sockets.put(id, socket);
        servers.get(server).pending.add(id);
        return id;
    }

    @Override
    public long rfcommAccept(long handle, int timeoutMs, long[] out) {
        Server s = servers.get(handle);
        if (s == null || s.closed) {
            out[0] = BluetoothBroker.E_ABORT;
            return 0;
        }
        if (s.ended != 0) {
            out[0] = s.ended;
            return 0;
        }
        Long id;
        try {
            id = s.pending.poll(timeoutMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
        if (id == null || id < 0) {
            out[0] = s.closed ? BluetoothBroker.E_ABORT : s.ended != 0 ? s.ended : 0x8007274C;
            return 0;
        }
        CountDownLatch hold = holdAccepted;
        if (hold != null) {
            acceptHeld.countDown();
            try {
                hold.await(10, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
        }
        out[0] = 0;
        out[1] = sockets.get(id).remote;
        out[2] = 12;
        return id;
    }

    /** Holds an accepted connection before accept answers it (null: none); counted down then. */
    volatile CountDownLatch holdAccepted;
    volatile CountDownLatch acceptHeld = new CountDownLatch(1);

    @Override
    public void rfcommServerClose(long handle) {
        holdingClose();
        Server s = servers.get(handle);
        if (s != null) {
            log.add("close-listener " + s.uuid);
            s.closed = true;
            s.pending.add(-1L);
        }
    }

    long onlyScan() {
        if (scans.size() != 1) throw new AssertionError("scans: " + scans.keySet());
        return scans.keySet().iterator().next();
    }
}
