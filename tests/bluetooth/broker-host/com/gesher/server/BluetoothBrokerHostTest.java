/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.os.HostProcess;
import android.os.IBinder;
import android.os.Parcel;
import android.os.ServiceManager;

/**
 * The production BluetoothBroker (service and app-side client) over a fake radio, across a
 * simulated process boundary (android.os.HostProcess): what the installed device's apps
 * get from the system server, and what the service refuses them.
 */
public final class BluetoothBrokerHostTest {
    static int checks;

    static void check(boolean condition, String what) {
        if (!condition) throw new AssertionError(what);
        checks++;
    }

    static final HostProcess SYSTEM = new HostProcess(100, 1000);
    static final HostProcess APP = new HostProcess(200, 10050);
    static final HostProcess OTHER = new HostProcess(300, 10051);

    /** The broker, published to the app process (and returned for direct calls). */
    static BluetoothBroker publish(FakeRadio radio, FakeCallers callers) {
        BluetoothBroker broker = new BluetoothBroker(radio, callers);
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, SYSTEM.export(broker, APP));
        }
        BluetoothBroker.Client.forget();
        return broker;
    }

    /** WindowsBluetooth.radioFromSystemServer(), as the native predicate answers in an app. */
    static void appSide(boolean on) throws Exception {
        java.lang.reflect.Field from = WindowsBluetooth.class.getDeclaredField("sFromSystemServer");
        from.setAccessible(true);
        from.setInt(null, on ? 1 : 0);
    }

    static void adapter() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        FakeCallers.App app = callers.add(APP.pid, "fixture.app", 34);
        publish(radio, callers);
        BluetoothBroker.AdapterInfo a = BluetoothBroker.Client.adapter();
        check(a != null && a.present && a.on && a.flags == 0x7f && a.maxAdvertisingDataLength == 1650,
                "adapter: presence, state and LE features from the system server");
        check(a.name.isEmpty(), "adapter: no name without BLUETOOTH_CONNECT");
        app.granted.add(BluetoothBroker.CONNECT);
        check("DESK-PC".equals(BluetoothBroker.Client.adapter().name), "adapter: name with BLUETOOTH_CONNECT");
        app.target = 30;
        check(BluetoothBroker.Client.adapter().name.isEmpty(), "adapter: API 30 needs BLUETOOTH, not CONNECT");
        app.granted.add(BluetoothBroker.LEGACY);
        check("DESK-PC".equals(BluetoothBroker.Client.adapter().name), "adapter: name with BLUETOOTH below 31");
        radio.adapter = new BluetoothBroker.AdapterInfo(false, false, "", 0, 31);
        a = BluetoothBroker.Client.adapter();
        check(a != null && !a.present && !a.on, "adapter: no radio");
        radio.adapter = new BluetoothBroker.AdapterInfo(true, true, "x".repeat(400), 3, 31);
        check(BluetoothBroker.Client.adapter().name.length() == BluetoothBroker.MAX_NAME_CHARS,
                "adapter: a long name is cut to 248 characters");

        // WindowsBluetooth's app-side branch takes the adapter from the broker.
        radio.adapter = new BluetoothBroker.AdapterInfo(true, false, "DESK-PC", 0x13, 251);
        appSide(true);
        try {
            WindowsBluetooth.invalidate();
            WindowsBluetooth.Adapter w = WindowsBluetooth.adapter(0);
            check(w.present && !w.on && w.name.equals("DESK-PC") && w.le() && w.classic()
                    && w.extendedAdvertising() && w.maxAdvertisingDataLength == 251
                    && w.address == 0 && w.via.equals("gesher.bluetooth.broker"),
                    "WindowsBluetooth.adapter(): the broker's answer, no address");
        } finally {
            appSide(false);
        }

        // The system server's own radio (WindowsBluetooth.RADIO) reads its own natives, also
        // when the broker runs in a process whose WindowsBluetooth would ask the broker.
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME,
                    SYSTEM.export(new BluetoothBroker(WindowsBluetooth.RADIO, null), APP));
        }
        BluetoothBroker.Client.forget();
        appSide(true);
        try {
            WindowsBluetooth.invalidate();
            WindowsBluetooth.Adapter w = WindowsBluetooth.adapter(0);
            check(!w.present && w.via.equals("gesher.bluetooth.broker"),
                    "WindowsBluetooth.RADIO answers from its own natives (none here), never the broker");
        } finally {
            appSide(false);
        }

        // A reply that is not one: the client answers null rather than inventing an adapter.
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, SYSTEM.export(new android.os.Binder() {
                @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
                    reply.writeNoException();
                    reply.writeBoolean(true);
                    reply.writeBoolean(true);
                    reply.writeString("y".repeat(300));
                    reply.writeInt(0);
                    reply.writeInt(31);
                    return true;
                }
            }, APP));
        }
        BluetoothBroker.Client.forget();
        check(BluetoothBroker.Client.adapter() == null, "adapter: an over-long name is refused");
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.remove(BluetoothBroker.NAME);
        }
        BluetoothBroker.Client.forget();
        check(BluetoothBroker.Client.adapter() == null, "adapter: no service, no answer");
        appSide(true);
        try {
            WindowsBluetooth.invalidate();
            check(WindowsBluetooth.adapter(0).via.equals("no natives"),
                    "WindowsBluetooth.adapter() without the broker: this process's own reading");
        } finally {
            appSide(false);
        }
        System.out.println("broker: adapter");
    }

    // --- raw transactions, as another (or a hostile) process makes them -----------------------

    static Parcel call(IBinder b, int code, Object... args) throws Exception {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        data.writeInterfaceToken(BluetoothBroker.DESCRIPTOR);
        for (Object a : args) {
            if (a instanceof Integer) data.writeInt((Integer) a);
            else if (a instanceof Long) data.writeLong((Long) a);
            else if (a instanceof Boolean) data.writeBoolean((Boolean) a);
            else if (a instanceof String) data.writeString((String) a);
            else if (a instanceof byte[]) data.writeByteArray((byte[]) a);
            else if (a instanceof android.os.Binder) data.writeStrongBinder((android.os.Binder) a);
            else if (a == null) data.writeString(null);
            else throw new AssertionError("argument " + a);
        }
        b.transact(code, data, reply, 0);
        return reply;
    }

    /** A process of its own that attaches a sink and opens handles with raw transactions. */
    static final class Raw {
        final HostProcess process;
        final IBinder broker;
        final java.util.concurrent.atomic.AtomicInteger rings = new java.util.concurrent.atomic.AtomicInteger();

        Raw(HostProcess process, BluetoothBroker service) throws Exception {
            this.process = process;
            this.broker = SYSTEM.export(service, process);
        }

        void attach() throws Exception {
            Parcel r = call(broker, BluetoothBroker.ATTACH, new android.os.Binder() {
                @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
                    rings.incrementAndGet();
                    return true;
                }
            });
            r.readException();
        }

        /** {handle, ticket, refusal}. */
        long[] open(int kind, Object... args) throws Exception {
            Object[] all = new Object[args.length + 1];
            all[0] = kind;
            System.arraycopy(args, 0, all, 1, args.length);
            Parcel r = call(broker, BluetoothBroker.OPEN, all);
            r.readException();
            return new long[] {r.readLong(), r.readLong(), r.readInt()};
        }

        /** PULL's "known". */
        boolean known(long handle) throws Exception {
            Parcel r = call(broker, BluetoothBroker.PULL, handle);
            r.readException();
            return r.readBoolean();
        }

        void close(long handle) throws Exception {
            call(broker, BluetoothBroker.CLOSE, handle).readException();
        }

        /** Waits for the ticket's result: {state, code, ints...}. */
        int[] collect(long handle, long ticket) throws Exception {
            long end = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(5);
            for (;;) {
                Parcel r = call(broker, BluetoothBroker.COLLECT, handle, ticket);
                r.readException();
                if (!r.readBoolean()) return new int[] {-2};
                int state = r.readInt();
                if (state != 0) {
                    if (state != 1) return new int[] {state};
                    int code = r.readInt();
                    int n = r.readInt();
                    int[] out = new int[n + 2];
                    out[0] = 1;
                    out[1] = code;
                    for (int i = 0; i < n; i++) out[i + 2] = r.readInt();
                    return out;
                }
                if (System.nanoTime() > end) throw new AssertionError("ticket " + ticket + " never ended");
                Thread.sleep(5);
            }
        }
    }

    static void await(java.util.function.BooleanSupplier condition, String what) throws Exception {
        long end = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(5);
        while (!condition.getAsBoolean()) {
            if (System.nanoTime() > end) throw new AssertionError("timed out: " + what);
            Thread.sleep(5);
        }
        checks++;
    }

    // --- LE scan ----------------------------------------------------------------------------

    static void scan() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        FakeCallers.App app = callers.add(APP.pid, "fixture.app", 34, BluetoothBroker.SCAN,
                BluetoothBroker.FINE);
        BluetoothBroker service = publish(radio, callers);
        int[] hr = new int[1];
        long scan = BluetoothBroker.Client.scanStart(true, hr);
        check(scan > 0 && hr[0] == 0, "scan: started through the broker");
        long nat = radio.onlyScan();
        long[] meta = new long[6];
        check(BluetoothBroker.Client.scanNext(scan, 50, meta) == null && meta[5] == 0,
                "scan: nothing yet within the timeout, still running");

        // An advertisement reaches a waiting reader at once: the ring, not the 1 s look.
        long[] waited = new long[1];
        byte[][] got = new byte[1][];
        long[] gotMeta = new long[6];
        Thread reader = new Thread(() -> {
            long t0 = System.nanoTime();
            got[0] = BluetoothBroker.Client.scanNext(scan, 5000, gotMeta);
            waited[0] = (System.nanoTime() - t0) / 1_000_000;
        });
        reader.start();
        Thread.sleep(100);
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(0xC0FFEE000001L, -40, (byte) 2, (byte) 1, (byte) 6));
        reader.join(6000);
        check(got[0] != null && got[0].length == 3 && gotMeta[0] == 0xC0FFEE000001L
                && gotMeta[2] == -40 && gotMeta[3] == 127 && gotMeta[4] == 5 && gotMeta[5] == 0,
                "scan: the advertisement and its meta");
        check(waited[0] < 900, "scan: a waiting reader is rung (" + waited[0] + " ms)");

        // Many at once: in order, in batches.
        for (int i = 0; i < 200; i++) {
            radio.scans.get(nat).queue.add(new FakeRadio.Ad(i, -50, (byte) i));
        }
        for (int i = 0; i < 200; i++) {
            byte[] d = BluetoothBroker.Client.scanNext(scan, 2000, meta);
            check(d != null && meta[0] == i && d[0] == (byte) i, "scan: report " + i + " in order");
        }

        // Without location (and no neverForLocation) the scan runs, silently.
        app.granted.remove(BluetoothBroker.FINE);
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(7, -50, (byte) 7));
        Thread.sleep(100);
        check(BluetoothBroker.Client.scanNext(scan, 200, meta) == null && meta[5] == 0,
                "scan: no results without ACCESS_FINE_LOCATION");
        app.neverForLocation = true;
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(8, -50, (byte) 8));
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 8,
                "scan: results with BLUETOOTH_SCAN neverForLocation");
        app.target = 30;
        app.granted.add(BluetoothBroker.ADMIN);
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(9, -50, (byte) 9));
        Thread.sleep(100);
        check(BluetoothBroker.Client.scanNext(scan, 200, meta) == null,
                "scan: neverForLocation does not count below API 31");
        app.target = 28;
        app.granted.add(BluetoothBroker.COARSE);
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(10, -50, (byte) 10));
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 10,
                "scan: ACCESS_COARSE_LOCATION below API 29");
        app.target = 34;
        app.granted.add(BluetoothBroker.FINE);

        // Another process may not use or close the app's scan.
        Raw other = new Raw(OTHER, service);
        callers.add(OTHER.pid, "fixture.other", 34, BluetoothBroker.SCAN, BluetoothBroker.FINE);
        other.attach();
        check(!other.known(scan), "scan: another process's PULL does not know the handle");
        other.close(scan);
        check(!radio.scans.get(nat).stopped, "scan: another process's CLOSE does nothing");
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(11, -50, (byte) 11));
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 11,
                "scan: still the app's");

        // Windows ends the scan: the queued reports first, then its HRESULT.
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(12, -50, (byte) 12));
        Thread.sleep(100);
        radio.endScan(nat, 0x80070015);
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 12,
                "scan: a report before the end");
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) == null && meta[5] == 0x80070015,
                "scan: then Windows' HRESULT");
        BluetoothBroker.Client.scanStop(scan);
        check(radio.scans.get(nat).stopped, "scan: stop stops the native scan");
        check(BluetoothBroker.Client.scanNext(scan, 0, meta) == null && meta[5] == BluetoothBroker.E_HANDLE,
                "scan: a stopped handle answers E_HANDLE");
        check(BluetoothBroker.Client.scanNext(424242, 0, meta) == null && meta[5] == BluetoothBroker.E_HANDLE,
                "scan: an unknown handle answers E_HANDLE");

        // Permissions at the service.
        app.granted.remove(BluetoothBroker.SCAN);
        check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == BluetoothBroker.E_ACCESSDENIED,
                "scan: refused without BLUETOOTH_SCAN (API 31+)");
        app.target = 30;
        check(BluetoothBroker.Client.scanStart(true, hr) != 0, "scan: BLUETOOTH_ADMIN below API 31");
        app.granted.remove(BluetoothBroker.ADMIN);
        check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == BluetoothBroker.E_ACCESSDENIED,
                "scan: refused without BLUETOOTH_ADMIN below API 31");
        app.target = 34;
        app.granted.add(BluetoothBroker.SCAN);

        // Windows refuses: the HRESULT, no handle left behind.
        radio.scanStartHr = 0x80070005;
        int before = radio.scans.size();
        check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == 0x80070005,
                "scan: Windows' refusal comes back");
        check(radio.scans.size() == before, "scan: no native scan");
        radio.scanStartHr = 0;

        // A process's limit.
        BluetoothBroker.Client.forget();
        publish(radio, callers);
        long[] scans = new long[BluetoothBroker.MAX_SCANS_PER_APP];
        for (int i = 0; i < scans.length; i++) {
            scans[i] = BluetoothBroker.Client.scanStart(true, hr);
            check(scans[i] != 0, "scan: scan " + i + " within the limit");
        }
        check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == BluetoothBroker.E_TOO_MANY,
                "scan: one more is refused");
        BluetoothBroker.Client.scanStop(scans[0]);
        scans[0] = BluetoothBroker.Client.scanStart(true, hr);
        check(scans[0] != 0, "scan: a stopped one frees its place");
        for (long s : scans) BluetoothBroker.Client.scanStop(s);
        System.out.println("broker: scan");
    }

    /** The service's binder threads never wait for the radio; a process's death closes its handles. */
    static void lifecycle() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        BluetoothBroker service = new BluetoothBroker(radio, callers);
        HostProcess dying = new HostProcess(400, 10060);
        callers.add(dying.pid, "fixture.dying", 34, BluetoothBroker.SCAN, BluetoothBroker.FINE);
        Raw raw = new Raw(dying, service);
        try {
            raw.open(BluetoothBroker.KIND_SCAN, true);
            check(false, "OPEN before ATTACH");
        } catch (IllegalStateException expected) {
            checks++;
        }
        raw.attach();
        radio.holdScanStart = new java.util.concurrent.CountDownLatch(1);
        long t0 = System.nanoTime();
        long[] opened = raw.open(BluetoothBroker.KIND_SCAN, true);
        long took = (System.nanoTime() - t0) / 1_000_000;
        check(opened[0] > 0 && opened[1] > 0 && took < 500,
                "OPEN answers at once while the radio is still opening (" + took + " ms)");
        Parcel r = call(raw.broker, BluetoothBroker.COLLECT, opened[0], opened[1]);
        r.readException();
        check(r.readBoolean() && r.readInt() == 0, "COLLECT: the opening is running");
        r = call(raw.broker, BluetoothBroker.COLLECT, opened[0], 99L);
        r.readException();
        check(r.readBoolean() && r.readInt() == -1, "COLLECT: no such ticket");
        radio.holdScanStart.countDown();
        radio.holdScanStart = null;
        int[] result = raw.collect(opened[0], opened[1]);
        check(result[0] == 1 && result[1] == 0 && result[2] == 1, "COLLECT: opened");
        Thread.sleep(50);
        int base = raw.rings.get();
        check(base <= 1, "at most one ring for the opening the process waited for");
        long nat = radio.onlyScan();
        // COLLECT was a look: the next arrival rings once, later ones wait for the next look.
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(1, -1, (byte) 1));
        await(() -> raw.rings.get() == base + 1, "a ring after the last look");
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(1, -1, (byte) 1));
        Thread.sleep(100);
        check(raw.rings.get() == base + 1, "no ring before the process looked again");
        check(raw.known(opened[0]), "PULL arms the ring");
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(2, -1, (byte) 2));
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(3, -1, (byte) 3));
        await(() -> raw.rings.get() == base + 2, "one ring for what arrived since the last look");
        Thread.sleep(100);
        check(raw.rings.get() == base + 2, "and only one");

        // Closed while opening: the native scan closes as soon as it opens.
        radio.holdScanStart = new java.util.concurrent.CountDownLatch(1);
        long[] second = raw.open(BluetoothBroker.KIND_SCAN, true);
        raw.close(second[0]);
        radio.holdScanStart.countDown();
        radio.holdScanStart = null;
        Thread.sleep(200);
        await(() -> radio.scans.entrySet().stream().allMatch(s -> s.getKey() == nat || s.getValue().stopped),
                "a scan closed while opening is stopped when it opens (or never opens)");
        // Closed while the radio is opening it: held until the worker runs the opening.
        radio.holdScanStart = new java.util.concurrent.CountDownLatch(1);
        long[] third = raw.open(BluetoothBroker.KIND_SCAN, true);
        Thread.sleep(200);
        int opening = radio.scans.size();
        raw.close(third[0]);
        radio.holdScanStart.countDown();
        radio.holdScanStart = null;
        await(() -> radio.scans.size() == opening + 1
                && radio.scans.entrySet().stream().allMatch(s -> s.getKey() == nat || s.getValue().stopped),
                "a scan closed during its opening is stopped as soon as it opens");

        dying.kill();
        await(() -> radio.scans.get(nat).stopped, "the process's death stops its scan");
        System.out.println("broker: lifecycle");
    }

    /**
     * Threads of a fresh process that open handles at once attach once, and keep them all
     * (a later ATTACH would replace the process's sink and close the earlier handles).
     */
    static void concurrent() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        callers.add(APP.pid, "fixture.app", 34, BluetoothBroker.SCAN, BluetoothBroker.FINE);
        int[] attaches = new int[1];
        BluetoothBroker broker = new BluetoothBroker(radio, callers);
        android.os.Binder counting = new android.os.Binder() {
            @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws android.os.RemoteException {
                if (code == BluetoothBroker.ATTACH) {
                    synchronized (attaches) {
                        attaches[0]++;
                    }
                }
                return broker.transact(code, data, reply, flags);
            }
        };
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, SYSTEM.export(counting, APP));
        }
        int n = BluetoothBroker.MAX_SCANS_PER_APP;
        for (int round = 0; round < 20; round++) {
            // A fresh process each round (its earlier handles close as it attaches again).
            BluetoothBroker.Client.forget();
            int before;
            synchronized (attaches) {
                before = attaches[0];
            }
            long[] handles = new long[n];
            java.util.concurrent.CountDownLatch go = new java.util.concurrent.CountDownLatch(1);
            Thread[] threads = new Thread[n];
            for (int i = 0; i < n; i++) {
                final int k = i;
                threads[i] = new Thread(() -> {
                    try {
                        go.await();
                    } catch (InterruptedException e) {
                        return;
                    }
                    handles[k] = BluetoothBroker.Client.scanStart(true, new int[1]);
                });
                threads[i].start();
            }
            go.countDown();
            for (Thread t : threads) t.join(10000);
            int attached;
            synchronized (attaches) {
                attached = attaches[0] - before;
            }
            check(attached == 1, "concurrent: one ATTACH in round " + round + " (" + attached + ")");
            long[] meta = new long[6];
            for (int i = 0; i < n; i++) {
                check(handles[i] > 0 && BluetoothBroker.Client.scanNext(handles[i], 0, meta) == null
                        && meta[5] == 0, "concurrent: scan " + i + " of round " + round + " still runs");
            }
            for (long h : handles) BluetoothBroker.Client.scanStop(h);
        }
        check(radio.scans.size() == 20 * n, "concurrent: every scan was the radio's own");
        System.out.println("broker: concurrent");
    }

    public static void main(String[] args) throws Exception {
        String which = args.length > 0 ? args[0] : "all";
        if (which.equals("all") || which.equals("adapter")) adapter();
        if (which.equals("all") || which.equals("scan")) scan();
        if (which.equals("all") || which.equals("lifecycle")) lifecycle();
        if (which.equals("all") || which.equals("concurrent")) concurrent();
        System.out.println("BluetoothBrokerHostTest passed: " + checks + " checks");
        System.exit(0);
    }
}
