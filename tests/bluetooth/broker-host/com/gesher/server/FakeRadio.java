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

    long onlyScan() {
        if (scans.size() != 1) throw new AssertionError("scans: " + scans.keySet());
        return scans.keySet().iterator().next();
    }
}
