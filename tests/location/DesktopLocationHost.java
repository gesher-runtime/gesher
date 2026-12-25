/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.location.Location;
import java.io.IOException;
import java.util.Arrays;

/** Real WindowsLocation and DesktopFiles client, controlled desktop IPC replies. */
public final class DesktopLocationHost {
    private static String[] status = {"0", "4"};
    private static String[] fix;
    private static final java.util.Set<String> ALLOWED_SETTINGS = java.util.Set.of(
            "ms-settings:privacy-location",
            "ms-settings:network-wifi",
            "ms-settings:notifications",
            "ms-settings:bluetooth",
            "ms-settings:signinoptions");
    private static int reads, opens;
    private static String lastOpened;
    private static final String[] DENIED = {"-2147024891"};

    static String[] query(int op, String[] args, int flags) throws IOException {
        if (op == 13 && args.length == 0 && flags == 0) {
            if (status == null) throw new IOException("helper unavailable");
            return status;
        }
        if (op == 14 && Arrays.equals(args, new String[]{"1000", "5000"}) && flags == 1) {
            reads++;
            return fix;
        }
        if (op == 10 && args.length == 1 && ALLOWED_SETTINGS.contains(args[0]) && flags == 0) {
            opens++;
            lastOpened = args[0];
            return new String[]{"1"};
        }
        throw new AssertionError("Unexpected desktop operation " + op);
    }

    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    private static Location position() throws WindowsLocation.WindowsException {
        return WindowsLocation.fix("fused", true, 1000, 5000);
    }

    private static void fails(int hr, String... answer) throws Exception {
        fix = answer;
        try { position(); throw new AssertionError("Accepted invalid reply"); }
        catch (WindowsLocation.WindowsException failure) { check(failure.hr == hr); }
    }

    public static void main(String[] args) throws Exception {
        System.load(args[0]);
        check(WindowsLocation.refreshAccess() == WindowsLocation.ALLOWED && WindowsLocation.enabled() && reads == 0);
        long now = System.currentTimeMillis();
        fix = new String[]{"0", "12.123456789", "-45.6789", "200", "NaN", "NaN", "NaN", "NaN", Long.toString(now)};
        Location point = position();
        check(point.getLatitude() == 12.123456789 && point.getLongitude() == -45.6789
                && point.getAccuracy() == 200 && point.getTime() == now && !point.hasAltitude()
                && !point.hasSpeed() && !point.hasBearing() && !point.isMock() && point.getExtras() == null);
        fix[4] = "45.75";
        fix[5] = "11";
        fix[6] = "42";
        fix[7] = "15";
        point = position();
        check(point.getAltitude() == 45.75 && point.getVerticalAccuracyMeters() == 11);
        check(point.getBearing() == 42 && point.getSpeed() == 15);
        status = DENIED;
        check(!WindowsLocation.mayUseCached(point) && !WindowsLocation.enabled() && reads == 2);
        WindowsLocation.sPromptExecutor = Runnable::run;
        WindowsLocation.sPromptEnable = label -> true;
        WindowsLocation.maybePromptEnable("fixture", null);
        WindowsLocation.maybePromptEnable("fixture", null);
        check(opens == 1 && "ms-settings:privacy-location".equals(lastOpened));
        for (String page : new String[]{
                "ms-settings:network-wifi",
                "ms-settings:notifications",
                "ms-settings:bluetooth",
                "ms-settings:signinoptions"}) {
            int before = opens;
            check(DesktopFiles.openUrl(page) && opens == before + 1 && page.equals(lastOpened));
        }
        int beforeDenied = opens;
        check(!DesktopFiles.openUrl("ms-settings:privacy-location?other"));
        check(!DesktopFiles.openUrl("ms-settings:network-wifi?extra"));
        check(!DesktopFiles.openUrl("ms-settings:NETWORK-WIFI"));
        check(!DesktopFiles.openUrl("ms-settings:other"));
        check(opens == beforeDenied);
        status = new String[]{"0", "3"};
        check(WindowsLocation.refreshAccess() == WindowsLocation.ALLOWED);
        check(!WindowsLocation.mayUseCached(point));
        status = new String[]{"0", "4"};
        check(WindowsLocation.mayUseCached(point));
        fails(0x80070005, DENIED);
        check(!WindowsLocation.enabled());
        fails(0x800704c7, "-2147023673");
        fails(0x8007000D, "0", "123", "45", "20", "NaN", "NaN", "NaN", "NaN", Long.toString(now));
        fails(0x8007000D, "0", "NaN", "45", "20", "NaN", "NaN", "NaN", "NaN", Long.toString(now));
        fails(0x8007000D, "0", "1", "2");
        fails(0x8007000D, "0", "10", "20", "-1", "NaN", "NaN", "NaN", "NaN", Long.toString(now));
        // A failure names the helper's step and token (issue #964), in a strict shape.
        fix = new String[]{"-2147023888", "geolocation.access-wait", "thread=own elevation=limited"};
        try { position(); throw new AssertionError("Accepted a failure"); }
        catch (WindowsLocation.WindowsException failure) {
            check(failure.hr == 0x800703F0 && failure.getMessage().equals("Windows location: HRESULT 0x800703F0"
                    + " at geolocation.access-wait, thread=own elevation=limited"));
        }
        fails(0x8007000D, "-2147023888", "geolocation.access-wait");
        fails(0x8007000D, "-2147023888", "Bad step", "thread=own elevation=limited");
        fails(0x8007000D, "-2147023888", "geolocation.access-wait", "thread=own\nelevation=limited");
        fails(0x8007000D, "-2147023888", "geolocation.access-wait", "thread=own elevation=limited", "x");
        fails(0x8007000D, "0", "geolocation.access-wait", "thread=own elevation=limited");
        for (String[] bad : new String[][]{null, {}, {"0", "99"}, {"1"}, {"0", "4", "extra"}, {"bad"}}) {
            status = bad;
            check(WindowsLocation.refreshAccess() == WindowsLocation.UNAVAILABLE && !WindowsLocation.enabled());
        }
        status = new String[]{"-2147024846", "location-api.status", "thread=own elevation=default"};
        check(WindowsLocation.refreshAccess() == WindowsLocation.UNAVAILABLE && WindowsLocation.describe().equals(
                "unavailable (HRESULT 0x80070032 at location-api.status, thread=own elevation=default), status unknown"));
        status = new String[]{"-2147024846"};
        check(WindowsLocation.refreshAccess() == WindowsLocation.UNAVAILABLE
                && WindowsLocation.describe().equals("unavailable (HRESULT 0x80070032), status unknown"));
        System.out.println("Desktop location client passed with controlled JNI replies, including revocation and settings.");
    }
}
