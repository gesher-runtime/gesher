/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.UUID;

/**
 * The host's Bluetooth radio (compat/devices/bluetooth_jni.cc over bluetooth_win.cc:
 * Windows.Devices.Bluetooth, BluetoothApis.dll and Winsock's AF_BTH; or, with
 * {@code GESHER_BLUETOOTH_TEST=1}, bluetooth_test.cc's test radio), for the
 * android.bluetooth classes (app process) and {@link BluetoothManagerService} (system
 * server). See docs/bluetooth.md.
 *
 * <p>Natives are in dalvikvm.exe; a runtime without them (UnsatisfiedLinkError) has no
 * adapter. Addresses are 48-bit values; {@link #address(long)} spells them as Android does.
 */
public final class WindowsBluetooth {
    private WindowsBluetooth() {
    }

    // Device kinds (bluetooth.h).
    public static final int KIND_CLASSIC = 1;
    public static final int KIND_LE = 2;

    // GATT event types (bluetooth.h).
    public static final int EVENT_NONE = 0;
    public static final int EVENT_NOTIFICATION = 1;
    public static final int EVENT_CONNECTION = 2;
    public static final int EVENT_MTU = 3;
    public static final int EVENT_SERVICES_CHANGED = 4;
    public static final int EVENT_CLOSED = 5;

    // GATT attribute kinds (bluetooth.h).
    public static final int ATTRIBUTE_SERVICE = 0;
    public static final int ATTRIBUTE_CHARACTERISTIC = 1;
    public static final int ATTRIBUTE_DESCRIPTOR = 2;
    public static final int ATTRIBUTE_INCLUDED = 3;

    /** The local radio. */
    public static final class Adapter {
        public final boolean present;
        public final boolean on;
        public final long address;
        public final String name;
        public final int flags;
        public final int maxAdvertisingDataLength;
        public final String via;
        public final int hr;

        Adapter(boolean present, boolean on, long address, String name, int flags, int maxAdv,
                String via, int hr) {
            this.present = present;
            this.on = on;
            this.address = address;
            this.name = name;
            this.flags = flags;
            this.maxAdvertisingDataLength = maxAdv;
            this.via = via;
            this.hr = hr;
        }

        public boolean classic() { return (flags & 1) != 0; }
        public boolean le() { return (flags & 2) != 0; }
        public boolean central() { return (flags & 4) != 0; }
        public boolean peripheral() { return (flags & 8) != 0; }
        public boolean extendedAdvertising() { return (flags & 16) != 0; }
        public boolean le2mPhy() { return (flags & 32) != 0; }
        public boolean leCodedPhy() { return (flags & 64) != 0; }

        public String describe() {
            if (!present) return "no adapter (" + hresult(hr) + ", via " + via + ")";
            return address(address) + " \"" + name + "\" " + (on ? "on" : "off") + " via " + via;
        }
    }

    /** A paired or discovered remote device. */
    public static final class Device {
        public final long address;
        public final int addressType;
        public final int kind;
        public final boolean bonded;
        public final boolean connected;
        public final int classOfDevice;
        public final String name;
        public final List<UUID> uuids;

        Device(long address, int addressType, int kind, boolean bonded, boolean connected,
                int classOfDevice, String name, List<UUID> uuids) {
            this.address = address;
            this.addressType = addressType;
            this.kind = kind;
            this.bonded = bonded;
            this.connected = connected;
            this.classOfDevice = classOfDevice;
            this.name = name;
            this.uuids = uuids;
        }

        public boolean has(UUID uuid) {
            return uuids.contains(uuid);
        }

        /** Connection and bond state, for change detection. */
        String state() {
            return address + ":" + bonded + ":" + connected + ":" + name + ":" + uuids;
        }
    }

    private static volatile Adapter sAdapter;
    private static volatile long sAdapterAt;

