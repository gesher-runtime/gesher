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

    public static void main(String[] args) throws Exception {
        String which = args.length > 0 ? args[0] : "all";
        if (which.equals("all") || which.equals("adapter")) adapter();
        System.out.println("BluetoothBrokerHostTest passed: " + checks + " checks");
        System.exit(0);
    }
}
