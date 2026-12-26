/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.os.Binder;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

/** Callers by pid: each a package with a target SDK, grants and neverForLocation. */
class FakeCallers implements BluetoothBroker.Callers {
    static final class App {
        final String pkg;
        volatile int target;
        final Set<String> granted = new HashSet<>();
        volatile boolean neverForLocation;

        App(String pkg, int target, String... granted) {
            this.pkg = pkg;
            this.target = target;
            for (String g : granted) this.granted.add(g);
        }
    }

    final Map<Integer, App> byPid = new HashMap<>();
    final Map<String, App> byPackage = new HashMap<>();

    App add(int pid, String pkg, int target, String... granted) {
        App app = new App(pkg, target, granted);
        synchronized (this) {
            byPid.put(pid, app);
            byPackage.put(pkg, app);
        }
        return app;
    }

    @Override
    public synchronized String callerPackage() {
        App app = byPid.get(Binder.getCallingPid());
        return app == null ? null : app.pkg;
    }

    @Override
    public synchronized int targetSdk(String packageName) {
        return byPackage.get(packageName).target;
    }

    @Override
    public synchronized boolean granted(String packageName, String permission) {
        return byPackage.get(packageName).granted.contains(permission);
    }

    @Override
    public synchronized boolean neverForLocation(String packageName) {
        return byPackage.get(packageName).neverForLocation;
    }
}
