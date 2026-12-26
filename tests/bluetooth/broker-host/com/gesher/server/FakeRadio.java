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

    @Override
    public BluetoothBroker.AdapterInfo adapter() {
        return adapter;
    }

    @Override
    public long scanStart(boolean active, int[] hr) {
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
        mtu[0] = 247;
        return 0;
    }

    @Override
    public String[] gattDiscover(long handle, int[] status) {
        Gatt g = gatt(handle);
        status[0] = g == null ? BluetoothBroker.GATT_FAILURE : 0;
        return g == null ? new String[0] : DATABASE.clone();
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
    public int gattMtu(long handle) {
        return gatt(handle) == null ? 23 : 247;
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
        Gatt g = gatts.get(handle);
        if (g != null) {
            g.closed = true;
            g.events.add(new int[] {5, 0, 0});
        }
    }

    long onlyGatt() {
        if (gatts.size() != 1) throw new AssertionError("gatts: " + gatts.keySet());
        return gatts.keySet().iterator().next();
    }

    long onlyScan() {
        if (scans.size() != 1) throw new AssertionError("scans: " + scans.keySet());
        return scans.keySet().iterator().next();
    }
}
