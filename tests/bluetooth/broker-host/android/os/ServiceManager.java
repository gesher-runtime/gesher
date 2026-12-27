/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package android.os;

import java.util.HashMap;
import java.util.Map;

/** Host boundary: the app process's view of the service registry. */
public final class ServiceManager {
    public static final Map<String, IBinder> SERVICES = new HashMap<>();

    public static IBinder getService(String name) {
        synchronized (SERVICES) {
            return SERVICES.get(name);
        }
    }
}
