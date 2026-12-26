/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.pm.Signature;

import java.io.File;
import java.io.IOException;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.HexFormat;
import java.util.Properties;
import java.util.UUID;

/** The desktop user's authorization for one installed APK generation. */
final class SandboxOptOut {
    private SandboxOptOut() {}

    private static File file() {
        return new File(Device.dataDir(), "system/sandbox-opt-outs.properties");
    }

    private static String receipt(ApkPackage pkg) {
        Signature[] signers = pkg.verifiedSignatures();
        if (signers == null || signers.length == 0 || pkg.firstInstallTime() <= 0) {
            throw new SecurityException("The installed app has no verified signing identity");
        }
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            String[] hashes = Arrays.stream(signers).map(signer ->
                    HexFormat.of().formatHex(digest.digest(signer.toByteArray()))).sorted().toArray(String[]::new);
            if (pkg.isStagedAddon()) {
                // A bundled addon (microG) is staged again at every device start, with a
                // new parse time (MicrogAddons): that would revoke the approval at each
                // restart (#915). Its installation owner and the exact APK content
                // verified at staging are the generation. Another owner (the slot was
                // retired, for instance by uninstalling an ordinary app of that name)
                // or any other APK needs a new approval.
                String owner = pkg.enabledStateOwner();
                if (owner == null) throw new SecurityException("The staged addon has no installation owner");
                return "staged:" + UUID.fromString(owner) + ":" + pkg.versionCode() + ":"
                        + pkg.stagedAddonSha256() + ":" + String.join(",", hashes);
            }
            return pkg.firstInstallTime() + ":" + pkg.versionCode() + ":" + pkg.apkPath + ":"
                    + String.join(",", hashes);
        } catch (NoSuchAlgorithmException impossible) {
            throw new AssertionError(impossible);
        }
    }

    /** A read-only query, as `app-isolation PACKAGE` reports it; it changes nothing. */
    static synchronized boolean isApproved(ApkPackage pkg) {
        try {
            Properties approved = PrivateStateFile.read(file().toPath());
            return approved != null && approved.containsKey(pkg.packageName)
                    && PortableContext.matchesReceipt(approved.getProperty(pkg.packageName), receipt(pkg));
        } catch (IOException | IllegalArgumentException | SecurityException malformed) {
            return false;
        }
    }

    /**
     * The decision for a launch of the current {@code pkg}, made durable. An isolated
     * launch of a protected package moves its data back to private storage (the private
     * runtime does so when the launch is not approved). So a stored approval that this
     * portable context honours but that names another generation is removed first:
     * otherwise it could match again, for instance when an earlier staged microG APK
     * returns, and approve a launch whose data is already private, which the runtime
     * refuses. Only a launch revokes. A status query, which starts nothing, does not.
     * An approval stored under another portable context is never removed here: it
     * cannot match in this one, and that context's own data may still be unisolated.
     * An approval file that cannot be read or rewritten throws: the private runtime's
     * launch then fails rather than leave an approval its private data no longer has.
     */
    static synchronized boolean approveLaunch(PackageManagerService pm, ApkPackage pkg) throws IOException {
        Properties approved = PrivateStateFile.read(file().toPath());
        String stored = approved == null ? null : approved.getProperty(pkg.packageName);
        if (stored == null) return false;
        String current;
        try {
            current = receipt(pkg);
        } catch (IllegalArgumentException | SecurityException unverifiable) {
            // An unverifiable package launches isolated, so its approval ends here too:
            // a kept approval could match again once it verifies, after this launch
            // already moved the data to private storage.
            current = null;
        }
        if (current != null && PortableContext.matchesReceipt(stored, current)) return true;
        // A stale record (an update already replaced it) cannot revoke its successor's approval.
        if (PortableContext.ownsReceipt(stored) && pm.get(pkg.packageName) == pkg
                && !pm.isRemovalPending(pkg.packageName)) {
            approved.remove(pkg.packageName);
            PrivateStateFile.write(file().toPath(), approved);
        }
        return false;
    }

    private static synchronized void write(String packageName, String receipt) throws IOException {
        Properties approved = PrivateStateFile.read(file().toPath());
        if (approved == null) approved = new Properties();
        if (receipt == null) approved.remove(packageName);
        else approved.setProperty(packageName, receipt);
        PrivateStateFile.write(file().toPath(), approved);
    }

    static String change(String packageName, String operation, Installer installer,
            PackageManagerService pm, ActivityTaskManagerService atm) throws IOException {
        if (installer == null || !SystemServer.isProtectedDevice()) {
            throw new UnsupportedOperationException("App isolation settings require the installed desktop sandbox");
        }
        if (packageName == null || packageName.length() > 255 ||
                !packageName.matches("[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z0-9_]+)+")) {
            throw new IllegalArgumentException("Invalid installed app package");
        }
        ApkPackage pkg = pm.get(packageName);
        if (pkg == null || pm.isRemovalPending(packageName) || pkg.firstInstallTime() <= 0
                || pkg.uid() < android.os.Process.FIRST_APPLICATION_UID) {
            throw new IllegalArgumentException("No eligible installed app " + packageName);
        }
        if ("status".equals(operation)) return isApproved(pkg) ? "unisolated" : "isolated";
        boolean unisolated = "unisolated".equals(operation);
        boolean privateRuntime = ProtectedRuntime.enabled();
        if (!unisolated && !"isolated".equals(operation)) {
            throw new IllegalArgumentException("Unknown app isolation setting");
        }
        String verified = unisolated ? PortableContext.receipt(receipt(pkg)) : null;
        if (unisolated) {
            if (!privateRuntime && isApproved(pkg)) return "unisolated";
            AccountSecretStore.ensureLoaded();
            // Private desktop commands require a real elevated Windows token
            // at the service boundary. Its fixed frontend displays the warning.
            if (!privateRuntime && !nativeConfirm(packageName)) return "cancelled";
        }
        synchronized (installer) {
            if (pm.get(packageName) != pkg || pm.isRemovalPending(packageName)) {
                throw new IllegalStateException("The installed app changed. Try again to review the current app.");
            }
            Dexopt.packageChanging(packageName); Dexopt.awaitCompiler();
            try {
                atm.withStoppedProtectedInstallation(pkg, () -> {
                    if (privateRuntime) {
                        int error = Zygote.prepareProtectedIsolation(pkg, unisolated);
                        if (error != 0) throw new IOException("Cannot prepare app isolation transition: " + error);
                    }
                    write(packageName, verified);
                    if (privateRuntime) {
                        int error = Zygote.commitProtectedIsolation(pkg, unisolated);
                        if (error != 0) throw new IOException("App isolation recovery is required: " + error);
                    }
                });
            } finally { Dexopt.packagesChanged(); }
        }
        return operation;
    }

    private static native boolean nativeConfirm(String packageName);
}