    /** Recent observation for host diagnostics; never activates Windows or blocks. */
    public static Adapter cachedAdapter(long maxAgeMs) {
        Adapter a = sAdapter;
        long age = System.nanoTime() / 1_000_000 - sAdapterAt;
        return a != null && age >= 0 && age <= maxAgeMs ? a : null;
    }

    /** Guards the reading's store against {@link #invalidate}; counts invalidations. */
    private static final Object sAdapterLock = new Object();
    private static long sAdapterGeneration;

    /**
     * The adapter, asked again after {@code maxAgeMs}; {@code 0} always asks now. The watch
     * (BluetoothManagerService.poll) reads with 0 when Windows signals a change: a reading
     * that another thread kept within the same millisecond, before the switch, would give it
     * the radio's old state with the paired devices of the new one, and the change's signal
     * would be spent.
     */
    public static Adapter adapter(long maxAgeMs) {
        // System.nanoTime, not SystemClock: host-JVM tests load the system server's classes.
        long now = System.nanoTime() / 1_000_000;
        long generation;
        synchronized (sAdapterLock) {
            Adapter a = sAdapter;
            if (maxAgeMs > 0 && a != null && now - sAdapterAt <= maxAgeMs) return a;
            generation = sAdapterGeneration;
        }
        Adapter a = readAdapter();
        synchronized (sAdapterLock) {
            // A switch (invalidate) while this read ran: the reading may be from before it,
            // so it answers this caller only and is never kept for the next one. Nor does it
            // replace a reading that started after it.
            if (generation == sAdapterGeneration && now >= sAdapterAt) {
                sAdapter = a;
                sAdapterAt = now;
            }
        }
        return a;
    }

    /** The adapter as Windows (or the test radio) answers now. */
    public static Adapter adapter() {
        return adapter(1000);
    }

    private static Adapter readAdapter() {
        if (radioFromSystemServer()) {
            // The installed device's apps: the name and LE features as the system server reads
            // them (its AppContainer has the bluetooth capability; an isolated app's has not).
            BluetoothBroker.AdapterInfo a = BluetoothBroker.Client.adapter();
            if (a != null) {
                return new Adapter(a.present, a.on, 0, a.name, a.flags,
                        a.maxAdvertisingDataLength, "gesher.bluetooth.broker", 0);
            }
            // No system server to ask: this process's own reading, as STATE's fallback.
        }
        return readOwnAdapter();
    }

    private static Adapter readOwnAdapter() {
        String line;
        try {
            line = nativeAdapter();
        } catch (UnsatisfiedLinkError e) {
            return new Adapter(false, false, 0, "", 0, 31, "no natives", 0x80004001);
        }
        String[] f = line.split("\t", -1);
        if (f.length < 8) return new Adapter(false, false, 0, "", 0, 31, "bad answer", 0x80004005);
        return new Adapter("1".equals(f[0]), "1".equals(f[1]), Long.parseLong(f[2]), f[3],
                Integer.parseInt(f[4]), Integer.parseInt(f[5]), f[6], (int) Long.parseLong(f[7]));
    }

