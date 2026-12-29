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
        BluetoothBroker broker = publish(radio, callers);
        BluetoothBroker.AdapterInfo a = BluetoothBroker.Client.adapter();
        check(a != null && a.present && a.on && a.flags == 0x7f && a.maxAdvertisingDataLength == 1650,
                "adapter: presence, state and LE features from the system server");
        check(a.name.isEmpty(), "adapter: no name without BLUETOOTH_CONNECT");
        app.granted.add(BluetoothBroker.CONNECT);
        check("DESK-PC".equals(BluetoothBroker.Client.adapter().name), "adapter: name with BLUETOOTH_CONNECT");
        app.target = 31;
        check("DESK-PC".equals(BluetoothBroker.Client.adapter().name), "adapter: API 31 needs CONNECT");
        app.target = 30;
        check(BluetoothBroker.Client.adapter().name.isEmpty(), "adapter: API 30 needs BLUETOOTH, not CONNECT");
        app.granted.add(BluetoothBroker.LEGACY);
        check("DESK-PC".equals(BluetoothBroker.Client.adapter().name), "adapter: name with BLUETOOTH below 31");
        app.target = 31;
        app.granted.remove(BluetoothBroker.CONNECT);
        check(BluetoothBroker.Client.adapter().name.isEmpty(), "adapter: BLUETOOTH alone is not enough at API 31");
        app.granted.add(BluetoothBroker.CONNECT);
        app.target = 34;

        // The service reads the adapter on a worker and keeps the reading a second: ADAPTER
        // never waits for the radio; the app's process asks again until there is a reading.
        int reads = radio.adapterReads.get();
        for (int i = 0; i < 5; i++) BluetoothBroker.Client.adapter();
        check(radio.adapterReads.get() == reads, "adapter: a reading serves for a second");
        radio.holdAdapter = new java.util.concurrent.CountDownLatch(1);
        broker.invalidateAdapter();
        Raw raw = new Raw(APP, broker);
        long t0 = System.nanoTime();
        Parcel r = call(raw.broker, BluetoothBroker.ADAPTER);
        r.readException();
        check(!r.readBoolean() && r.dataAvail() == 0 && (System.nanoTime() - t0) / 1_000_000 < 500,
                "adapter: ADAPTER answers at once while the radio is read: ask again");
        BluetoothBroker.AdapterInfo[] waited = new BluetoothBroker.AdapterInfo[1];
        Thread asking = new Thread(() -> waited[0] = BluetoothBroker.Client.adapter());
        asking.start();
        Thread.sleep(200);
        check(asking.isAlive(), "adapter: the app's thread asks again meanwhile");
        radio.holdAdapter.countDown();
        radio.holdAdapter = null;
        asking.join(5000);
        check(waited[0] != null && waited[0].present && "DESK-PC".equals(waited[0].name),
                "adapter: then the reading");
        check(radio.adapterReads.get() == reads + 1, "adapter: one reading for every ask meanwhile");

        // A reading is fresh for ADAPTER_MAX_AGE_MS; an older one still answers at once while a
        // worker reads the adapter again, and the next ask has the new reading.
        radio.adapter = new BluetoothBroker.AdapterInfo(true, true, "NEW-PC", 0x7f, 1650);
        check("DESK-PC".equals(BluetoothBroker.Client.adapter().name)
                && radio.adapterReads.get() == reads + 1, "adapter: a fresh reading answers, unread");
        Thread.sleep(BluetoothBroker.ADAPTER_MAX_AGE_MS + 100);
        radio.holdAdapter = new java.util.concurrent.CountDownLatch(1);
        t0 = System.nanoTime();
        r = call(raw.broker, BluetoothBroker.ADAPTER);
        r.readException();
        check(r.readBoolean() && r.readBoolean() && r.readBoolean() && "DESK-PC".equals(r.readString())
                && (System.nanoTime() - t0) / 1_000_000 < 500,
                "adapter: an expired reading still answers at once while the radio is read again");
        r = call(raw.broker, BluetoothBroker.ADAPTER);
        r.readException();
        check(r.readBoolean(), "adapter: and again while that reading runs");
        BluetoothBroker.AdapterInfo served = BluetoothBroker.Client.adapter();
        check(served != null && "DESK-PC".equals(served.name), "adapter: and to the app");
        radio.holdAdapter.countDown();
        radio.holdAdapter = null;
        await(() -> radio.adapterReads.get() == reads + 2, "adapter: the expired reading is read again");
        await(() -> "NEW-PC".equals(BluetoothBroker.Client.adapter().name), "adapter: then the new reading");
        check(radio.adapterReads.get() == reads + 2, "adapter: one reading for the expiry");
        radio.adapter = new BluetoothBroker.AdapterInfo(true, true, "DESK-PC", 0x7f, 1650);

        // A reading that throws: no reading of the radio at each of the app's asks (one per
        // ADAPTER_FAILED_RETRY_MS), and the app's process gives up after ADAPTER_WAIT_MS.
        BluetoothBroker failing = publish(radio, callers);
        radio.adapterThrows = new IllegalStateException("the radio's reading failed");
        int before = radio.adapterReads.get();
        long[] took = {-1};
        BluetoothBroker.AdapterInfo[] none = {new BluetoothBroker.AdapterInfo(false, false, "", 0, 0)};
        Thread giving = new Thread(() -> {
            long t = System.nanoTime();
            none[0] = BluetoothBroker.Client.adapter();
            took[0] = (System.nanoTime() - t) / 1_000_000;
        });
        giving.setDaemon(true);
        giving.start();
        giving.join(BluetoothBroker.ADAPTER_WAIT_MS + 3000);
        int failedReads = radio.adapterReads.get() - before;
        check(!giving.isAlive() && none[0] == null && took[0] >= BluetoothBroker.ADAPTER_WAIT_MS - 100,
                "adapter: the app's process gives up after " + BluetoothBroker.ADAPTER_WAIT_MS + " ms ("
                        + took[0] + " ms)");
        check(failedReads >= 2 && failedReads <= 2 + BluetoothBroker.ADAPTER_WAIT_MS
                / BluetoothBroker.ADAPTER_FAILED_RETRY_MS,
                "adapter: a failing radio is read again after " + BluetoothBroker.ADAPTER_FAILED_RETRY_MS
                        + " ms, not at every ask (" + failedReads + " readings)");
        radio.adapterThrows = null;
        // An Error in a reading: the service reads again after it.
        failing.invalidateAdapter();
        Thread.UncaughtExceptionHandler handler = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((th, x) -> { });
        try {
            radio.adapterError = new LinkageError("the radio's natives");
            t0 = System.nanoTime();
            BluetoothBroker.AdapterInfo after = BluetoothBroker.Client.adapter();
            long ms = (System.nanoTime() - t0) / 1_000_000;
            check(after != null && "DESK-PC".equals(after.name) && radio.adapterError == null
                    && ms < BluetoothBroker.ADAPTER_FAILED_RETRY_MS + 1500,
                    "adapter: a reading that threw an Error is read again (" + ms + " ms)");
        } finally {
            Thread.setDefaultUncaughtExceptionHandler(handler);
        }
        broker = publish(radio, callers);

        radio.adapter = new BluetoothBroker.AdapterInfo(false, false, "", 0, 31);
        broker.invalidateAdapter();
        a = BluetoothBroker.Client.adapter();
        check(a != null && !a.present && !a.on, "adapter: no radio");
        radio.adapter = new BluetoothBroker.AdapterInfo(true, true, "x".repeat(400), 3, 31);
        broker.invalidateAdapter();
        check(BluetoothBroker.Client.adapter().name.length() == BluetoothBroker.MAX_NAME_CHARS,
                "adapter: a long name is cut to 248 characters");

        // WindowsBluetooth's app-side branch takes the adapter from the broker.
        radio.adapter = new BluetoothBroker.AdapterInfo(true, false, "DESK-PC", 0x13, 251);
        broker.invalidateAdapter();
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
        adapterCache();
        System.out.println("broker: adapter");
    }

    /** A broker that answers {@code name}'s adapter, running {@code during} as it reads. */
    static void publishAdapter(String name, Runnable during) {
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, SYSTEM.export(new android.os.Binder() {
                @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
                    during.run();
                    reply.writeNoException();
                    reply.writeBoolean(true);
                    reply.writeBoolean(true);
                    reply.writeBoolean(true);
                    reply.writeString(name);
                    reply.writeInt(0);
                    reply.writeInt(31);
                    return true;
                }
            }, APP));
        }
        BluetoothBroker.Client.forget();
    }

    /**
     * WindowsBluetooth.adapter(0), as the watch reads the radio on Windows' change signal:
     * never another thread's reading kept within the same millisecond; never a reading that
     * a switch (invalidate) overtook, or that started before the kept one, kept for the next
     * caller.
     */
    static void adapterCache() throws Exception {
        java.lang.reflect.Field kept = WindowsBluetooth.class.getDeclaredField("sAdapter");
        java.lang.reflect.Field keptAt = WindowsBluetooth.class.getDeclaredField("sAdapterAt");
        kept.setAccessible(true);
        keptAt.setAccessible(true);
        // Another thread's reading of this very millisecond (the radio on, before a switch).
        kept.set(null, new WindowsBluetooth.Adapter(true, true, 0, "before", 0, 31, "before", 0));
        keptAt.setLong(null, System.nanoTime() / 1_000_000);
        check(WindowsBluetooth.adapter(60_000).via.equals("before"), "adapter(60 s) answers a kept reading");
        kept.set(null, new WindowsBluetooth.Adapter(true, true, 0, "before", 0, 31, "before", 0));
        keptAt.setLong(null, System.nanoTime() / 1_000_000);
        check(WindowsBluetooth.adapter(0).via.equals("no natives"),
                "adapter(0) reads now, never a reading kept within the same millisecond");
        // A reading that started before the kept one does not replace it.
        kept.set(null, new WindowsBluetooth.Adapter(true, true, 0, "later", 0, 31, "later", 0));
        keptAt.setLong(null, System.nanoTime() / 1_000_000 + 60_000);
        check(WindowsBluetooth.adapter(0).via.equals("no natives")
                && ((WindowsBluetooth.Adapter) kept.get(null)).via.equals("later"),
                "an earlier reading answers its caller and keeps the later one");
        keptAt.setLong(null, 0);

        // The radio switched while the reading ran: that reading answers its caller, and the
        // next caller reads again.
        appSide(true);
        try {
            WindowsBluetooth.invalidate();
            publishAdapter("OVERTAKEN", WindowsBluetooth::invalidate);
            check(WindowsBluetooth.adapter(0).name.equals("OVERTAKEN"), "the reading answers its caller");
            check(WindowsBluetooth.cachedAdapter(60_000) == null,
                    "a reading that a switch overtook is not kept");
            publishAdapter("STEADY", () -> { });
            check(WindowsBluetooth.adapter(60_000).name.equals("STEADY")
                    && WindowsBluetooth.cachedAdapter(60_000) != null
                    && WindowsBluetooth.cachedAdapter(60_000).name.equals("STEADY"),
                    "without a switch the reading is kept");
        } finally {
            appSide(false);
            synchronized (ServiceManager.SERVICES) {
                ServiceManager.SERVICES.remove(BluetoothBroker.NAME);
            }
            BluetoothBroker.Client.forget();
            WindowsBluetooth.invalidate();
        }
        System.out.println("broker: adapter cache");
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

    /** Whether the app's process still has the scan at the service (a look that takes nothing). */
    static boolean reusedKnownByApp(long scan) {
        long[] meta = new long[6];
        return BluetoothBroker.Client.scanNext(scan, 0, meta) != null || meta[5] == 0;
    }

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
        app.target = 31;
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(91, -50, (byte) 91));
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 91,
                "scan: neverForLocation counts from API 31");
        app.neverForLocation = false;
        app.granted.add(BluetoothBroker.COARSE);
        for (int target : new int[] {34, 29}) {
            app.target = target;
            radio.scans.get(nat).queue.add(new FakeRadio.Ad(92, -50, (byte) 92));
            Thread.sleep(100);
            check(BluetoothBroker.Client.scanNext(scan, 200, meta) == null,
                    "scan: ACCESS_COARSE_LOCATION alone is not enough at API " + target);
        }
        app.target = 28;
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(10, -50, (byte) 10));
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 10,
                "scan: ACCESS_COARSE_LOCATION below API 29");
        app.target = 34;
        app.granted.add(BluetoothBroker.FINE);

        // Advertisements the app has not pulled: the newest SCAN_QUEUE are kept.
        int over = 10;
        for (int i = 0; i < BluetoothBroker.SCAN_QUEUE + over; i++) {
            radio.scans.get(nat).queue.add(new FakeRadio.Ad(i, -50, (byte) i));
        }
        await(() -> radio.scans.get(nat).queue.isEmpty(), "scan: the pump read them all");
        Thread.sleep(100);
        for (int i = over; i < BluetoothBroker.SCAN_QUEUE + over; i++) {
            byte[] d = BluetoothBroker.Client.scanNext(scan, 2000, meta);
            if (d == null || meta[0] != i) check(false, "scan: kept report " + i + " (got " + meta[0] + ")");
        }
        check(BluetoothBroker.Client.scanNext(scan, 100, meta) == null && meta[5] == 0,
                "scan: the oldest " + over + " of " + (BluetoothBroker.SCAN_QUEUE + over) + " were dropped");

        // A PULL's reply is bounded by bytes: long advertisements come fewer at a time.
        Raw self = new Raw(APP, service);
        for (int i = 0; i < 100; i++) {
            byte[] big = new byte[BluetoothBroker.MAX_ADVERTISEMENT_BYTES];
            big[0] = (byte) i;
            radio.scans.get(nat).queue.add(new FakeRadio.Ad(i, -50, big));
        }
        await(() -> radio.scans.get(nat).queue.isEmpty(), "scan: the pump read the long ones");
        Thread.sleep(100);
        Parcel pulled = call(self.broker, BluetoothBroker.PULL, scan);
        int size = pulled.dataSize();
        pulled.readException();
        check(pulled.readBoolean() && pulled.readInt() == 0, "scan: a PULL of long advertisements");
        int first = pulled.readInt();
        check(first > 0 && first < BluetoothBroker.SCAN_BATCH
                && first * (BluetoothBroker.MAX_ADVERTISEMENT_BYTES + BluetoothBroker.REPORT_OVERHEAD)
                        <= BluetoothBroker.MAX_PULL_BYTES
                && size <= BluetoothBroker.MAX_PULL_BYTES + 1024,
                "scan: " + first + " long advertisements in a reply of " + size + " bytes");
        for (int i = first; i < 100; i++) {
            byte[] d = BluetoothBroker.Client.scanNext(scan, 2000, meta);
            if (d == null || meta[0] != i || d[0] != (byte) i) check(false, "scan: long report " + i);
        }
        checks++;

        // Another process may not use or close the app's scan.
        Raw other = new Raw(OTHER, service);
        callers.add(OTHER.pid, "fixture.other", 34, BluetoothBroker.SCAN, BluetoothBroker.FINE);
        other.attach();
        check(!other.known(scan), "scan: another process's PULL does not know the handle");
        other.close(scan);
        Thread.sleep(100);
        check(!radio.scans.get(nat).stopped, "scan: another process's CLOSE does nothing");
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(11, -50, (byte) 11));
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 11,
                "scan: still the app's");
        // Nor may a process with the app's pid but another uid (the pid used again).
        Raw reused = new Raw(new HostProcess(APP.pid, APP.uid + 1), service);
        check(!reused.known(scan), "scan: a process of the app's pid and another uid does not know it");
        reused.close(scan);
        Thread.sleep(100);
        check(!radio.scans.get(nat).stopped && reusedKnownByApp(scan), "scan: nor closes it");
        // Nor another process of the app's uid (the app's other process).
        Raw sibling = new Raw(new HostProcess(APP.pid + 7, APP.uid), service);
        check(!sibling.known(scan), "scan: another process of the app's uid does not know it");
        sibling.close(scan);
        Thread.sleep(100);
        check(!radio.scans.get(nat).stopped && reusedKnownByApp(scan), "scan: nor closes it either");
        try {
            reused.open(BluetoothBroker.KIND_SCAN, true);
            check(false, "scan: a process of the app's pid and another uid opens as the app");
        } catch (IllegalStateException expected) {
            checks++;  // it has not attached: the app's attachment is not its own
        }

        // Windows ends the scan: the queued reports first, then its HRESULT.
        radio.scans.get(nat).queue.add(new FakeRadio.Ad(12, -50, (byte) 12));
        Thread.sleep(100);
        radio.endScan(nat, 0x80070015);
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) != null && meta[0] == 12,
                "scan: a report before the end");
        check(BluetoothBroker.Client.scanNext(scan, 2000, meta) == null && meta[5] == 0x80070015,
                "scan: then Windows' HRESULT");
        BluetoothBroker.Client.scanStop(scan);
        await(() -> radio.scans.get(nat).stopped, "scan: stop stops the native scan");
        check(BluetoothBroker.Client.scanNext(scan, 0, meta) == null && meta[5] == BluetoothBroker.E_HANDLE,
                "scan: a stopped handle answers E_HANDLE");
        check(BluetoothBroker.Client.scanNext(424242, 0, meta) == null && meta[5] == BluetoothBroker.E_HANDLE,
                "scan: an unknown handle answers E_HANDLE");

        // Permissions at the service.
        app.granted.remove(BluetoothBroker.SCAN);
        check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == BluetoothBroker.E_ACCESSDENIED,
                "scan: refused without BLUETOOTH_SCAN (API 31+)");
        app.granted.add(BluetoothBroker.ADMIN);
        app.target = 31;
        check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == BluetoothBroker.E_ACCESSDENIED,
                "scan: BLUETOOTH_ADMIN is not enough at API 31");
        app.target = 30;
        check(BluetoothBroker.Client.scanStart(true, hr) != 0, "scan: BLUETOOTH_ADMIN below API 31");
        app.granted.remove(BluetoothBroker.ADMIN);
        check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == BluetoothBroker.E_ACCESSDENIED,
                "scan: refused without BLUETOOTH_ADMIN below API 31");
        app.granted.add(BluetoothBroker.SCAN);
        app.target = 31;
        long at31 = BluetoothBroker.Client.scanStart(true, hr);
        check(at31 != 0, "scan: BLUETOOTH_SCAN at API 31");
        BluetoothBroker.Client.scanStop(at31);
        app.target = 34;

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

        // A PULL that gives no valid answer ends the scan here and closes it at the service:
        // more than a batch, or more than MAX_PULL_BYTES of reports.
        BluetoothBroker real = new BluetoothBroker(radio, callers);
        int[] corrupt = {0};
        android.os.Binder corrupting = new android.os.Binder() {
            @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws android.os.RemoteException {
                if (code == BluetoothBroker.PULL && corrupt[0] != 0) {
                    reply.writeNoException();
                    reply.writeBoolean(true);
                    reply.writeInt(0);
                    int count = corrupt[0] == 1 ? BluetoothBroker.SCAN_BATCH + 1 : corrupt[0];
                    reply.writeInt(count);
                    if (corrupt[0] == 1) return true;
                    for (int i = 0; i < count; i++) {
                        for (int k = 0; k < 5; k++) reply.writeLong(k == 0 ? i : 0);
                        reply.writeByteArray(new byte[BluetoothBroker.MAX_ADVERTISEMENT_BYTES]);
                    }
                    return true;
                }
                return real.transact(code, data, reply, flags);
            }
        };
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, SYSTEM.export(corrupting, APP));
        }
        BluetoothBroker.Client.forget();
        int perReport = BluetoothBroker.MAX_ADVERTISEMENT_BYTES + BluetoothBroker.REPORT_OVERHEAD;
        int fits = BluetoothBroker.MAX_PULL_BYTES / perReport;
        for (int mode : new int[] {1, fits + 1}) {
            long victim = BluetoothBroker.Client.scanStart(true, hr);
            long natVictim = radio.scans.entrySet().stream().filter(en -> !en.getValue().stopped)
                    .map(java.util.Map.Entry::getKey).max(Long::compare).get();
            corrupt[0] = mode;
            check(BluetoothBroker.Client.scanNext(victim, 100, meta) == null
                    && meta[5] == BluetoothBroker.E_HANDLE,
                    "scan: a PULL without a valid answer ends the scan (" + mode + ")");
            corrupt[0] = 0;
            await(() -> radio.scans.get(natVictim).stopped, "scan: and closes it at the service");
        }
        // As many long advertisements as MAX_PULL_BYTES holds are an answer.
        long kept = BluetoothBroker.Client.scanStart(true, hr);
        corrupt[0] = fits;
        check(BluetoothBroker.Client.scanNext(kept, 100, meta) != null && meta[0] == 0,
                "scan: " + fits + " long advertisements are an answer");
        corrupt[0] = 0;
        BluetoothBroker.Client.scanStop(kept);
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

        // A ring that fails without the process's death (its buffer full) is lost, nothing more.
        check(raw.known(opened[0]), "a look arms the next ring");
        raw.process.incomingLimit = 0;
        try {
            radio.scans.get(nat).queue.add(new FakeRadio.Ad(4, -1, (byte) 4));
            Thread.sleep(200);
            check(raw.rings.get() == base + 2 && !radio.scans.get(nat).stopped,
                    "a ring too large for the process fails alone: the scan runs on");
        } finally {
            raw.process.incomingLimit = Integer.MAX_VALUE;
        }
        check(raw.known(opened[0]), "and is still the process's");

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

        // CLOSE answers at once: the native close (which may wait) runs on a worker.
        long[] fourth = raw.open(BluetoothBroker.KIND_SCAN, true);
        check(raw.collect(fourth[0], fourth[1])[2] == 1, "a scan to close");
        long natFourth = radio.scans.keySet().stream().filter(k -> !radio.scans.get(k).stopped && k != nat)
                .findFirst().get();
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        t0 = System.nanoTime();
        raw.close(fourth[0]);
        took = (System.nanoTime() - t0) / 1_000_000;
        check(took < 500 && !radio.scans.get(natFourth).stopped,
                "CLOSE answers while the native close waits (" + took + " ms)");
        check(!raw.known(fourth[0]), "and the handle is gone at once");
        radio.holdClose.countDown();
        radio.holdClose = null;
        await(() -> radio.scans.get(natFourth).stopped, "then the native scan stops");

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
        check(BluetoothBroker.Client.gattMtu(g) == 185, "gatt: the MTU query answers the event's MTU");
        check(BluetoothBroker.Client.gattNext(g, 2000, meta) != null && meta[0] == 2 && meta[2] == 0,
                "gatt: the link went down");

        // Events the app has not pulled: the newest GATT_QUEUE are kept.
        int over = 10;
        for (int i = 0; i < BluetoothBroker.GATT_QUEUE + over; i++) {
            radio.gatts.get(nat).event(1, 3, i, (byte) i);
        }
        await(() -> radio.gatts.get(nat).events.isEmpty(), "gatt: the pump read them all");
        Thread.sleep(100);
        for (int i = over; i < BluetoothBroker.GATT_QUEUE + over; i++) {
            byte[] d = BluetoothBroker.Client.gattNext(g, 2000, meta);
            if (d == null || meta[2] != i) check(false, "gatt: kept event " + i + " (got " + meta[2] + ")");
        }
        check(BluetoothBroker.Client.gattNext(g, 100, meta) == null && meta[0] == 0,
                "gatt: the oldest " + over + " of " + (BluetoothBroker.GATT_QUEUE + over) + " were dropped");

        // A PULL's reply is bounded by bytes: long notifications come fewer at a time.
        Raw self = new Raw(APP, service);
        for (int i = 0; i < 100; i++) {
            byte[] big = new byte[BluetoothBroker.MAX_GATT_VALUE];
            big[0] = (byte) i;
            radio.gatts.get(nat).event(1, 3, i, big);
        }
        await(() -> radio.gatts.get(nat).events.isEmpty(), "gatt: the pump read the long ones");
        Thread.sleep(100);
        Parcel pulled = call(self.broker, BluetoothBroker.PULL, g);
        int size = pulled.dataSize();
        pulled.readException();
        check(pulled.readBoolean() && !pulled.readBoolean(), "gatt: a PULL of long notifications");
        int first = pulled.readInt();
        check(first > 0 && first < BluetoothBroker.GATT_BATCH
                && first * (BluetoothBroker.MAX_GATT_VALUE + BluetoothBroker.REPORT_OVERHEAD)
                        <= BluetoothBroker.MAX_PULL_BYTES
                && size <= BluetoothBroker.MAX_PULL_BYTES + 1024,
                "gatt: " + first + " long notifications in a reply of " + size + " bytes");
        for (int i = first; i < 100; i++) {
            byte[] d = BluetoothBroker.Client.gattNext(g, 2000, meta);
            if (d == null || meta[2] != i || d.length != BluetoothBroker.MAX_GATT_VALUE || d[0] != (byte) i) {
                check(false, "gatt: long notification " + i);
            }
        }
        checks++;

        // The service bounds a written value itself.
        Parcel r0 = call(self.broker, BluetoothBroker.SUBMIT, g, BluetoothBroker.OP_GATT_WRITE, 1, 3,
                new byte[BluetoothBroker.MAX_GATT_VALUE + 1], true);
        try {
            r0.readException();
            check(false, "gatt: a value of " + (BluetoothBroker.MAX_GATT_VALUE + 1) + " bytes at the service");
        } catch (IllegalArgumentException expected) {
            checks++;
        }
        check(BluetoothBroker.Client.gattWrite(g, 1, 3, new byte[BluetoothBroker.MAX_GATT_VALUE], true) == 0
                && radio.gatts.get(nat).writes.size() == 3, "gatt: a value of " + BluetoothBroker.MAX_GATT_VALUE
                + " bytes is written");

        // A transaction too large for binder fails alone: the process keeps its handles.
        long sideScan;
        app.granted.add(BluetoothBroker.SCAN);
        sideScan = BluetoothBroker.Client.scanStart(true, hr);
        app.granted.remove(BluetoothBroker.SCAN);
        HostProcess.transactionLimit = 1024;
        try {
            check(BluetoothBroker.Client.gattWrite(g, 1, 3, new byte[2000], true) == BluetoothBroker.GATT_FAILURE,
                    "gatt: a write too large for binder fails");
        } finally {
            HostProcess.transactionLimit = HostProcess.DEFAULT_TRANSACTION_LIMIT;
        }
        v = BluetoothBroker.Client.gattRead(g, 1, 3, status);
        check(status[0] == 0 && v != null && v.length == BluetoothBroker.MAX_GATT_VALUE,
                "gatt: the connection is still open after it");
        long[] sideMeta = new long[6];
        check(BluetoothBroker.Client.scanNext(sideScan, 0, sideMeta) == null && sideMeta[5] == 0,
                "gatt: and the process's other handles (a scan still runs)");
        BluetoothBroker.Client.scanStop(sideScan);

        // Discovery's lines are bounded by their bytes on the wire too, for the reply's size.
        String[] wide = new String[1000];
        for (int i = 0; i < wide.length; i++) {
            wide[i] = String.format("%04d", i) + "x".repeat(BluetoothBroker.MAX_GATT_LINE - 4);
        }
        radio.database = wide;
        lines = BluetoothBroker.Client.gattDiscover(g, status);
        int fit = BluetoothBroker.MAX_GATT_DISCOVERY_BYTES / BluetoothBroker.wireBytes(wide[0]);
        check(status[0] == 0 && lines.length == fit && lines[fit - 1].equals(wide[fit - 1]),
                "gatt: a database of long lines is cut at " + fit + " lines (" + lines.length + ")");
        String[] many = new String[BluetoothBroker.MAX_GATT_LINES];
        for (int i = 0; i < many.length; i++) many[i] = i + "\t00002a19-0000-1000-8000-00805f9b34fb\t3\t18";
        radio.database = many;
        r0 = call(self.broker, BluetoothBroker.SUBMIT, g, BluetoothBroker.OP_GATT_DISCOVER);
        r0.readException();
        check(r0.readBoolean(), "gatt: a discovery to collect");
        long discovery = r0.readLong();
        Parcel collected;
        long end = System.nanoTime() + 5_000_000_000L;
        for (;;) {
            collected = call(self.broker, BluetoothBroker.COLLECT, g, discovery);
            collected.readException();
            check(collected.readBoolean(), "gatt: the discovery's handle");
            if (collected.readInt() == 1 || System.nanoTime() > end) break;
            Thread.sleep(5);
        }
        int collectedSize = collected.dataSize();
        collected.setDataPosition(0);
        collected.readException();
        collected.readBoolean();
        collected.readInt();
        BluetoothBroker.Result discovered = BluetoothBroker.Result.read(collected);
        check(discovered != null && discovered.lines.length > 0 && discovered.lines.length < many.length
                && collectedSize <= BluetoothBroker.MAX_GATT_DISCOVERY_BYTES + 1024,
                "gatt: " + (discovered == null ? -1 : discovered.lines.length) + " of " + many.length
                        + " attributes in a COLLECT of " + collectedSize + " bytes");
        radio.database = FakeRadio.DATABASE;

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
        await(() -> radio.gatts.get(nat).closed, "gatt: close closes the native connection");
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
        check(BluetoothBroker.Client.gattMtu(g2) == BluetoothBroker.GATT_MTU_DEFAULT
                && BluetoothBroker.Client.gattNext(g2, 0, meta) == null,
                "gatt: the service answers while a connection waits (the default MTU until it connects)");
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
        await(() -> radio.gatts.get(nat2).closed, "gatt: and closes the native connection");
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
        r = call(raw.broker, BluetoothBroker.QUERY, g4, BluetoothBroker.QUERY_RFCOMM_AVAILABLE);
        r.readException();
        check(!r.readBoolean() && r.dataAvail() == 0, "gatt: an RFCOMM question about a GATT handle");
        r = call(raw.broker, BluetoothBroker.QUERY, g4, 99);
        try {
            r.readException();
            check(false, "gatt: no such question");
        } catch (IllegalArgumentException expected) {
            check(r.dataAvail() == 0, "gatt: no such question: the exception alone");
        }
        BluetoothBroker.Client.gattClose(g4);

        // Results not collected count with those waiting: an app that never collects cannot
        // have the service keep more than MAX_PENDING_OPS of them.
        long g5 = BluetoothBroker.Client.gattOpen(97, 0, hr);
        long[] tickets = new long[BluetoothBroker.MAX_PENDING_OPS];
        for (int i = 0; i < tickets.length; i++) {
            r = call(raw.broker, BluetoothBroker.SUBMIT, g5, BluetoothBroker.OP_GATT_PHY);
            r.readException();
            check(r.readBoolean(), "gatt: SUBMIT knows the handle");
            tickets[i] = r.readLong();
            check(tickets[i] > 0, "gatt: operation " + i + " within the bound");
        }
        long lastTicket = tickets[tickets.length - 1];
        Thread.sleep(200);  // every one has run: its result waits to be collected
        r = call(raw.broker, BluetoothBroker.SUBMIT, g5, BluetoothBroker.OP_GATT_PHY);
        r.readException();
        check(r.readBoolean() && r.readLong() == 0,
                "gatt: " + BluetoothBroker.MAX_PENDING_OPS + " results done and not collected hold the bound");
        check(BluetoothBroker.Client.gattPhy(g5, phy) == BluetoothBroker.GATT_FAILURE,
                "gatt: the app's own request is refused meanwhile");
        check(raw.collect(g5, lastTicket)[0] == 1, "gatt: a result collected");
        r = call(raw.broker, BluetoothBroker.SUBMIT, g5, BluetoothBroker.OP_GATT_PHY);
        r.readException();
        check(r.readBoolean() && r.readLong() > 0, "gatt: frees a place");
        BluetoothBroker.Client.gattClose(g5);

        // The MTU: an MTU event the pump took during the connect is newer than the connect's
        // MTU; a failed connect's MTU is never the connection's.
        long g6 = BluetoothBroker.Client.gattOpen(96, 0, hr);
        FakeRadio.Gatt fake6 = radio.gatts.values().stream().filter(x -> x.address == 96).findFirst().get();
        fake6.duringConnect = () -> {
            fake6.event(3, 0, 185);
            try {
                await(() -> {
                    try {
                        Parcel p = call(raw.broker, BluetoothBroker.QUERY, g6, BluetoothBroker.QUERY_GATT_MTU);
                        p.readException();
                        return p.readBoolean() && p.readInt() == 185;
                    } catch (Exception x) {
                        throw new AssertionError(x);
                    }
                }, "gatt: the pump took the MTU event during the connect");
            } catch (Exception x) {
                throw new AssertionError(x);
            }
        };
        check(BluetoothBroker.Client.gattConnect(g6, 30000, mtu) == 0 && mtu[0] == 247,
                "gatt: the connect answers its own MTU");
        check(BluetoothBroker.Client.gattMtu(g6) == 185,
                "gatt: the MTU query answers the event's newer MTU (" + BluetoothBroker.Client.gattMtu(g6) + ")");
        BluetoothBroker.Client.gattClose(g6);
        long g7 = BluetoothBroker.Client.gattOpen(95, 0, hr);
        radio.gatts.values().stream().filter(x -> x.address == 95).findFirst().get().connectHr = 0x80070079;
        check(BluetoothBroker.Client.gattConnect(g7, 30000, mtu) == 0x80070079,
                "gatt: a failed connect's HRESULT");
        check(BluetoothBroker.Client.gattMtu(g7) == BluetoothBroker.GATT_MTU_DEFAULT,
                "gatt: and the connection's MTU stays the default");
        BluetoothBroker.Client.gattClose(g7);

        // Malformed arguments are refused.
        r = call(raw.broker, BluetoothBroker.OPEN, BluetoothBroker.KIND_GATT, 1L << 48, 0);
        try {
            r.readException();
            check(false, "gatt: a 49-bit address");
        } catch (IllegalArgumentException expected) {
            checks++;
        }

        // The app's process checks the service's answers: a PULL of more than MAX_PULL_BYTES
        // of events, and discovery lines past MAX_GATT_DISCOVERY_BYTES, are no answer.
        int[] forge = {0};
        android.os.Binder forging = new android.os.Binder() {
            @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                    throws android.os.RemoteException {
                if (code == BluetoothBroker.PULL && forge[0] > 0) {
                    reply.writeNoException();
                    reply.writeBoolean(true);
                    reply.writeBoolean(false);
                    reply.writeInt(forge[0]);
                    for (int i = 0; i < forge[0]; i++) {
                        reply.writeInt(1);
                        reply.writeInt(3);
                        reply.writeInt(i);
                        reply.writeByteArray(new byte[BluetoothBroker.MAX_GATT_VALUE]);
                    }
                    return true;
                }
                if (code == BluetoothBroker.COLLECT && forge[0] < 0) {
                    data.setDataPosition(0);
                    data.enforceInterface(BluetoothBroker.DESCRIPTOR);
                    long handle = data.readLong();
                    long ticket = data.readLong();
                    Parcel inner = Parcel.obtain();
                    Parcel innerReply = Parcel.obtain();
                    inner.writeInterfaceToken(BluetoothBroker.DESCRIPTOR);
                    inner.writeLong(handle);
                    inner.writeLong(ticket);
                    service.transact(code, inner, innerReply, flags);
                    innerReply.readException();
                    boolean known = innerReply.readBoolean();
                    int state = innerReply.readInt();
                    reply.writeNoException();
                    reply.writeBoolean(known);
                    reply.writeInt(state);
                    if (state == 1) {
                        String[] forged = new String[-forge[0]];
                        for (int i = 0; i < forged.length; i++) {
                            forged[i] = String.format("%04d", i) + "x".repeat(BluetoothBroker.MAX_GATT_LINE - 4);
                        }
                        new BluetoothBroker.Result(0).with(forged).write(reply);
                    }
                    return true;
                }
                return service.transact(code, data, reply, flags);
            }
        };
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, SYSTEM.export(forging, APP));
        }
        BluetoothBroker.Client.forget();
        int perEvent = BluetoothBroker.MAX_GATT_VALUE + BluetoothBroker.REPORT_OVERHEAD;
        int eventsFit = BluetoothBroker.MAX_PULL_BYTES / perEvent;
        for (int count : new int[] {eventsFit, eventsFit + 1}) {
            long forged = BluetoothBroker.Client.gattOpen(94, 0, hr);
            long natForged = radio.gatts.entrySet().stream().filter(en -> en.getValue().address == 94
                    && !en.getValue().closed).findFirst().get().getKey();
            forge[0] = count;
            byte[] d = BluetoothBroker.Client.gattNext(forged, 100, meta);
            forge[0] = 0;
            if (count == eventsFit) {
                check(d != null && meta[0] == 1 && d.length == BluetoothBroker.MAX_GATT_VALUE,
                        "gatt: " + count + " long events are an answer");
                BluetoothBroker.Client.gattClose(forged);
            } else {
                check(d != null && meta[0] == BluetoothBroker.EVENT_CLOSED,
                        "gatt: " + count + " long events are no answer: the connection ends");
            }
            await(() -> radio.gatts.get(natForged).closed, "gatt: and closes at the service");
        }
        int linesFit = BluetoothBroker.MAX_GATT_DISCOVERY_BYTES
                / BluetoothBroker.wireBytes("x".repeat(BluetoothBroker.MAX_GATT_LINE));
        long forgedDiscovery = BluetoothBroker.Client.gattOpen(93, 0, hr);
        forge[0] = -linesFit;
        lines = BluetoothBroker.Client.gattDiscover(forgedDiscovery, status);
        check(status[0] == 0 && lines.length == linesFit, "gatt: " + linesFit + " long lines are an answer");
        forge[0] = -(linesFit + 1);
        lines = BluetoothBroker.Client.gattDiscover(forgedDiscovery, status);
        check(status[0] == BluetoothBroker.GATT_FAILURE && lines.length == 0,
                "gatt: " + (linesFit + 1) + " long lines are no answer");
        forge[0] = 0;
        BluetoothBroker.Client.gattClose(forgedDiscovery);
        System.out.println("broker: gatt");
    }

    // --- RFCOMM -----------------------------------------------------------------------------

    static final String SPP = "00001101-0000-1000-8000-00805f9b34fb";

    static byte[] pattern(int n, int seed) {
        byte[] b = new byte[n];
        for (int i = 0; i < n; i++) b[i] = (byte) (i * 31 + seed);
        return b;
    }

    /** Reads exactly {@code n} bytes through the broker. */
    static byte[] readFully(long socket, int n) {
        byte[] out = new byte[n];
        int at = 0;
        while (at < n) {
            int got = BluetoothBroker.Client.rfcommRead(socket, out, at, Math.min(n - at, 3000));
            if (got <= 0) throw new AssertionError("read ended at " + at + " of " + n + ": " + got);
            at += got;
        }
        return out;
    }

    static void rfcomm() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        FakeCallers.App app = callers.add(APP.pid, "fixture.app", 34, BluetoothBroker.CONNECT);
        BluetoothBroker service = publish(radio, callers);
        int[] hr = new int[1];
        long sock = BluetoothBroker.Client.rfcommOpen(0x00025B00A5A5L, SPP, -1, true, hr);
        check(sock > 0 && hr[0] == 0, "rfcomm: opened through the broker");
        long nat = radio.sockets.keySet().iterator().next();
        FakeRadio.Socket peer = radio.sockets.get(nat);
        check(peer.remote == 0x00025B00A5A5L && SPP.equals(peer.uuid) && peer.channel == -1 && peer.secure,
                "rfcomm: the device, UUID, channel and security");
        int[] channel = new int[1];
        check(BluetoothBroker.Client.rfcommConnect(sock, channel) == 0 && channel[0] == 5, "rfcomm: connected, channel");
        channel[0] = 0;
        check(BluetoothBroker.Client.rfcommConnect(sock, channel) == 0 && channel[0] == 5 && peer.connects.get() == 1,
                "rfcomm: connecting a connected socket answers S_OK and its channel, as Windows' Connect()");

        // Writes, the large one in 64 KiB transactions.
        byte[] big = pattern(200_000, 7);
        check(BluetoothBroker.Client.rfcommWrite(sock, new byte[] {1, 2, 3}, 0, 3) == 3, "rfcomm: a small write");
        check(BluetoothBroker.Client.rfcommWrite(sock, big, 0, big.length) == big.length, "rfcomm: a 200 kB write");
        byte[] written = peer.written();
        check(written.length == 3 + big.length && written[2] == 3
                && java.util.Arrays.equals(java.util.Arrays.copyOfRange(written, 3, written.length), big),
                "rfcomm: the peer got every byte in order");

        // Reads: a waiting reader is rung; bytes keep their order across chunks.
        byte[] small = new byte[16];
        long[] waited = new long[1];
        int[] got = new int[1];
        Thread reader = new Thread(() -> {
            long t0 = System.nanoTime();
            got[0] = BluetoothBroker.Client.rfcommRead(sock, small, 2, 10);
            waited[0] = (System.nanoTime() - t0) / 1_000_000;
        });
        reader.start();
        Thread.sleep(100);
        peer.send(new byte[] {9, 8, 7});
        reader.join(6000);
        check(got[0] == 3 && small[2] == 9 && small[4] == 7, "rfcomm: a read at an offset");
        check(waited[0] < 900, "rfcomm: a waiting reader is rung (" + waited[0] + " ms)");
        byte[] stream = pattern(150_000, 3);
        peer.send(java.util.Arrays.copyOfRange(stream, 0, 70_000));
        peer.send(java.util.Arrays.copyOfRange(stream, 70_000, 150_000));
        await(() -> BluetoothBroker.Client.rfcommAvailable(sock) == BluetoothBroker.RFCOMM_BUFFER,
                "rfcomm: available() counts the bytes read ahead");
        Thread.sleep(200);
        check(peer.delivered.get() == 3 + BluetoothBroker.RFCOMM_BUFFER,
                "rfcomm: the pump stops at " + BluetoothBroker.RFCOMM_BUFFER + " bytes ahead (read "
                        + peer.delivered.get() + ")");
        check(java.util.Arrays.equals(readFully(sock, stream.length), stream), "rfcomm: 150 kB in order");
        check(peer.maxReaders.get() == 1, "rfcomm: one pump reads the socket (" + peer.maxReaders.get() + ")");

        // Another process may not use the app's socket.
        Raw other = new Raw(OTHER, service);
        callers.add(OTHER.pid, "fixture.other", 34, BluetoothBroker.CONNECT);
        other.attach();
        peer.send(new byte[] {5});
        Thread.sleep(100);
        Parcel r = call(other.broker, BluetoothBroker.PULL, sock, 100);
        r.readException();
        check(!r.readBoolean(), "rfcomm: another process's PULL does not know the socket");
        r = call(other.broker, BluetoothBroker.SUBMIT, sock, BluetoothBroker.OP_RFCOMM_WRITE, new byte[] {6});
        r.readException();
        check(!r.readBoolean(), "rfcomm: nor its write");
        other.close(sock);
        check(!peer.closed && BluetoothBroker.Client.rfcommRead(sock, small, 0, 16) == 1 && small[0] == 5,
                "rfcomm: nor its close: the byte is still the app's");

        // The socket's own streams need no permission, as an Android socket's fd.
        app.granted.remove(BluetoothBroker.CONNECT);
        check(BluetoothBroker.Client.rfcommWrite(sock, new byte[] {4}, 0, 1) == 1,
                "rfcomm: a connected socket still writes without BLUETOOTH_CONNECT");
        check(BluetoothBroker.Client.rfcommOpen(1, SPP, -1, false, hr) == 0 && hr[0] == BluetoothBroker.E_ACCESSDENIED,
                "rfcomm: a new socket is refused without BLUETOOTH_CONNECT");
        app.granted.add(BluetoothBroker.CONNECT);

        // The peer's end: the bytes before it, then its code, again and again.
        peer.send(new byte[] {1, 1});
        peer.end(0);
        check(BluetoothBroker.Client.rfcommRead(sock, small, 0, 16) == 2, "rfcomm: the last bytes");
        check(BluetoothBroker.Client.rfcommRead(sock, small, 0, 16) == 0
                && BluetoothBroker.Client.rfcommRead(sock, small, 0, 16) == 0, "rfcomm: then an orderly end, sticky");
        BluetoothBroker.Client.rfcommClose(sock);
        await(() -> peer.closed, "rfcomm: close closes the native socket");
        check(BluetoothBroker.Client.rfcommRead(sock, small, 0, 16) == 0
                && BluetoothBroker.Client.rfcommWrite(sock, small, 0, 1) == BluetoothBroker.WSAENOTCONN
                && BluetoothBroker.Client.rfcommAvailable(sock) == 0,
                "rfcomm: a closed socket answers as an unknown one");

        // A dropped link: its negated Winsock error.
        long s2 = BluetoothBroker.Client.rfcommOpen(2, null, 3, false, hr);
        check(s2 != 0 && BluetoothBroker.Client.rfcommConnect(s2, channel) == 0 && channel[0] == 3,
                "rfcomm: a socket to a channel");
        FakeRadio.Socket peer2 = radio.sockets.values().stream().filter(x -> x.remote == 2).findFirst().get();
        peer2.end(-10054);
        check(BluetoothBroker.Client.rfcommRead(s2, small, 0, 16) == -10054, "rfcomm: WSAECONNRESET");

        // close() from another thread ends a blocked read, and a waiting connect.
        long s3 = BluetoothBroker.Client.rfcommOpen(3, SPP, -1, false, hr);
        BluetoothBroker.Client.rfcommConnect(s3, channel);
        int[] read = {7};
        Thread blocked = new Thread(() -> read[0] = BluetoothBroker.Client.rfcommRead(s3, new byte[8], 0, 8));
        blocked.start();
        Thread.sleep(200);
        long t0 = System.nanoTime();
        BluetoothBroker.Client.rfcommClose(s3);
        blocked.join(5000);
        check(!blocked.isAlive() && read[0] <= 0 && (System.nanoTime() - t0) / 1_000_000 < 1000,
                "rfcomm: close ends a blocked read promptly");
        radio.holdConnect = new java.util.concurrent.CountDownLatch(1);
        long s4 = BluetoothBroker.Client.rfcommOpen(4, SPP, -1, false, hr);
        radio.holdConnect = null;
        int[] connected = {0};
        Thread connecting = new Thread(() -> connected[0] = BluetoothBroker.Client.rfcommConnect(s4, new int[1]));
        connecting.start();
        Thread.sleep(200);
        t0 = System.nanoTime();
        BluetoothBroker.Client.rfcommClose(s4);
        connecting.join(5000);
        check(!connecting.isAlive() && connected[0] < 0 && (System.nanoTime() - t0) / 1_000_000 < 1000,
                "rfcomm: close ends a waiting connect promptly");
        FakeRadio.Socket peer4 = radio.sockets.values().stream().filter(x -> x.remote == 4).findFirst().get();
        await(() -> peer4.closed, "rfcomm: and closes its native socket");

        // Windows refuses the connection: its HRESULT; the socket is the app's to close.
        long s5 = BluetoothBroker.Client.rfcommOpen(5, SPP, -1, false, hr);
        radio.sockets.values().stream().filter(x -> x.remote == 5).findFirst().get().connectHr = 0x8007274D;
        check(BluetoothBroker.Client.rfcommConnect(s5, channel) == 0x8007274D, "rfcomm: Windows' connect HRESULT");
        BluetoothBroker.Client.rfcommClose(s5);

        // A UUID the natives cannot parse: E_INVALIDARG, as they answer it.
        int sockets = radio.sockets.size();
        for (String bad : new String[] {"not-a-uuid", "00001101-0000-1000-8000-00805f9b34fg",
                "00001101+0000-1000-8000-00805f9b34fb", "00001101-0000-1000-8000-00805f9b34fb0",
                "0000110١-0000-1000-8000-00805f9b34fb"}) {
            check(BluetoothBroker.Client.rfcommOpen(1, bad, -1, false, hr) == 0
                    && hr[0] == BluetoothBroker.E_INVALIDARG, "rfcomm: E_INVALIDARG for " + bad);
        }
        check(radio.sockets.size() == sockets, "rfcomm: no native socket for them");
        long upper = BluetoothBroker.Client.rfcommOpen(1, SPP.toUpperCase(java.util.Locale.ROOT), -1, false, hr);
        check(upper != 0 && hr[0] == 0, "rfcomm: an upper-case UUID is one");
        BluetoothBroker.Client.rfcommClose(upper);

        // Malformed arguments are refused at the service.
        Raw raw = new Raw(APP, service);
        for (Object[] bad : new Object[][] {{1L, SPP, 31, false}, {-1L, SPP, -1, false}}) {
            r = call(raw.broker, BluetoothBroker.OPEN, BluetoothBroker.KIND_RFCOMM, bad[0], bad[1], bad[2], bad[3]);
            try {
                r.readException();
                check(false, "rfcomm: refused " + java.util.Arrays.toString(bad));
            } catch (IllegalArgumentException expected) {
                checks++;
            }
        }

        // A process's limit (sockets connected or accepted).
        java.util.List<Long> all = new java.util.ArrayList<>();
        for (;;) {
            long h = BluetoothBroker.Client.rfcommOpen(100 + all.size(), SPP, -1, false, hr);
            if (h == 0) break;
            all.add(h);
        }
        check(all.size() == BluetoothBroker.MAX_SOCKETS_PER_APP - 1 && hr[0] == BluetoothBroker.E_TOO_MANY,
                "rfcomm: " + BluetoothBroker.MAX_SOCKETS_PER_APP + " sockets per process (s2 still open)");
        for (long h : all) BluetoothBroker.Client.rfcommClose(h);
        BluetoothBroker.Client.rfcommClose(s2);
        System.out.println("broker: rfcomm");
    }

    static void listener() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        FakeCallers.App app = callers.add(APP.pid, "fixture.app", 30, BluetoothBroker.LEGACY);
        BluetoothBroker service = publish(radio, callers);
        int[] out = new int[2];
        long server = BluetoothBroker.Client.rfcommListen("Chat", SPP, true, out);
        check(server > 0 && out[0] == 0 && out[1] == 12, "listener: listening, its channel");
        long natServer = radio.servers.keySet().iterator().next();
        check(radio.servers.get(natServer).name.equals("Chat") && radio.servers.get(natServer).secure,
                "listener: its name and security");
        long[] acc = new long[3];
        long t0 = System.nanoTime();
        check(BluetoothBroker.Client.rfcommAccept(server, 300, acc) == 0
                && (int) acc[0] == BluetoothBroker.ACCEPT_TIMED_OUT, "listener: an accept's wait ends");
        check((System.nanoTime() - t0) / 1_000_000 >= 250, "listener: after the time asked");

        long[] accepted = {0};
        long[] meta = new long[3];
        long[] waited = new long[1];
        Thread accepting = new Thread(() -> {
            long t = System.nanoTime();
            accepted[0] = BluetoothBroker.Client.rfcommAccept(server, 5000, meta);
            waited[0] = (System.nanoTime() - t) / 1_000_000;
        });
        accepting.start();
        Thread.sleep(100);
        long natSocket = radio.connectTo(natServer, 0x112233445566L);
        accepting.join(6000);
        check(accepted[0] > 0 && meta[0] == 0 && meta[1] == 0x112233445566L && meta[2] == 12,
                "listener: a connection, its device and channel");
        check(waited[0] < 900, "listener: a waiting accept is rung (" + waited[0] + " ms)");
        FakeRadio.Socket peer = radio.sockets.get(natSocket);
        peer.send(new byte[] {1, 2});
        byte[] buf = new byte[4];
        check(BluetoothBroker.Client.rfcommRead(accepted[0], buf, 0, 4) == 2 && buf[1] == 2,
                "listener: the accepted socket reads");
        check(BluetoothBroker.Client.rfcommWrite(accepted[0], new byte[] {3}, 0, 1) == 1
                && peer.written().length == 1, "listener: and writes");
        int[] channel = new int[1];
        check(BluetoothBroker.Client.rfcommConnect(accepted[0], channel) == 0 && channel[0] == 12
                && peer.connects.get() == 0, "listener: connecting an accepted socket answers S_OK and its channel");
        peer.send(new byte[] {4, 5, 6});
        check(BluetoothBroker.Client.rfcommRead(accepted[0], buf, 0, 4) == 3 && buf[2] == 6
                && peer.maxReaders.get() == 1, "listener: and starts no second pump");

        // Connections accepted ahead of the app, up to the queue's length.
        for (int i = 0; i < 6; i++) radio.connectTo(natServer, 0x10 + i);
        await(() -> radio.servers.get(natServer).pending.size() == 6 - BluetoothBroker.ACCEPT_QUEUE,
                "listener: " + BluetoothBroker.ACCEPT_QUEUE + " connections accepted ahead");
        long first = BluetoothBroker.Client.rfcommAccept(server, 2000, meta);
        check(first > 0 && meta[1] == 0x10, "listener: the first in order");

        // Closing the listener closes what it accepted that the app never took.
        BluetoothBroker.Client.rfcommServerClose(server);
        await(() -> radio.servers.get(natServer).closed, "listener: close closes the native listener");
        await(() -> radio.sockets.values().stream().filter(x -> x.remote >= 0x11 && x.remote < 0x16)
                .allMatch(x -> x.closed || radio.servers.get(natServer).pending.contains(
                        radio.sockets.entrySet().stream().filter(en -> en.getValue() == x).findFirst().get().getKey())),
                "listener: accepted connections the app never took are closed");
        check(!peer.closed && !radio.sockets.values().stream().filter(x -> x.remote == 0x10).findFirst().get().closed,
                "listener: those the app took stay open");
        check(BluetoothBroker.Client.rfcommAccept(server, 100, meta) == 0 && meta[0] == BluetoothBroker.E_ABORT,
                "listener: a closed listener's accept answers E_ABORT");
        BluetoothBroker.Client.rfcommClose(accepted[0]);
        BluetoothBroker.Client.rfcommClose(first);

        // Windows ends the listener.
        long server2 = BluetoothBroker.Client.rfcommListen(null, SPP, false, out);
        long nat2 = radio.servers.keySet().stream().filter(k -> k != natServer).findFirst().get();
        radio.servers.get(nat2).ended = 0x80072746;
        radio.servers.get(nat2).pending.add(-2L);
        check(BluetoothBroker.Client.rfcommAccept(server2, 3000, meta) == 0 && (int) meta[0] == 0x80072746,
                "listener: Windows' HRESULT ends it");
        BluetoothBroker.Client.rfcommServerClose(server2);

        // No UUID, or one the natives cannot parse: E_INVALIDARG.
        check(BluetoothBroker.Client.rfcommListen("x", null, false, out) == 0
                && out[0] == BluetoothBroker.E_INVALIDARG, "listener: E_INVALIDARG without a UUID");
        check(BluetoothBroker.Client.rfcommListen("x", "00001101-0000-1000-8000-00805f9b34f", false, out) == 0
                && out[0] == BluetoothBroker.E_INVALIDARG, "listener: E_INVALIDARG for a short UUID");

        // A process at its sockets' limit: the listener's pump refuses a connection.
        long server3 = BluetoothBroker.Client.rfcommListen("y", SPP, false, out);
        long nat3 = radio.servers.entrySet().stream().filter(en -> "y".equals(en.getValue().name))
                .findFirst().get().getKey();
        java.util.List<Long> held = new java.util.ArrayList<>();
        for (int i = 0; i < BluetoothBroker.MAX_SOCKETS_PER_APP; i++) {
            long h = BluetoothBroker.Client.rfcommOpen(0x500 + i, SPP, -1, false, new int[1]);
            check(h != 0, "listener: socket " + i + " of the process");
            held.add(h);
        }
        long refused = radio.connectTo(nat3, 0x600);
        await(() -> radio.sockets.get(refused).closed, "listener: a connection past the process's sockets is closed");
        check(BluetoothBroker.Client.rfcommAccept(server3, 300, meta) == 0
                && (int) meta[0] == BluetoothBroker.ACCEPT_TIMED_OUT, "listener: and never reaches accept()");
        // A socket closing still holds its place: the pump waits for its close, and then
        // accepts the connection rather than refusing it.
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        long waiting;
        try {
            BluetoothBroker.Client.rfcommClose(held.remove(0));
            waiting = radio.connectTo(nat3, 0x601);
            await(() -> !radio.servers.get(nat3).pending.contains(waiting), "listener: the pump takes it");
            Thread.sleep(300);
            check(!radio.sockets.get(waiting).closed
                    && BluetoothBroker.Client.rfcommAccept(server3, 100, meta) == 0,
                    "listener: a connection waits while a closing socket holds the place");
        } finally {
            radio.holdClose.countDown();
            radio.holdClose = null;
        }
        long taken = BluetoothBroker.Client.rfcommAccept(server3, 3000, meta);
        check(taken > 0 && meta[1] == 0x601 && !radio.sockets.get(waiting).closed,
                "listener: once one closed, the next one is accepted");
        BluetoothBroker.Client.rfcommClose(taken);
        for (long h : held) BluetoothBroker.Client.rfcommClose(h);
        BluetoothBroker.Client.rfcommServerClose(server3);

        // Permissions, and the process's limit.
        app.granted.remove(BluetoothBroker.LEGACY);
        check(BluetoothBroker.Client.rfcommListen("x", SPP, false, out) == 0 && out[0] == BluetoothBroker.E_ACCESSDENIED,
                "listener: refused without BLUETOOTH below API 31");
        app.granted.add(BluetoothBroker.LEGACY);
        long[] all = new long[BluetoothBroker.MAX_LISTENERS_PER_APP];
        for (int i = 0; i < all.length; i++) {
            all[i] = BluetoothBroker.Client.rfcommListen("x", SPP, false, out);
            check(all[i] != 0, "listener: " + i + " within the limit");
        }
        check(BluetoothBroker.Client.rfcommListen("x", SPP, false, out) == 0 && out[0] == BluetoothBroker.E_TOO_MANY,
                "listener: one more is refused");
        for (long h : all) BluetoothBroker.Client.rfcommServerClose(h);
        System.out.println("broker: listener");
    }

    /** A process's death closes its sockets and listeners too, and a lost service ends the app's. */
    static void death() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        BluetoothBroker service = new BluetoothBroker(radio, callers);
        HostProcess dying = new HostProcess(500, 10070);
        callers.add(dying.pid, "fixture.dying", 34, BluetoothBroker.CONNECT, BluetoothBroker.SCAN);
        Raw raw = new Raw(dying, service);
        raw.attach();
        long[] sock = raw.open(BluetoothBroker.KIND_RFCOMM, 7L, SPP, -1, false);
        check(raw.collect(sock[0], sock[1])[2] == 1, "death: a socket");
        long[] server = raw.open(BluetoothBroker.KIND_LISTENER, "x", SPP, false);
        check(raw.collect(server[0], server[1])[2] == 1, "death: a listener");
        long[] gatt = raw.open(BluetoothBroker.KIND_GATT, 8L, 0);
        check(raw.collect(gatt[0], gatt[1])[2] == 1, "death: a GATT connection");
        dying.kill();
        await(() -> radio.sockets.values().stream().allMatch(x -> x.closed)
                && radio.servers.values().stream().allMatch(x -> x.closed)
                && radio.gatts.values().stream().allMatch(x -> x.closed),
                "death: every native handle of the dead process closes");

        // The app's process loses the service: its handles end as unknown ones.
        callers.add(APP.pid, "fixture.app", 34, BluetoothBroker.CONNECT);
        HostProcess system2 = new HostProcess(101, 1000);
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, system2.export(service, APP));
        }
        BluetoothBroker.Client.forget();
        int[] hr = new int[1];
        long s = BluetoothBroker.Client.rfcommOpen(9, SPP, -1, false, hr);
        BluetoothBroker.Client.rfcommConnect(s, new int[1]);
        int[] read = {7};
        Thread blocked = new Thread(() -> read[0] = BluetoothBroker.Client.rfcommRead(s, new byte[8], 0, 8));
        blocked.start();
        Thread.sleep(200);
        system2.kill();
        blocked.join(5000);
        check(!blocked.isAlive() && read[0] == 0, "death: the system server's death ends a blocked read");
        check(BluetoothBroker.Client.rfcommWrite(s, new byte[1], 0, 1) == BluetoothBroker.WSAENOTCONN,
                "death: and later writes");

        // A call that finds the service dead ends every handle of the process at once.
        HostProcess system3 = new HostProcess(102, 1000);
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, system3.export(service, APP));
        }
        BluetoothBroker.Client.forget();
        long[] waiting = new long[3];
        long[] endedAt = new long[waiting.length];
        Thread[] readers = new Thread[waiting.length];
        for (int i = 0; i < waiting.length; i++) {
            waiting[i] = BluetoothBroker.Client.rfcommOpen(20 + i, SPP, -1, false, hr);
            BluetoothBroker.Client.rfcommConnect(waiting[i], new int[1]);
            final int k = i;
            readers[i] = new Thread(() -> {
                BluetoothBroker.Client.rfcommRead(waiting[k], new byte[8], 0, 8);
                endedAt[k] = System.nanoTime();
            });
            readers[i].start();
        }
        long s4 = BluetoothBroker.Client.rfcommOpen(30, SPP, -1, false, hr);
        Thread.sleep(200);
        system3.kill();
        long failedAt = System.nanoTime();
        check(BluetoothBroker.Client.rfcommConnect(s4, new int[1]) < 0, "death: a call finds the service dead");
        for (Thread t : readers) t.join(5000);
        long slowest = 0;
        for (long at : endedAt) slowest = Math.max(slowest, (at - failedAt) / 1_000_000);
        check(slowest < 300, "death: and every blocked read ends at once (" + slowest + " ms)");

        // A failed call loses the service only when it is gone: a DeadObjectException while
        // the service still answers a ping fails that call alone; a binder that is not alive,
        // or a DeadObjectException with no answer to a ping, ends the process's handles.
        HostProcess system4 = new HostProcess(103, 1000);
        Flaky flaky = new Flaky(system4.export(service, APP));
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, flaky);
        }
        BluetoothBroker.Client.forget();
        long f1 = BluetoothBroker.Client.rfcommOpen(40, SPP, -1, false, hr);
        check(f1 != 0 && BluetoothBroker.Client.rfcommConnect(f1, new int[1]) == 0, "death: a socket to fail");
        flaky.failNext = new android.os.DeadObjectException();
        check(BluetoothBroker.Client.rfcommWrite(f1, new byte[1], 0, 1) == BluetoothBroker.WSAENOTCONN,
                "death: a DeadObjectException fails the call");
        check(BluetoothBroker.Client.rfcommWrite(f1, new byte[1], 0, 1) == 1,
                "death: while the service answers a ping, the socket lives on");
        flaky.failNext = new android.os.DeadObjectException();
        flaky.pingable = false;
        check(BluetoothBroker.Client.rfcommWrite(f1, new byte[1], 0, 1) == BluetoothBroker.WSAENOTCONN,
                "death: a DeadObjectException with no answer to a ping fails the call");
        flaky.pingable = true;
        check(BluetoothBroker.Client.rfcommWrite(f1, new byte[1], 0, 1) == BluetoothBroker.WSAENOTCONN,
                "death: and ends the process's handles");
        BluetoothBroker.Client.forget();
        long f2 = BluetoothBroker.Client.rfcommOpen(41, SPP, -1, false, hr);
        check(f2 != 0 && BluetoothBroker.Client.rfcommConnect(f2, new int[1]) == 0, "death: another socket");
        flaky.failNext = new android.os.RemoteException("a failed transaction");
        flaky.alive = false;
        check(BluetoothBroker.Client.rfcommWrite(f2, new byte[1], 0, 1) == BluetoothBroker.WSAENOTCONN,
                "death: another failure of a binder that is not alive fails the call");
        flaky.alive = true;
        check(BluetoothBroker.Client.rfcommWrite(f2, new byte[1], 0, 1) == BluetoothBroker.WSAENOTCONN,
                "death: and ends the process's handles");
        BluetoothBroker.Client.forget();
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.remove(BluetoothBroker.NAME);
        }

        // A listener's pump accepts no connection for a process that is dying: drop() took its
        // handles already (held here between that and closing them).
        HostProcess dying2 = new HostProcess(501, 10071);
        callers.add(dying2.pid, "fixture.dying2", 34, BluetoothBroker.CONNECT);
        Raw raw2 = new Raw(dying2, service);
        raw2.attach();
        long[] server2 = raw2.open(BluetoothBroker.KIND_LISTENER, "z", SPP, false);
        check(raw2.collect(server2[0], server2[1])[2] == 1, "death: a listener of a process to die");
        long natServer2 = radio.servers.entrySet().stream().filter(en -> "z".equals(en.getValue().name))
                .findFirst().get().getKey();
        radio.acceptHeld = new java.util.concurrent.CountDownLatch(1);
        radio.holdAccepted = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch dropping = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch dropHeld = new java.util.concurrent.CountDownLatch(1);
        String dyingLine = "process " + dying2.pid + " died";
        android.util.Log.watcher = line -> {
            if (!line.contains(dyingLine)) return;
            dropHeld.countDown();
            try {
                dropping.await(10, java.util.concurrent.TimeUnit.SECONDS);
            } catch (InterruptedException x) {
                Thread.currentThread().interrupt();
            }
        };
        Throwable[] killed = new Throwable[1];
        Thread killing = new Thread(() -> {
            try {
                dying2.kill();
            } catch (Throwable x) {
                killed[0] = x;
            }
        });
        try {
            long late = radio.connectTo(natServer2, 0x99);
            check(radio.acceptHeld.await(5, java.util.concurrent.TimeUnit.SECONDS),
                    "death: the pump has a connection to add");
            killing.start();
            check(dropHeld.await(5, java.util.concurrent.TimeUnit.SECONDS), "death: the process is dropped");
            radio.holdAccepted.countDown();
            await(() -> radio.sockets.get(late).closed,
                    "death: the pump refuses the connection of a dying process at once");
        } finally {
            radio.holdAccepted.countDown();
            radio.holdAccepted = null;
            dropping.countDown();
            killing.join(10000);
            android.util.Log.watcher = null;
        }
        check(killed[0] == null, "death: the process's death recipient ran (" + killed[0] + ")");
        await(() -> radio.servers.get(natServer2).closed, "death: and its listener closes");
        System.out.println("broker: death");
    }

    /** A service binder whose next call fails as a test asks, alive and answering pings or not. */
    static final class Flaky implements IBinder {
        final IBinder target;
        volatile android.os.RemoteException failNext;
        volatile boolean alive = true;
        volatile boolean pingable = true;

        Flaky(IBinder target) {
            this.target = target;
        }

        @Override
        public boolean transact(int code, Parcel data, Parcel reply, int flags)
                throws android.os.RemoteException {
            android.os.RemoteException x = failNext;
            if (x != null) {
                failNext = null;
                throw x;
            }
            return target.transact(code, data, reply, flags);
        }

        @Override
        public boolean isBinderAlive() {
            return alive;
        }

        @Override
        public boolean pingBinder() {
            return pingable;
        }

        @Override
        public void linkToDeath(DeathRecipient recipient, int flags) throws android.os.RemoteException {
            target.linkToDeath(recipient, flags);
        }

        @Override
        public boolean unlinkToDeath(DeathRecipient recipient, int flags) {
            return target.unlinkToDeath(recipient, flags);
        }
    }

    /** {handle, ticket, refusal} of a GATT connection a raw process opens. */
    static long[] openGatt(Raw raw, long address) throws Exception {
        return raw.open(BluetoothBroker.KIND_GATT, address, 0);
    }

    /** The service's limits: every process's handles, and each app's (uid's) in all its processes. */
    static void limits() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        BluetoothBroker service = new BluetoothBroker(radio, callers);
        int perProcess = BluetoothBroker.MAX_GATT_PER_APP;

        // An app of several processes (one uid): MAX_HANDLES_PER_UID in all, a listener's
        // accepted connections included.
        int uid = 10200;
        java.util.List<Raw> app = new java.util.ArrayList<>();
        for (int i = 0; i * perProcess < BluetoothBroker.MAX_HANDLES_PER_UID + perProcess; i++) {
            HostProcess process = new HostProcess(1000 + i, uid);
            callers.add(process.pid, "fixture.multi", 34, BluetoothBroker.CONNECT);
            Raw raw = new Raw(process, service);
            raw.attach();
            app.add(raw);
        }
        long[] listener = app.get(0).open(BluetoothBroker.KIND_LISTENER, "x", SPP, false);
        check(app.get(0).collect(listener[0], listener[1])[2] == 1, "limits: the app listens");
        int opened = 1;
        long last = 0;
        Raw lastRaw = null;
        int refusal = 0;
        outer:
        for (Raw raw : app) {
            for (int k = 0; k < perProcess; k++) {
                long[] g = openGatt(raw, 0x1000 + opened);
                if (g[0] == 0) {
                    refusal = (int) g[2];
                    break outer;
                }
                opened++;
                last = g[0];
                lastRaw = raw;
            }
        }
        check(opened == BluetoothBroker.MAX_HANDLES_PER_UID && refusal == BluetoothBroker.E_TOO_MANY,
                "limits: " + opened + " handles for the app's processes, then E_TOO_MANY");
        long natListener = radio.servers.keySet().iterator().next();
        long turnedAway = radio.connectTo(natListener, 0x77);
        await(() -> radio.sockets.get(turnedAway).closed, "limits: the app's listener refuses a connection past them");
        Parcel r = call(app.get(0).broker, BluetoothBroker.PULL, listener[0]);
        r.readException();
        check(r.readBoolean() && r.readInt() == 0 && r.readInt() == 0, "limits: nothing accepted");

        // Another app still opens: the limit is the app's own.
        HostProcess another = new HostProcess(2000, 10300);
        callers.add(another.pid, "fixture.another", 34, BluetoothBroker.CONNECT);
        Raw other = new Raw(another, service);
        other.attach();
        long[] g = openGatt(other, 0x2000);
        check(g[0] != 0, "limits: another app opens meanwhile");
        other.close(g[0]);
        lastRaw.close(last);
        long accepted = radio.connectTo(natListener, 0x78);
        await(() -> {
            try {
                Parcel p = call(app.get(0).broker, BluetoothBroker.PULL, listener[0]);
                p.readException();
                return p.readBoolean() && p.readInt() == 0 && p.readInt() == 1;
            } catch (Exception e) {
                throw new AssertionError(e);
            }
        }, "limits: with one closed, the listener accepts again");
        check(!radio.sockets.get(accepted).closed, "limits: and keeps the connection");
        for (Raw raw : app) raw.process.kill();
        await(() -> radio.gatts.values().stream().allMatch(x -> x.closed), "limits: the app's handles close");

        // Every app's handles together: MAX_HANDLES.
        int total = 0;
        refusal = 0;
        java.util.List<HostProcess> processes = new java.util.ArrayList<>();
        outer2:
        for (int i = 0; ; i++) {
            HostProcess process = new HostProcess(3000 + i, 20000 + i);
            processes.add(process);
            callers.add(process.pid, "fixture.app" + i, 34, BluetoothBroker.CONNECT);
            Raw raw = new Raw(process, service);
            raw.attach();
            for (int k = 0; k < perProcess; k++) {
                long[] h = openGatt(raw, 0x3000 + total);
                if (h[0] == 0) {
                    refusal = (int) h[2];
                    break outer2;
                }
                total++;
            }
        }
        check(total == BluetoothBroker.MAX_HANDLES && refusal == BluetoothBroker.E_TOO_MANY,
                "limits: " + total + " handles in all, then E_TOO_MANY");
        for (HostProcess process : processes) process.kill();
        System.out.println("broker: limits");
    }

    /** Opens until a closing handle has made room (E_CLOSING meanwhile): {handle, ticket, 0}. */
    static long[] openWhenRoom(Raw raw, int kind, Object... args) throws Exception {
        long end = System.nanoTime() + java.util.concurrent.TimeUnit.SECONDS.toNanos(5);
        for (;;) {
            long[] h = raw.open(kind, args);
            if (h[0] != 0) {
                checks++;
                return h;
            }
            if (h[2] != BluetoothBroker.E_CLOSING || System.nanoTime() > end) {
                throw new AssertionError("no room: " + Integer.toHexString((int) h[2]));
            }
            Thread.sleep(5);
        }
    }

    /** COLLECT's state of a ticket (1 done, 0 running, -1 none, -2 unknown handle). */
    static int state(Raw raw, long handle, long ticket) throws Exception {
        Parcel r = call(raw.broker, BluetoothBroker.COLLECT, handle, ticket);
        r.readException();
        return r.readBoolean() ? r.readInt() : -2;
    }

    /**
     * A closed handle whose native close (or worker) has not finished still counts against its
     * process's, its app's and every app's limit; native closes run on CLOSE_THREADS threads;
     * and an opening of the same GATT device or listener UUID comes after the close.
     */
    static void closing() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        BluetoothBroker service = new BluetoothBroker(radio, callers);
        int per = BluetoothBroker.MAX_GATT_PER_APP;
        java.util.List<HostProcess> processes = new java.util.ArrayList<>();

        // A process's limit.
        HostProcess p1 = new HostProcess(4000, 10400);
        processes.add(p1);
        callers.add(p1.pid, "fixture.closing", 34, BluetoothBroker.CONNECT);
        Raw a = new Raw(p1, service);
        a.attach();
        long[] handles = new long[per];
        for (int i = 0; i < per; i++) {
            long[] h = openGatt(a, 0x4000 + i);
            handles[i] = h[0];
            check(handles[i] != 0 && a.collect(h[0], h[1])[2] == 1, "closing: connection " + i + " of the process");
        }
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        for (long h : handles) a.close(h);
        check(!a.known(handles[0]), "closing: a closed handle is gone for its process at once");
        check(openGatt(a, 0x4100)[2] == BluetoothBroker.E_CLOSING,
                "closing: the process's limit counts its handles still closing (ask again)");
        radio.holdClose.countDown();
        radio.holdClose = null;
        long[] again = openWhenRoom(a, BluetoothBroker.KIND_GATT, 0x4100L, 0);
        a.close(again[0]);

        // An app's limit (one uid, all its processes), and the threads that close.
        int uid = 10500;
        java.util.List<Raw> app = new java.util.ArrayList<>();
        java.util.List<long[]> appHandles = new java.util.ArrayList<>();
        for (int i = 0; i < BluetoothBroker.MAX_HANDLES_PER_UID / per; i++) {
            HostProcess process = new HostProcess(4100 + i, uid);
            processes.add(process);
            callers.add(process.pid, "fixture.multi", 34, BluetoothBroker.CONNECT);
            Raw raw = new Raw(process, service);
            raw.attach();
            long[] hs = new long[per];
            for (int k = 0; k < per; k++) {
                long[] h = openGatt(raw, 0x5000 + i * per + k);
                hs[k] = h[0];
                if (hs[k] == 0 || raw.collect(h[0], h[1])[2] != 1) {
                    check(false, "closing: the app's connection " + k + " of process " + i);
                }
            }
            app.add(raw);
            appHandles.add(hs);
        }
        HostProcess fifth = new HostProcess(4100 + app.size(), uid);
        processes.add(fifth);
        callers.add(fifth.pid, "fixture.multi", 34, BluetoothBroker.CONNECT);
        Raw late = new Raw(fifth, service);
        late.attach();
        check(openGatt(late, 0x5F00)[2] == BluetoothBroker.E_TOO_MANY, "closing: the app is at its limit");
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        for (int i = 0; i < app.size(); i++) {
            for (long h : appHandles.get(i)) app.get(i).close(h);
        }
        await(() -> radio.closesHeld.get() == BluetoothBroker.CLOSE_THREADS, "closing: the closing threads wait");
        Thread.sleep(200);
        long closers = Thread.getAllStackTraces().keySet().stream()
                .filter(t -> t.getName().equals("gesher-bt-broker-close")).count();
        check(radio.maxClosesHeld.get() == BluetoothBroker.CLOSE_THREADS && closers <= BluetoothBroker.CLOSE_THREADS,
                "closing: " + BluetoothBroker.MAX_HANDLES_PER_UID + " closes wait on " + radio.maxClosesHeld.get()
                        + " threads (" + closers + " closing threads)");
        check(openGatt(late, 0x5F00)[2] == BluetoothBroker.E_CLOSING,
                "closing: the app's limit counts its handles still closing");
        radio.holdClose.countDown();
        radio.holdClose = null;
        long[] lateOne = openWhenRoom(late, BluetoothBroker.KIND_GATT, 0x5F00L, 0);
        late.close(lateOne[0]);
        await(() -> radio.gatts.values().stream().allMatch(x -> x.closed), "closing: every connection closed");
        Thread.sleep(100);

        // Every app's handles together.
        java.util.List<Raw> all = new java.util.ArrayList<>();
        int total = 0;
        int refusal = 0;
        outer:
        for (int i = 0; ; i++) {
            HostProcess process = new HostProcess(4200 + i, 30000 + i);
            processes.add(process);
            callers.add(process.pid, "fixture.global" + i, 34, BluetoothBroker.CONNECT);
            Raw raw = new Raw(process, service);
            raw.attach();
            all.add(raw);
            for (int k = 0; k < per; k++) {
                long[] h = openGatt(raw, 0x6000 + total);
                if (h[0] == 0) {
                    refusal = (int) h[2];
                    break outer;
                }
                total++;
            }
        }
        check(total == BluetoothBroker.MAX_HANDLES && refusal == BluetoothBroker.E_TOO_MANY,
                "closing: " + total + " handles in all");
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        HostProcess first = processes.get(processes.size() - all.size());
        first.kill();
        HostProcess newcomer = new HostProcess(4299, 39999);
        processes.add(newcomer);
        callers.add(newcomer.pid, "fixture.newcomer", 34, BluetoothBroker.CONNECT);
        Raw fresh = new Raw(newcomer, service);
        fresh.attach();
        check(openGatt(fresh, 0x7000)[2] == BluetoothBroker.E_CLOSING,
                "closing: every app's limit counts the dead process's handles still closing");
        radio.holdClose.countDown();
        radio.holdClose = null;
        openWhenRoom(fresh, BluetoothBroker.KIND_GATT, 0x7000L, 0);
        for (HostProcess process : processes) {
            if (process != first && !process.dead()) process.kill();
        }
        await(() -> radio.gatts.values().stream().allMatch(x -> x.closed), "closing: every connection closed");
        Thread.sleep(100);

        // A handle closed while its opening runs counts until the opening has ended (and closed
        // the native handle it opened).
        HostProcess scanner = new HostProcess(4400, 10800);
        callers.add(scanner.pid, "fixture.scanner", 34, BluetoothBroker.SCAN, BluetoothBroker.FINE);
        Raw sc = new Raw(scanner, service);
        sc.attach();
        radio.holdScanStart = new java.util.concurrent.CountDownLatch(1);
        int starts = radio.scanStarts.get();
        for (int i = 0; i < BluetoothBroker.MAX_SCANS_PER_APP; i++) {
            long[] h = sc.open(BluetoothBroker.KIND_SCAN, true);
            check(h[0] != 0, "closing: scan " + i + " opening");
            int started = starts + i + 1;
            await(() -> radio.scanStarts.get() == started, "closing: the radio opens scan " + i);
            sc.close(h[0]);
        }
        long[] fifthScan = sc.open(BluetoothBroker.KIND_SCAN, true);
        check(fifthScan[2] == BluetoothBroker.E_CLOSING,
                "closing: scans closed while opening count until their openings end ("
                        + java.util.Arrays.toString(fifthScan) + ")");
        // Their openings end, and close the native scans they opened: on the closing threads,
        // and until those closes end the scans still count.
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        try {
            radio.holdScanStart.countDown();
            radio.holdScanStart = null;
            await(() -> radio.closesHeld.get() == BluetoothBroker.MAX_SCANS_PER_APP,
                    "closing: the openings' native scans close");
            check(sc.open(BluetoothBroker.KIND_SCAN, true)[2] == BluetoothBroker.E_CLOSING,
                    "closing: and count until they have closed");
        } finally {
            radio.holdClose.countDown();
            radio.holdClose = null;
        }
        long[] scan = openWhenRoom(sc, BluetoothBroker.KIND_SCAN, true);
        await(() -> radio.scans.values().stream().filter(x -> x.stopped).count() == BluetoothBroker.MAX_SCANS_PER_APP,
                "closing: and their native scans stopped");
        sc.close(scan[0]);
        scanner.kill();

        // A listener of a UUID whose listener is closing opens after that close; another
        // UUID's does not wait.
        HostProcess p6 = new HostProcess(4500, 10900);
        callers.add(p6.pid, "fixture.order", 34, BluetoothBroker.CONNECT);
        Raw o = new Raw(p6, service);
        o.attach();
        String other = "0000110a-0000-1000-8000-00805f9b34fb";
        long[] l1 = o.open(BluetoothBroker.KIND_LISTENER, "one", SPP, false);
        check(o.collect(l1[0], l1[1])[2] == 1, "closing: a listener");
        radio.log.clear();
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        long[] l2;
        long[] g2;
        long[] c2;
        long connectTicket;
        try {
            o.close(l1[0]);
            l2 = o.open(BluetoothBroker.KIND_LISTENER, "two", SPP.toUpperCase(java.util.Locale.ROOT), false);
            check(l2[0] != 0, "closing: OPEN of the same UUID answers at once");
            long[] l3 = o.open(BluetoothBroker.KIND_LISTENER, "three", other, false);
            check(o.collect(l3[0], l3[1])[2] == 1, "closing: a listener of another UUID opens meanwhile");
            o.close(l3[0]);

            // The same for a GATT connection's opening and connect to a device.
            long[] g1 = openGatt(o, 0xA1);
            check(o.collect(g1[0], g1[1])[2] == 1, "closing: a connection");
            o.close(g1[0]);
            g2 = openGatt(o, 0xA1);
            check(g2[0] != 0, "closing: OPEN of a connection to the same device answers at once");
            long[] g3 = openGatt(o, 0xA2);
            check(o.collect(g3[0], g3[1])[2] == 1, "closing: a connection to another device opens meanwhile");
            long[] c1 = openGatt(o, 0xA3);
            c2 = openGatt(o, 0xA3);
            check(o.collect(c1[0], c1[1])[2] == 1 && o.collect(c2[0], c2[1])[2] == 1,
                    "closing: two connections to a device");
            o.close(c1[0]);
            Parcel r = call(o.broker, BluetoothBroker.SUBMIT, c2[0], BluetoothBroker.OP_GATT_CONNECT, 1000);
            r.readException();
            check(r.readBoolean(), "closing: a connect");
            connectTicket = r.readLong();
            Thread.sleep(300);
            check(state(o, l2[0], l2[1]) == 0 && state(o, g2[0], g2[1]) == 0
                    && state(o, c2[0], connectTicket) == 0,
                    "closing: the reopenings and the connect wait for the closes");
            check(!radio.log.contains("listen " + SPP.toUpperCase(java.util.Locale.ROOT))
                    && !radio.log.contains("gatt-connect a3")
                    && radio.log.stream().filter(x -> x.equals("gatt-open a1")).count() == 1,
                    "closing: the radio was not asked meanwhile: " + radio.log);
        } finally {
            radio.holdClose.countDown();
            radio.holdClose = null;
        }
        check(o.collect(l2[0], l2[1])[2] == 1 && o.collect(g2[0], g2[1])[2] == 1
                && o.collect(c2[0], connectTicket)[1] == 0, "closing: then they run");
        java.util.List<String> log = new java.util.ArrayList<>(radio.log);
        int closedListener = log.indexOf("close-listener " + SPP);
        int listened = log.indexOf("listen " + SPP.toUpperCase(java.util.Locale.ROOT));
        int closedGatt = log.indexOf("gatt-close a1");
        int reopened = log.lastIndexOf("gatt-open a1");
        int closedC1 = log.indexOf("gatt-close a3");
        int connected = log.indexOf("gatt-connect a3");
        check(closedListener >= 0 && closedListener < listened && closedGatt >= 0 && closedGatt < reopened
                && closedC1 >= 0 && closedC1 < connected, "closing: each after its close: " + log);
        p6.kill();

        // The app's process asks again while only closing handles hold its place: a scan
        // stopped at the limit frees it once its native scan has stopped, and after
        // CLOSING_WAIT_MS of a close that does not end the answer is E_TOO_MANY.
        callers.add(APP.pid, "fixture.app", 34, BluetoothBroker.SCAN, BluetoothBroker.FINE);
        synchronized (ServiceManager.SERVICES) {
            ServiceManager.SERVICES.put(BluetoothBroker.NAME, SYSTEM.export(service, APP));
        }
        BluetoothBroker.Client.forget();
        int[] hr = new int[1];
        long[] scans = new long[BluetoothBroker.MAX_SCANS_PER_APP];
        for (int i = 0; i < scans.length; i++) {
            scans[i] = BluetoothBroker.Client.scanStart(true, hr);
            check(scans[i] != 0, "closing: the app's scan " + i);
        }
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        long[] restarted = {-1};
        try {
            BluetoothBroker.Client.scanStop(scans[0]);
            Thread restarting = new Thread(() -> restarted[0] = BluetoothBroker.Client.scanStart(true, new int[1]));
            restarting.start();
            Thread.sleep(300);
            check(restarting.isAlive(), "closing: a scan started at the limit waits for the stopped one's close");
            radio.holdClose.countDown();
            restarting.join(5000);
            check(restarted[0] > 0, "closing: then it starts");
            radio.holdClose = new java.util.concurrent.CountDownLatch(1);
            BluetoothBroker.Client.scanStop(scans[1]);
            long t0 = System.nanoTime();
            check(BluetoothBroker.Client.scanStart(true, hr) == 0 && hr[0] == BluetoothBroker.E_TOO_MANY,
                    "closing: a close that does not end leaves E_TOO_MANY");
            long waited = (System.nanoTime() - t0) / 1_000_000;
            check(waited >= BluetoothBroker.CLOSING_WAIT_MS - 50 && waited < BluetoothBroker.CLOSING_WAIT_MS + 1000,
                    "closing: after " + BluetoothBroker.CLOSING_WAIT_MS + " ms (" + waited + " ms)");
        } finally {
            radio.holdClose.countDown();
            radio.holdClose = null;
        }
        long freed = BluetoothBroker.Client.scanStart(true, hr);
        check(freed != 0, "closing: once it closed, the place is free");
        BluetoothBroker.Client.forget();
        System.out.println("broker: closing");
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

    // --- interrupted threads -----------------------------------------------------------------

    /** A call on a thread whose interrupt is set first: its answer, and whether it stays set. */
    static final class OnInterrupted {
        final Thread thread;
        volatile Object answer;
        volatile boolean kept;
        volatile long tookMs;

        OnInterrupted(String name, java.util.concurrent.Callable<Object> call) {
            thread = new Thread(() -> {
                Thread.currentThread().interrupt();
                long t0 = System.nanoTime();
                try {
                    answer = call.call();
                } catch (Exception e) {
                    answer = e;
                }
                tookMs = (System.nanoTime() - t0) / 1_000_000;
                kept = Thread.currentThread().isInterrupted();
            }, name);
            thread.start();
        }

        Object join() throws InterruptedException {
            thread.join(10000);
            if (thread.isAlive()) throw new AssertionError(thread.getName() + " never returned");
            return answer;
        }
    }

    /** The app process's transactions over a second, once its waiting call has settled. */
    static long transactionsPerSecond() throws InterruptedException {
        return transactionsPerSecond(300, 1000);
    }

    /** The app process's transactions a second over {@code windowMs}, after {@code settleMs}. */
    static long transactionsPerSecond(long settleMs, long windowMs) throws InterruptedException {
        Thread.sleep(settleMs);
        long before = APP.transactions.get();
        Thread.sleep(windowMs);
        return (APP.transactions.get() - before) * 1000 / windowMs;
    }

    /** At most this many transactions a second from a call that waits (it looks once a second). */
    static final int WAITING_TRANSACTIONS = 6;
    /** At most this many from a call that asks again every ASK_AGAIN_MS. */
    static final int ASKING_TRANSACTIONS = 3 * 1000 / BluetoothBroker.ASK_AGAIN_MS;

    /**
     * As the natives, the app's waits do not end for the thread's interrupt (BluetoothGatt's
     * close() interrupts its connect's thread): a waiting call still waits, asking the service
     * about once a second rather than at once, over and over; the interrupt stays set.
     */
    static void interrupts() throws Exception {
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        callers.add(APP.pid, "fixture.app", 34, BluetoothBroker.SCAN, BluetoothBroker.FINE,
                BluetoothBroker.CONNECT);
        radio.holdAdapter = new java.util.concurrent.CountDownLatch(1);
        publish(radio, callers);

        // The first reading of the adapter: the app's thread asks again every ASK_AGAIN_MS.
        OnInterrupted adapter = new OnInterrupted("interrupted-adapter", () -> BluetoothBroker.Client.adapter());
        long n = transactionsPerSecond();
        check(adapter.thread.isAlive() && n <= ASKING_TRANSACTIONS,
                "interrupts: the adapter's first reading is still asked for, every "
                        + BluetoothBroker.ASK_AGAIN_MS + " ms (" + n + " transactions a second)");
        radio.holdAdapter.countDown();
        radio.holdAdapter = null;
        Object a = adapter.join();
        check(a instanceof BluetoothBroker.AdapterInfo && adapter.kept,
                "interrupts: then answers the reading, the interrupt kept (" + a + ")");

        // An opening's result.
        radio.holdScanStart = new java.util.concurrent.CountDownLatch(1);
        int[] hr = {-1};
        OnInterrupted open = new OnInterrupted("interrupted-open", () -> BluetoothBroker.Client.scanStart(true, hr));
        n = transactionsPerSecond();
        check(n <= WAITING_TRANSACTIONS, "interrupts: an opening waits (" + n + " transactions a second)");
        radio.holdScanStart.countDown();
        radio.holdScanStart = null;
        long scan = (Long) open.join();
        check(scan > 0 && hr[0] == 0 && open.kept, "interrupts: then opens, the interrupt kept");

        // A scan's next advertisement.
        long[] meta = new long[6];
        meta[5] = -1;
        OnInterrupted next = new OnInterrupted("interrupted-scan",
                () -> BluetoothBroker.Client.scanNext(scan, 2500, meta));
        n = transactionsPerSecond();
        check(n <= WAITING_TRANSACTIONS, "interrupts: scanNext waits (" + n + " transactions a second)");
        check(next.join() == null && meta[5] == 0 && next.tookMs >= 2400 && next.kept,
                "interrupts: until its time ends (" + next.tookMs + " ms), the interrupt kept");

        // A place held by a closing scan: the app's thread asks again for it.
        long[] scans = new long[BluetoothBroker.MAX_SCANS_PER_APP];
        scans[0] = scan;
        for (int i = 1; i < scans.length; i++) {
            scans[i] = BluetoothBroker.Client.scanStart(true, hr);
            check(scans[i] > 0, "interrupts: scan " + i);
        }
        radio.holdClose = new java.util.concurrent.CountDownLatch(1);
        OnInterrupted restart;
        try {
            BluetoothBroker.Client.scanStop(scans[0]);
            int[] restartHr = {-1};
            restart = new OnInterrupted("interrupted-restart",
                    () -> BluetoothBroker.Client.scanStart(true, restartHr));
            long asking = transactionsPerSecond(100, 500);
            check(restart.thread.isAlive() && asking <= ASKING_TRANSACTIONS,
                    "interrupts: a start at the limit waits for the stopped one's close, asking every "
                            + BluetoothBroker.ASK_AGAIN_MS + " ms (" + asking + " transactions a second)");
        } finally {
            radio.holdClose.countDown();
            radio.holdClose = null;
        }
        Object restarted = restart.join();
        check(restarted instanceof Long && (Long) restarted > 0 && restart.kept,
                "interrupts: then starts, the interrupt kept (" + restarted + ")");
        for (int i = 1; i < scans.length; i++) BluetoothBroker.Client.scanStop(scans[i]);
        BluetoothBroker.Client.scanStop((Long) restarted);

        // A GATT connect (BluetoothGatt's close() interrupts it), then its events.
        radio.holdConnect = new java.util.concurrent.CountDownLatch(1);
        long gatt = BluetoothBroker.Client.gattOpen(0xC0FFEE000099L, 0, hr);
        radio.holdConnect = null;
        check(gatt > 0, "interrupts: a GATT connection");
        int[] mtu = new int[1];
        OnInterrupted connect = new OnInterrupted("interrupted-connect",
                () -> BluetoothBroker.Client.gattConnect(gatt, 30000, mtu));
        n = transactionsPerSecond();
        check(n <= WAITING_TRANSACTIONS, "interrupts: a GATT connect waits (" + n + " transactions a second)");
        radio.gatts.get(radio.onlyGatt()).holdConnect.countDown();
        check(Integer.valueOf(0).equals(connect.join()) && mtu[0] == 247 && connect.kept,
                "interrupts: then connects, the interrupt kept");
        int[] gattMeta = {-1, 0, 0};
        OnInterrupted event = new OnInterrupted("interrupted-gatt",
                () -> BluetoothBroker.Client.gattNext(gatt, 2500, gattMeta));
        n = transactionsPerSecond();
        check(n <= WAITING_TRANSACTIONS, "interrupts: gattNext waits (" + n + " transactions a second)");
        check(event.join() == null && gattMeta[0] == 0 && event.tookMs >= 2400 && event.kept,
                "interrupts: until its time ends (" + event.tookMs + " ms), the interrupt kept");
        BluetoothBroker.Client.gattClose(gatt);

        // An RFCOMM read with no bytes yet.
        long sock = BluetoothBroker.Client.rfcommOpen(0x00025B00A5A5L, SPP, -1, false, hr);
        check(sock > 0 && BluetoothBroker.Client.rfcommConnect(sock, new int[1]) == 0, "interrupts: a socket");
        FakeRadio.Socket peer = radio.sockets.values().iterator().next();
        byte[] buf = new byte[8];
        OnInterrupted read = new OnInterrupted("interrupted-read",
                () -> BluetoothBroker.Client.rfcommRead(sock, buf, 0, buf.length));
        n = transactionsPerSecond();
        check(n <= WAITING_TRANSACTIONS, "interrupts: rfcommRead waits (" + n + " transactions a second)");
        peer.send(new byte[] {4, 5});
        check(Integer.valueOf(2).equals(read.join()) && buf[1] == 5 && read.kept,
                "interrupts: then reads, the interrupt kept");
        BluetoothBroker.Client.rfcommClose(sock);

        // A listener's accept.
        int[] out = new int[2];
        long server = BluetoothBroker.Client.rfcommListen("x", SPP, false, out);
        check(server > 0, "interrupts: a listener");
        long[] acc = new long[3];
        OnInterrupted accept = new OnInterrupted("interrupted-accept",
                () -> BluetoothBroker.Client.rfcommAccept(server, 2500, acc));
        n = transactionsPerSecond();
        check(n <= WAITING_TRANSACTIONS, "interrupts: rfcommAccept waits (" + n + " transactions a second)");
        check(Long.valueOf(0).equals(accept.join()) && (int) acc[0] == BluetoothBroker.ACCEPT_TIMED_OUT
                && accept.tookMs >= 2400 && accept.kept,
                "interrupts: until its time ends (" + accept.tookMs + " ms), the interrupt kept");
        BluetoothBroker.Client.rfcommServerClose(server);
        BluetoothBroker.Client.forget();
        System.out.println("broker: interrupts");
    }

    // --- closes that never end -----------------------------------------------------------------

    /**
     * The service's own waits for closes give up after CLOSES_GIVE_UP_MS (shortened here): a
     * reopened GATT device or listener UUID answers E_ABORT, a connect to the device E_ABORT,
     * and a listener's connection at its process's limit is closed.
     */
    static void giveUp() throws Exception {
        check(BluetoothBroker.CLOSES_GIVE_UP_MS == 30_000, "give-up: 30 s in the service");
        FakeRadio radio = new FakeRadio();
        FakeCallers callers = new FakeCallers();
        BluetoothBroker service = new BluetoothBroker(radio, callers);
        check(service.closesGiveUpMs == BluetoothBroker.CLOSES_GIVE_UP_MS, "give-up: by default");
        service.closesGiveUpMs = 400;
        java.util.List<String> lines = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        android.util.Log.watcher = line -> {
            if (line.contains("did not close within 400 ms")) lines.add(line);
        };
        HostProcess process = new HostProcess(4600, 11000);
        callers.add(process.pid, "fixture.giveup", 34, BluetoothBroker.CONNECT);
        Raw o = new Raw(process, service);
        o.attach();
        try {
            long[] g1 = openGatt(o, 0xB1);
            long[] l1 = o.open(BluetoothBroker.KIND_LISTENER, "one", SPP, false);
            long[] c1 = openGatt(o, 0xB3);
            long[] c2 = openGatt(o, 0xB3);
            check(o.collect(g1[0], g1[1])[2] == 1 && o.collect(l1[0], l1[1])[2] == 1
                    && o.collect(c1[0], c1[1])[2] == 1 && o.collect(c2[0], c2[1])[2] == 1,
                    "give-up: connections and a listener");
            radio.log.clear();
            radio.holdClose = new java.util.concurrent.CountDownLatch(1);
            try {
                o.close(g1[0]);
                o.close(l1[0]);
                o.close(c1[0]);
                long t0 = System.nanoTime();
                long[] g2 = openGatt(o, 0xB1);
                long[] l2 = o.open(BluetoothBroker.KIND_LISTENER, "two", SPP, false);
                Parcel r = call(o.broker, BluetoothBroker.SUBMIT, c2[0], BluetoothBroker.OP_GATT_CONNECT, 1000);
                r.readException();
                check(r.readBoolean(), "give-up: a connect");
                long connect = r.readLong();
                Thread.sleep(200);
                check(state(o, g2[0], g2[1]) == 0 && state(o, l2[0], l2[1]) == 0 && state(o, c2[0], connect) == 0,
                        "give-up: they wait for the closes meanwhile");
                int[] gr = o.collect(g2[0], g2[1]);
                int[] lr = o.collect(l2[0], l2[1]);
                int[] cr = o.collect(c2[0], connect);
                long took = (System.nanoTime() - t0) / 1_000_000;
                check(gr[1] == BluetoothBroker.E_ABORT && gr[2] == 0, "give-up: a reopened GATT device: E_ABORT ("
                        + java.util.Arrays.toString(gr) + ")");
                check(lr[1] == BluetoothBroker.E_ABORT && lr[2] == 0, "give-up: a reopened listener UUID: E_ABORT ("
                        + java.util.Arrays.toString(lr) + ")");
                check(cr[1] == BluetoothBroker.E_ABORT, "give-up: a connect to the device: E_ABORT ("
                        + java.util.Arrays.toString(cr) + ")");
                check(took >= 350 && took < 3000, "give-up: after the deadline (" + took + " ms)");
                check(!radio.log.contains("gatt-open b1") && !radio.log.contains("listen " + SPP)
                        && !radio.log.contains("gatt-connect b3"), "give-up: the radio was not asked: " + radio.log);
                check(lines.size() == 3, "give-up: one line each: " + lines);
                o.close(g2[0]);
                o.close(l2[0]);
            } finally {
                radio.holdClose.countDown();
                radio.holdClose = null;
            }
            o.close(c2[0]);
            await(() -> radio.gatts.values().stream().allMatch(x -> x.closed), "give-up: every connection closed");

            // A listener's connection while only closing sockets hold its process's place.
            long[] listener = o.open(BluetoothBroker.KIND_LISTENER, "three", SPP, false);
            check(o.collect(listener[0], listener[1])[2] == 1, "give-up: a listener");
            long natServer = radio.servers.entrySet().stream().filter(x -> !x.getValue().closed)
                    .map(java.util.Map.Entry::getKey).findFirst().get();
            long[] sockets = new long[BluetoothBroker.MAX_SOCKETS_PER_APP];
            for (int i = 0; i < sockets.length; i++) {
                long[] h = o.open(BluetoothBroker.KIND_RFCOMM, 0x900L + i, SPP, -1, false);
                sockets[i] = h[0];
                if (h[0] == 0 || o.collect(h[0], h[1])[2] != 1) check(false, "give-up: socket " + i);
            }
            lines.clear();
            long natRefused;
            radio.holdClose = new java.util.concurrent.CountDownLatch(1);
            try {
                o.close(sockets[0]);
                natRefused = radio.connectTo(natServer, 0xAABBCCDDEEFFL);
                Thread.sleep(800);
                check(lines.size() == 1, "give-up: the listener's pump gives up, one line: " + lines);
            } finally {
                radio.holdClose.countDown();
                radio.holdClose = null;
            }
            await(() -> radio.sockets.get(natRefused).closed, "give-up: and closes the connection");
            Parcel pulled = call(o.broker, BluetoothBroker.PULL, listener[0]);
            pulled.readException();
            check(pulled.readBoolean() && pulled.readInt() == 0 && pulled.readInt() == 0,
                    "give-up: the app is given no connection");
            long natTaken = radio.connectTo(natServer, 0x112233445566L);
            await(() -> {
                try {
                    Parcel p2 = call(o.broker, BluetoothBroker.PULL, listener[0]);
                    p2.readException();
                    return p2.readBoolean() && p2.readInt() == 0 && p2.readInt() == 1;
                } catch (Exception e) {
                    throw new AssertionError(e);
                }
            }, "give-up: the pump goes on: the next connection, once there is room, is accepted");
            check(!radio.sockets.get(natTaken).closed, "give-up: and kept");
        } finally {
            android.util.Log.watcher = null;
        }
        process.kill();
        System.out.println("broker: give-up");
    }

    public static void main(String[] args) throws Exception {
        String which = args.length > 0 ? args[0] : "all";
        if (which.equals("all") || which.equals("adapter")) adapter();
        if (which.equals("all") || which.equals("scan")) scan();
        if (which.equals("all") || which.equals("lifecycle")) lifecycle();
        if (which.equals("all") || which.equals("gatt")) gatt();
        if (which.equals("all") || which.equals("rfcomm")) rfcomm();
        if (which.equals("all") || which.equals("listener")) listener();
        if (which.equals("all") || which.equals("death")) death();
        if (which.equals("all") || which.equals("limits")) limits();
        if (which.equals("all") || which.equals("concurrent")) concurrent();
        if (which.equals("all") || which.equals("closing")) closing();
        if (which.equals("all") || which.equals("interrupts")) interrupts();
        if (which.equals("all") || which.equals("giveup")) giveUp();
        System.out.println("BluetoothBrokerHostTest passed: " + checks + " checks");
        System.exit(0);
    }
}
