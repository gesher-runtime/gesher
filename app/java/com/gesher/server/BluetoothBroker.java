/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.util.Log;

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
 * <p>Natives are reached through {@link Radio} ({@link WindowsBluetooth#RADIO} in the system
 * server), so that tests can run the service over a fake radio.
 */
public final class BluetoothBroker extends Binder {
    public static final String NAME = "gesher.bluetooth.broker";
    static final String DESCRIPTOR = "com.gesher.server.IBluetoothBroker";
    private static final String TAG = "BluetoothBroker";

    static final int ADAPTER = IBinder.FIRST_CALL_TRANSACTION;

    /** Bounds the app's process checks a reply against. */
    static final int MAX_NAME_CHARS = 248;  // the Bluetooth name's 248 bytes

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

    /** The system server's own radio: WindowsBluetooth's natives there, a fake in tests. */
    public interface Radio {
        AdapterInfo adapter();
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

    private final Radio mRadio;
    private final Callers mCallers;

    /** A null {@code callers} trusts every caller (tests). */
    public BluetoothBroker(Radio radio, Callers callers) {
        super(DESCRIPTOR);
        mRadio = radio;
        mCallers = callers;
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
            throws RemoteException {
        if (code != ADAPTER) {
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
                default:
                    return false;
            }
        } catch (SecurityException | IllegalArgumentException e) {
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

    private boolean mayConnect() {
        String pkg = caller();
        return pkg == null || has(pkg, CONNECT, LEGACY);
    }

    // --- the app side ------------------------------------------------------------------------

    /** The app's process's calls to the service ({@link WindowsBluetooth}'s natives there). */
    public static final class Client {
        private static volatile IBinder sService;

        private Client() {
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

        /** Forgets the service (a service replaced in this process, tests). */
        public static void forget() {
            sService = null;
        }

        private static void lost(IBinder b) {
            if (sService == b) sService = null;
        }

        /** The adapter as the system server reads it; null when it could not be asked. */
        public static AdapterInfo adapter() {
            IBinder b = service();
            if (b == null) return null;
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(DESCRIPTOR);
                b.transact(ADAPTER, data, reply, 0);
                reply.readException();
                boolean present = reply.readBoolean();
                boolean on = reply.readBoolean();
                String name = reply.readString();
                int flags = reply.readInt();
                int maxAdv = reply.readInt();
                if (name == null || name.length() > MAX_NAME_CHARS || maxAdv < 0) return null;
                return new AdapterInfo(present, on, name, flags, maxAdv);
            } catch (RemoteException e) {
                lost(b);
                return null;
            } catch (RuntimeException e) {
                Log.w(TAG, "the adapter's answer was not one: " + e);
                return null;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }
    }
}