    /** The system server's radio for {@link BluetoothBroker}: this process's own natives. */
    public static final BluetoothBroker.Radio RADIO = new BluetoothBroker.Radio() {
        @Override
        public BluetoothBroker.AdapterInfo adapter() {
            // This process's own natives, never the broker: in the system server a fresh
            // reading through adapter() (which keeps it for the system server's own uses; the
            // broker keeps its reading a second); where a test runs the broker in an app-side
            // process, the natives themselves (adapter() would ask the broker again there).
            Adapter a = radioFromSystemServer() ? readOwnAdapter() : WindowsBluetooth.adapter(0);
            return new BluetoothBroker.AdapterInfo(a.present, a.on, a.name, a.flags,
                    a.maxAdvertisingDataLength);
        }

        @Override
        public long scanStart(boolean active, int[] hr) {
            return rawScanStart(active, hr);
        }

        @Override
        public byte[] scanNext(long scan, int timeoutMs, long[] meta) {
            return rawScanNext(scan, timeoutMs, meta);
        }

        @Override
        public void scanStop(long scan) {
            rawScanStop(scan);
        }

        @Override
        public long gattOpen(long address, int addressType, int[] hr) {
            return rawGattOpen(address, addressType, hr);
        }

        @Override
        public int gattConnect(long gatt, int timeoutMs, int[] mtu) {
            return rawGattConnect(gatt, timeoutMs, mtu);
        }

        @Override
        public String[] gattDiscover(long gatt, int[] status) {
            return rawGattDiscover(gatt, status);
        }

        @Override
        public byte[] gattRead(long gatt, int kind, int handle, int[] status) {
            return rawGattRead(gatt, kind, handle, status);
        }

        @Override
        public int gattWrite(long gatt, int kind, int handle, byte[] value, boolean withResponse) {
            return rawGattWrite(gatt, kind, handle, value, withResponse);
        }

        @Override
        public int gattNotify(long gatt, int handle, int mode) {
            return rawGattNotify(gatt, handle, mode);
        }

        @Override
        public byte[] gattNext(long gatt, int timeoutMs, int[] meta) {
            return rawGattNext(gatt, timeoutMs, meta);
        }

        @Override
        public int gattPhy(long gatt, int[] phy) {
            return rawGattPhy(gatt, phy);
        }

        @Override
        public void gattClose(long gatt) {
            rawGattClose(gatt);
        }

        @Override
        public long rfcommOpen(long address, String uuid, int channel, boolean secure, int[] hr) {
            return rawRfcommOpen(address, uuid, channel, secure, hr);
        }

        @Override
        public int rfcommConnect(long socket, int[] channel) {
            return rawRfcommConnect(socket, channel);
        }

        @Override
        public int rfcommRead(long socket, byte[] buffer, int offset, int length) {
            return rawRfcommRead(socket, buffer, offset, length);
        }

        @Override
        public int rfcommWrite(long socket, byte[] buffer, int offset, int length) {
            return rawRfcommWrite(socket, buffer, offset, length);
        }

        @Override
        public void rfcommClose(long socket) {
            rawRfcommClose(socket);
        }

        @Override
        public long rfcommListen(String name, String uuid, boolean secure, int[] out) {
            return rawRfcommListen(name, uuid, secure, out);
        }

        @Override
        public long rfcommAccept(long server, int timeoutMs, long[] out) {
            return rawRfcommAccept(server, timeoutMs, out);
        }

        @Override
        public void rfcommServerClose(long server) {
            rawRfcommServerClose(server);
        }
    };

    /** Forgets the cached adapter (after turning the radio on or off). */
    public static void invalidate() {
        synchronized (sAdapterLock) {
            sAdapterGeneration++;
            sAdapter = null;
        }
    }

    private static volatile int sFromSystemServer = -1;  // -1: not asked yet

    /**
     * Whether this process takes the radio's presence and state, its paired devices and its
     * switch from the system server ({@link BluetoothManagerService.Client}) instead of asking
     * Windows itself: the installed device's app processes. An isolated app's AppContainer
     * has no bluetooth capability (only the system server's has, and it reads and switches
     * the radio through the desktop-user media host); an app run unisolated
     * ({@code GESHER_ISOLATION_APPROVED}) runs as the desktop user without an AppContainer,
     * and takes them from there too, so that every app sees the radio as the system's
     * broadcasts report it. False in the system server, on the developer device, in
     * portable runs, with the test radio and without natives.
     */
    public static boolean radioFromSystemServer() {
        int answer = sFromSystemServer;
        if (answer < 0) {
            try {
                answer = nativeRadioFromSystemServer() ? 1 : 0;
            } catch (UnsatisfiedLinkError e) {
                answer = 0;
            }
            sFromSystemServer = answer;
        }
        return answer == 1;
    }

