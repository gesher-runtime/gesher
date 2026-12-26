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

    // --- GATT -------------------------------------------------------------------------------

    static void gatt() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        FakeCallers.App app = callers.add(APP.pid, "fixture.app", 34, BluetoothBroker.CONNECT);
        BluetoothBroker service = publish(radio, callers);
        int[] hr = new int[1];
        long g = BluetoothBroker.Client.gattOpen(0xC0FFEE000001L, 1, hr);
        check(g > 0 && hr[0] == 0, "gatt: opened through the broker");
        long nat = radio.onlyGatt();
        check(radio.gatts.get(nat).address == 0xC0FFEE000001L && radio.gatts.get(nat).addressType == 1,
                "gatt: the device and its address type");
        int[] mtu = {23};
        check(BluetoothBroker.Client.gattConnect(g, 30000, mtu) == 0 && mtu[0] == 247, "gatt: connected, MTU");
        int[] status = {-1};
        String[] lines = BluetoothBroker.Client.gattDiscover(g, status);
        check(status[0] == 0 && java.util.Arrays.equals(lines, FakeRadio.DATABASE), "gatt: discovery's attributes");
        byte[] v = BluetoothBroker.Client.gattRead(g, 1, 3, status);
        check(status[0] == 0 && v != null && v.length == 1 && v[0] == 42, "gatt: a read");
        check(BluetoothBroker.Client.gattRead(g, 1, 9, status) == null && status[0] == 0x0a,
                "gatt: a read's ATT error");
        check(BluetoothBroker.Client.gattWrite(g, 1, 3, new byte[] {1, 2}, false) == 0
                && radio.gatts.get(nat).writes.get(0).equals("1:3:[1, 2]:false"), "gatt: a write without response");
        check(BluetoothBroker.Client.gattWrite(g, 2, 4, new byte[0], true) == 0
                && radio.gatts.get(nat).writes.get(1).equals("2:4:[]:true"), "gatt: an empty write with response");
        check(BluetoothBroker.Client.gattWrite(g, 1, 3, new byte[BluetoothBroker.MAX_GATT_VALUE + 1], true)
                == BluetoothBroker.GATT_FAILURE && radio.gatts.get(nat).writes.size() == 2,
                "gatt: an over-long value never leaves the app");
        check(BluetoothBroker.Client.gattNotify(g, 3, 1) == 0 && radio.gatts.get(nat).notifyMode == 1,
                "gatt: notifications on");
        check(BluetoothBroker.Client.gattMtu(g) == 247, "gatt: MTU query");
        int[] phy = new int[2];
        check(BluetoothBroker.Client.gattPhy(g, phy) == 0 && phy[0] == 2 && phy[1] == 1, "gatt: PHY");

        // Events: notifications in order, rung to a waiting reader.
        int[] meta = new int[3];
        check(BluetoothBroker.Client.gattNext(g, 50, meta) == null && meta[0] == 0, "gatt: no event yet");
        long[] waited = new long[1];
        byte[][] got = new byte[1][];
        int[] gotMeta = new int[3];
        Thread reader = new Thread(() -> {
            long t0 = System.nanoTime();
            got[0] = BluetoothBroker.Client.gattNext(g, 5000, gotMeta);
            waited[0] = (System.nanoTime() - t0) / 1_000_000;
        });
        reader.start();
        Thread.sleep(100);
        radio.gatts.get(nat).event(1, 3, 0, (byte) 7);
        reader.join(6000);
        check(got[0] != null && got[0].length == 1 && got[0][0] == 7 && gotMeta[0] == 1 && gotMeta[1] == 3,
                "gatt: a notification");
        check(waited[0] < 900, "gatt: a waiting reader is rung (" + waited[0] + " ms)");
        for (int i = 0; i < 300; i++) radio.gatts.get(nat).event(1, 3, 0, (byte) i);
        radio.gatts.get(nat).event(3, 0, 185);
        radio.gatts.get(nat).event(2, 0, 0);
        for (int i = 0; i < 300; i++) {
            byte[] d = BluetoothBroker.Client.gattNext(g, 2000, meta);
            check(d != null && meta[0] == 1 && d[0] == (byte) i, "gatt: notification " + i + " in order");
        }
        check(BluetoothBroker.Client.gattNext(g, 2000, meta) != null && meta[0] == 3 && meta[2] == 185,
                "gatt: an MTU event");
        check(BluetoothBroker.Client.gattNext(g, 2000, meta) != null && meta[0] == 2 && meta[2] == 0,
                "gatt: the link went down");

        // Another process may not use the app's connection.
        Raw other = new Raw(OTHER, service);
        callers.add(OTHER.pid, "fixture.other", 34, BluetoothBroker.CONNECT);
        other.attach();
        Parcel r = call(other.broker, BluetoothBroker.SUBMIT, g, BluetoothBroker.OP_GATT_READ, 1, 3);
        r.readException();
        check(!r.readBoolean(), "gatt: another process's SUBMIT does not know the handle");
        r = call(other.broker, BluetoothBroker.QUERY, g, BluetoothBroker.QUERY_GATT_MTU);
        r.readException();
        check(!r.readBoolean(), "gatt: nor its QUERY");

        // The service checks BLUETOOTH_CONNECT for each request.
        app.granted.remove(BluetoothBroker.CONNECT);
        check(BluetoothBroker.Client.gattRead(g, 1, 3, status) == null && status[0] == BluetoothBroker.GATT_FAILURE,
                "gatt: a read is refused without BLUETOOTH_CONNECT");
        check(BluetoothBroker.Client.gattOpen(1, 0, hr) == 0 && hr[0] == BluetoothBroker.E_ACCESSDENIED,
                "gatt: a connection is refused without BLUETOOTH_CONNECT");
        app.target = 30;
        app.granted.add(BluetoothBroker.LEGACY);
        check(BluetoothBroker.Client.gattRead(g, 1, 3, status) != null && status[0] == 0,
                "gatt: BLUETOOTH below API 31");
        app.target = 34;
        app.granted.add(BluetoothBroker.CONNECT);

        BluetoothBroker.Client.gattClose(g);
        check(radio.gatts.get(nat).closed, "gatt: close closes the native connection");
        check(BluetoothBroker.Client.gattNext(g, 1000, meta) != null && meta[0] == 5, "gatt: closed reads closed");
        check(BluetoothBroker.Client.gattMtu(g) == 23 && BluetoothBroker.Client.gattConnect(g, 1, mtu)
                == BluetoothBroker.E_HANDLE, "gatt: a closed handle answers as an unknown one");

        // A connection waits for the device on the worker: the service's calls answer
        // meanwhile, and close() from another thread ends the wait.
        radio.holdConnect = new java.util.concurrent.CountDownLatch(1);
        long g2 = BluetoothBroker.Client.gattOpen(2, 0, hr);
        long nat2 = radio.gatts.keySet().stream().filter(k -> k != nat).findFirst().get();
        int[] result = {1};
        Thread connecting = new Thread(() -> result[0] = BluetoothBroker.Client.gattConnect(g2, 30000, new int[1]));
        connecting.start();
        Thread.sleep(200);
        long t0 = System.nanoTime();
        check(BluetoothBroker.Client.gattMtu(g2) == 247 && BluetoothBroker.Client.gattNext(g2, 0, meta) == null,
                "gatt: the service answers while a connection waits");
        check((System.nanoTime() - t0) / 1_000_000 < 500, "gatt: at once");
        Raw raw = new Raw(APP, service);
        int accepted = 0;
        for (int i = 0; i < BluetoothBroker.MAX_PENDING_OPS + 2; i++) {
            r = call(raw.broker, BluetoothBroker.SUBMIT, g2, BluetoothBroker.OP_GATT_PHY);
            r.readException();
            check(r.readBoolean(), "gatt: SUBMIT knows the handle");
            if (r.readLong() > 0) accepted++;
        }
        check(accepted == BluetoothBroker.MAX_PENDING_OPS - 1,
                "gatt: at most " + BluetoothBroker.MAX_PENDING_OPS + " operations wait on a handle (" + accepted + ")");
        t0 = System.nanoTime();
        BluetoothBroker.Client.gattClose(g2);
        connecting.join(5000);
        check(!connecting.isAlive() && result[0] != 0, "gatt: close ends a waiting connect");
        check((System.nanoTime() - t0) / 1_000_000 < 1000, "gatt: promptly");
        check(radio.gatts.get(nat2).closed, "gatt: and closes the native connection");
        radio.holdConnect = null;

        // Windows cannot open the device.
        radio.gattOpenHr = 0x8007048F;
        check(BluetoothBroker.Client.gattOpen(3, 0, hr) == 0 && hr[0] == 0x8007048F, "gatt: Windows' HRESULT");
        radio.gattOpenHr = 1;
        long g3 = BluetoothBroker.Client.gattOpen(3, 1, hr);
        check(g3 != 0 && hr[0] == 1, "gatt: an opening's success code (found with the other type)");
        BluetoothBroker.Client.gattClose(g3);
        radio.gattOpenHr = 0;

        // A process's limit.
        long[] all = new long[BluetoothBroker.MAX_GATT_PER_APP];
        for (int i = 0; i < all.length; i++) {
            all[i] = BluetoothBroker.Client.gattOpen(100 + i, 0, hr);
            check(all[i] != 0, "gatt: connection " + i + " within the limit");
        }
        check(BluetoothBroker.Client.gattOpen(99, 0, hr) == 0 && hr[0] == BluetoothBroker.E_TOO_MANY,
                "gatt: one more is refused");
        for (long h : all) BluetoothBroker.Client.gattClose(h);
        check(BluetoothBroker.Client.gattOpen(99, 0, hr) != 0, "gatt: closed ones free their places");

        // QUERY: a question about another kind of handle is unknown; no such question is
        // refused, with the exception alone.
        app.granted.add(BluetoothBroker.SCAN);
        long scan = BluetoothBroker.Client.scanStart(true, hr);
        app.granted.remove(BluetoothBroker.SCAN);
        r = call(raw.broker, BluetoothBroker.QUERY, scan, BluetoothBroker.QUERY_GATT_MTU);
        r.readException();
        check(!r.readBoolean() && r.dataAvail() == 0, "gatt: an MTU question about a scan");
        BluetoothBroker.Client.scanStop(scan);
        long g4 = BluetoothBroker.Client.gattOpen(98, 0, hr);
        r = call(raw.broker, BluetoothBroker.QUERY, g4, 99);
        try {
            r.readException();
            check(false, "gatt: no such question");
        } catch (IllegalArgumentException expected) {
            check(r.dataAvail() == 0, "gatt: no such question: the exception alone");
        }
        BluetoothBroker.Client.gattClose(g4);

        // Malformed arguments are refused.
        r = call(raw.broker, BluetoothBroker.OPEN, BluetoothBroker.KIND_GATT, 1L << 48, 0);
        try {
            r.readException();
            check(false, "gatt: a 49-bit address");
        } catch (IllegalArgumentException expected) {
            checks++;
        }
        System.out.println("broker: gatt");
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
        if (which.equals("all") || which.equals("gatt")) gatt();
        if (which.equals("all") || which.equals("concurrent")) concurrent();
        System.out.println("BluetoothBrokerHostTest passed: " + checks + " checks");
        System.exit(0);
    }
}
