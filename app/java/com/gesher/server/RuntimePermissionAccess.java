/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.pm.PackageManager;
import android.content.pm.PermissionInfo;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Base64;
import java.util.List;

/**
 * Host-facing, read/write view of an installed app's requested runtime permissions.
 * Non-runtime and fixed permissions are reported as read-only; they are never exposed
 * as generic switches.
 */
final class RuntimePermissionAccess {
    private RuntimePermissionAccess() {}

    private static ApkPackage installed(PackageManagerService pm, String packageName) {
        if (!SettingsIntents.validPackageName(packageName)) {
            throw new IllegalArgumentException("Invalid package name");
        }
        ApkPackage pkg = pm.get(packageName);
        if (pkg == null || pm.isRemovalPending(packageName)) {
            throw new IllegalArgumentException("Unknown package: " + packageName);
        }
        return pkg;
    }

    private static String encoded(String value) {
        return Base64.getEncoder().encodeToString(value.getBytes(StandardCharsets.UTF_8));
    }

    /** Rows: permission<TAB>b64-name<TAB>b64-group<TAB>granted|denied<TAB>editable|readonly<TAB>flags. */
    static String[] query(PackageManagerService pm, String packageName) {
        ApkPackage pkg = installed(pm, packageName);
        List<String> rows = new ArrayList<>();
        for (String name : pkg.parsed.getRequestedPermissions()) {
            if (pm.get(packageName) != pkg || pm.isRemovalPending(packageName)) {
                throw new SecurityException("Permission owner changed or is retiring");
            }
            PermissionInfo info = pm.permissions().getPermissionInfo(name, packageName, 0);
            if (info == null) continue;
            int flags = pm.permissions().getPermissionFlags(packageName, name, "default:0", 0);
            boolean runtime = info.isRuntime()
                    && (info.protectionLevel & PermissionInfo.PROTECTION_MASK_BASE)
                            == PermissionInfo.PROTECTION_DANGEROUS;
            boolean editable = runtime && pm.permissions().canChangeInSettingsForHost(pkg, name);
            boolean granted = pm.permissions().checkPermission(packageName, name, "default:0", 0)
                    == PackageManager.PERMISSION_GRANTED;
            String group = RuntimePermissionGroups.group(info);
            rows.add("permission\t" + encoded(name) + "\t" + encoded(group == null ? "" : group)
                    + "\t" + (granted ? "granted" : "denied")
                    + "\t" + (editable ? "editable" : "readonly")
                    + "\t" + flags);
        }
        if (pm.get(packageName) != pkg || pm.isRemovalPending(packageName)) {
            throw new SecurityException("Permission owner changed or is retiring");
        }
        return rows.toArray(new String[0]);
    }

    /** Apply one explicit user choice, after revalidating the installed package and manifest. */
    static String set(PackageManagerService pm, String packageName, String permission, boolean allow) {
        ApkPackage pkg = installed(pm, packageName);
        if (permission == null || !pkg.parsed.getRequestedPermissions().contains(permission)) {
            throw new IllegalArgumentException("The app did not request this permission");
        }
        PermissionInfo info = pm.permissions().getPermissionInfo(permission, packageName, 0);
        if (info == null || !info.isRuntime()
                || (info.protectionLevel & PermissionInfo.PROTECTION_MASK_BASE)
                        != PermissionInfo.PROTECTION_DANGEROUS) {
            throw new IllegalArgumentException("This permission is not a changeable runtime permission");
        }
        int flags = pm.permissions().getPermissionFlags(packageName, permission, "default:0", 0);
        if ((flags & (PackageManager.FLAG_PERMISSION_POLICY_FIXED
                | PackageManager.FLAG_PERMISSION_SYSTEM_FIXED)) != 0
                || !pm.permissions().canChangeInSettingsForHost(pkg, permission)) {
            throw new IllegalStateException("This permission cannot be changed in Settings");
        }
        pm.permissions().setRuntimePermissionForHost(pkg, permission, allow);
        boolean granted = pm.permissions().checkPermission(packageName, permission, "default:0", 0)
                == PackageManager.PERMISSION_GRANTED;
        return "permission\t" + encoded(permission) + "\t"
                + (granted ? "granted" : "denied") + "\t" + (allow == granted ? "ok" : "changed");
    }
}