    public static int setEnabled(boolean on) {
        try {
            return nativeSetEnabled(on);
        } catch (UnsatisfiedLinkError e) {
            return 0x80004001;
        } finally {
            invalidate();
        }
    }

    public static List<Device> bonded() {
        return bonded(new int[1]);
    }

    /** Windows' paired devices; {@code hr[0]} gets the listing's HRESULT. */
    public static List<Device> bonded(int[] hr) {
        try {
            return devices(nativeBonded(hr));
        } catch (UnsatisfiedLinkError e) {
            hr[0] = 0x80004001;  // E_NOTIMPL
            return new ArrayList<>();
        }
    }

    /**
     * A classic inquiry of about {@code seconds} (blocks); {@link #cancelInquiry} ends it
     * early. {@code hr[0]} gets its HRESULT: Windows' (BluetoothFindFirstDevice's), or on the
     * installed device's system server, where the desktop-user media host runs it, the
     * host's when it could not be asked.
     */
    public static List<Device> inquiry(int seconds, int[] hr) {
        try {
            return devices(nativeInquiry(seconds, hr));
        } catch (UnsatisfiedLinkError e) {
            hr[0] = 0x80004001;  // E_NOTIMPL
            return new ArrayList<>();
        }
    }

    public static void cancelInquiry() {
        try {
            nativeInquiryCancel();
        } catch (UnsatisfiedLinkError ignored) {
            // no inquiry
        }
    }

    /** A device's SDP service classes; {@code refresh} asks the device again (slow). */
    public static List<UUID> remoteUuids(long address, boolean refresh) {
        List<UUID> out = new ArrayList<>();
        try {
            for (String u : nativeRemoteUuids(address, refresh, new int[1])) out.add(UUID.fromString(u));
        } catch (UnsatisfiedLinkError | IllegalArgumentException e) {
            // none known
        }
        return out;
    }

    private static List<Device> devices(String[] lines) {
        List<Device> out = new ArrayList<>();
        for (String line : lines) {
            String[] f = line.split("\t", -1);
            if (f.length < 8) continue;
            List<UUID> uuids = new ArrayList<>();
            for (String u : f[7].split(",")) {
                if (u.isEmpty()) continue;
                try {
                    uuids.add(UUID.fromString(u));
                } catch (IllegalArgumentException ignored) {
                    // skipped
                }
            }
            out.add(new Device(Long.parseLong(f[0]), Integer.parseInt(f[1]), Integer.parseInt(f[2]),
                    "1".equals(f[3]), "1".equals(f[4]), (int) Long.parseLong(f[5]), f[6], uuids));
        }
        return out;
    }

    /** Pairs through Windows' own UI (blocks): 0 paired, 1 already paired, 2 not paired. */
    public static int pair(long address, boolean le) {
        int[] result = new int[] {2};
        try {
            nativePair(address, le, result);
        } catch (UnsatisfiedLinkError e) {
            return 2;
        }
        return result[0];
    }

    /** Removes Windows' pairing: 0 unpaired, 1 was not paired, 2 failed. */
    public static int unpair(long address) {
        int[] result = new int[] {2};
        try {
            nativeUnpair(address, result);
        } catch (UnsatisfiedLinkError e) {
            return 2;
        }
        return result[0];
    }

    /**
     * Waits up to {@code timeoutMs} for a change Windows announces (radio state, a paired
     * device's connection, a pairing); true when one came. Without natives it just waits.
     */
    public static boolean waitForChange(int timeoutMs) throws InterruptedException {
        try {
            return nativeWaitForChange(timeoutMs);
        } catch (UnsatisfiedLinkError e) {
            Thread.sleep(timeoutMs);
            return false;
        }
    }

    // --- addresses ------------------------------------------------------------------------

    /** "AA:BB:CC:DD:EE:FF" (upper case, as BluetoothAdapter.checkBluetoothAddress wants). */
    public static String address(long address) {
        StringBuilder s = new StringBuilder(17);
        for (int shift = 40; shift >= 0; shift -= 8) {
            if (s.length() > 0) s.append(':');
            s.append(String.format(Locale.ROOT, "%02X", (address >>> shift) & 0xff));
        }
        return s.toString();
    }

    /** The 48-bit value of "AA:BB:CC:DD:EE:FF"; -1 when it is not one. */
    public static long address(String text) {
        if (text == null || text.length() != 17) return -1;
        long value = 0;
        for (int i = 0; i < 6; i++) {
            try {
                value = value << 8 | Integer.parseInt(text.substring(i * 3, i * 3 + 2), 16);
            } catch (NumberFormatException e) {
                return -1;
            }
            if (i < 5 && text.charAt(i * 3 + 2) != ':') return -1;
        }
        return value;
    }

    public static String hresult(int hr) {
        return String.format(Locale.ROOT, "HRESULT 0x%08X", hr);
    }

    // --- natives -----------------------------------------------------------------------------

    static native String nativeAdapter();
    static native int nativeSetEnabled(boolean on);
    static native boolean nativeRadioFromSystemServer();
    static native String[] nativeBonded(int[] hr);
    static native String[] nativeInquiry(int seconds, int[] hr);
    static native void nativeInquiryCancel();
    static native String[] nativeRemoteUuids(long address, boolean refresh, int[] hr);
    static native int nativePair(long address, boolean le, int[] result);
    static native int nativeUnpair(long address, int[] result);
    static native boolean nativeWaitForChange(int timeoutMs);

    static native long rawScanStart(boolean active, int[] hr);
    static native byte[] rawScanNext(long scan, int timeoutMs, long[] meta);
    static native void rawScanStop(long scan);

    // --- what the android.bluetooth classes call ---------------------------------------------
    //
    // This process's natives; for the installed device's apps (radioFromSystemServer) the
    // same calls run in the system server (BluetoothBroker), whose handles they then are.

    public static long nativeScanStart(boolean active, int[] hr) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.scanStart(active, hr);
        return rawScanStart(active, hr);
    }

    public static byte[] nativeScanNext(long scan, int timeoutMs, long[] meta) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.scanNext(scan, timeoutMs, meta);
        return rawScanNext(scan, timeoutMs, meta);
    }

    public static void nativeScanStop(long scan) {
        if (radioFromSystemServer()) {
            BluetoothBroker.Client.scanStop(scan);
        } else {
            rawScanStop(scan);
        }
    }

    public static long nativeGattOpen(long address, int addressType, int[] hr) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattOpen(address, addressType, hr);
        return rawGattOpen(address, addressType, hr);
    }

    public static int nativeGattConnect(long gatt, int timeoutMs, int[] mtu) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattConnect(gatt, timeoutMs, mtu);
        return rawGattConnect(gatt, timeoutMs, mtu);
    }

    public static String[] nativeGattDiscover(long gatt, int[] status) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattDiscover(gatt, status);
        return rawGattDiscover(gatt, status);
    }

    public static byte[] nativeGattRead(long gatt, int kind, int handle, int[] status) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattRead(gatt, kind, handle, status);
        return rawGattRead(gatt, kind, handle, status);
    }

    public static int nativeGattWrite(long gatt, int kind, int handle, byte[] value,
            boolean withResponse) {
        if (radioFromSystemServer()) {
            return BluetoothBroker.Client.gattWrite(gatt, kind, handle, value, withResponse);
        }
        return rawGattWrite(gatt, kind, handle, value, withResponse);
    }

    public static int nativeGattNotify(long gatt, int handle, int mode) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattNotify(gatt, handle, mode);
        return rawGattNotify(gatt, handle, mode);
    }

    public static int nativeGattMtu(long gatt) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattMtu(gatt);
        return rawGattMtu(gatt);
    }

    public static byte[] nativeGattNext(long gatt, int timeoutMs, int[] meta) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattNext(gatt, timeoutMs, meta);
        return rawGattNext(gatt, timeoutMs, meta);
    }

    public static int nativeGattPhy(long gatt, int[] phy) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.gattPhy(gatt, phy);
        return rawGattPhy(gatt, phy);
    }

    public static void nativeGattClose(long gatt) {
        if (radioFromSystemServer()) {
            BluetoothBroker.Client.gattClose(gatt);
        } else {
            rawGattClose(gatt);
        }
    }

    public static long nativeRfcommOpen(long address, String uuid, int channel, boolean secure,
            int[] hr) {
        if (radioFromSystemServer()) {
            return BluetoothBroker.Client.rfcommOpen(address, uuid, channel, secure, hr);
        }
        return rawRfcommOpen(address, uuid, channel, secure, hr);
    }

    public static int nativeRfcommConnect(long socket, int[] channel) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.rfcommConnect(socket, channel);
        return rawRfcommConnect(socket, channel);
    }

    public static int nativeRfcommRead(long socket, byte[] buffer, int offset, int length) {
        if (radioFromSystemServer()) {
            return BluetoothBroker.Client.rfcommRead(socket, buffer, offset, length);
        }
        return rawRfcommRead(socket, buffer, offset, length);
    }

    public static int nativeRfcommWrite(long socket, byte[] buffer, int offset, int length) {
        if (radioFromSystemServer()) {
            return BluetoothBroker.Client.rfcommWrite(socket, buffer, offset, length);
        }
        return rawRfcommWrite(socket, buffer, offset, length);
    }

    public static int nativeRfcommAvailable(long socket) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.rfcommAvailable(socket);
        return rawRfcommAvailable(socket);
    }

    public static void nativeRfcommClose(long socket) {
        if (radioFromSystemServer()) {
            BluetoothBroker.Client.rfcommClose(socket);
        } else {
            rawRfcommClose(socket);
        }
    }

    public static long nativeRfcommListen(String name, String uuid, boolean secure, int[] out) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.rfcommListen(name, uuid, secure, out);
        return rawRfcommListen(name, uuid, secure, out);
    }

    public static long nativeRfcommAccept(long server, int timeoutMs, long[] out) {
        if (radioFromSystemServer()) return BluetoothBroker.Client.rfcommAccept(server, timeoutMs, out);
        return rawRfcommAccept(server, timeoutMs, out);
    }

    public static void nativeRfcommServerClose(long server) {
        if (radioFromSystemServer()) {
            BluetoothBroker.Client.rfcommServerClose(server);
        } else {
            rawRfcommServerClose(server);
        }
    }

    static native long rawGattOpen(long address, int addressType, int[] hr);
    static native int rawGattConnect(long gatt, int timeoutMs, int[] mtu);
    static native String[] rawGattDiscover(long gatt, int[] status);
    static native byte[] rawGattRead(long gatt, int kind, int handle, int[] status);
    static native int rawGattWrite(long gatt, int kind, int handle, byte[] value,
            boolean withResponse);
    static native int rawGattNotify(long gatt, int handle, int mode);
    static native int rawGattMtu(long gatt);
    static native byte[] rawGattNext(long gatt, int timeoutMs, int[] meta);
    static native int rawGattPhy(long gatt, int[] phy);
    static native void rawGattClose(long gatt);

    static native long rawRfcommOpen(long address, String uuid, int channel, boolean secure,
            int[] hr);
    static native int rawRfcommConnect(long socket, int[] channel);
    static native int rawRfcommRead(long socket, byte[] buffer, int offset, int length);
    static native int rawRfcommWrite(long socket, byte[] buffer, int offset, int length);
    static native int rawRfcommAvailable(long socket);
    static native void rawRfcommClose(long socket);
    static native long rawRfcommListen(String name, String uuid, boolean secure, int[] out);
    static native long rawRfcommAccept(long server, int timeoutMs, long[] out);
    static native void rawRfcommServerClose(long server);
}
