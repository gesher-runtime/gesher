#!/usr/bin/env python3
"""Run actual protected admission and policy-path/publication source on host Java.

APK verification, resource-index generation, permission snapshot selection,
native authenticated role and Windows spawn/ACL application are explicit boundaries.
The synthetic resource sink records the prepared installation and host-file output;
it does not substitute for the separate native APK-resource qualification.
Production spawn order, environment filtering, layout selection, atomic file
publication and policy removal are real.
The Windows launch fixture independently checks policy ACLs and replacement.
"""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(source: str, signature: str) -> str:
    if source.count(signature) != 1:
        raise ValueError("missing or ambiguous production method: " + signature)
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


SUPPORT = r'''
package com.gesher.server;
import java.io.*;
import java.lang.reflect.*;
import java.nio.file.*;
import java.util.*;

final class NetworkAccess { static boolean localNetwork(ApkPackage p) { return false; } static boolean hostLoopback(ApkPackage p) { return false; } }
// Authorization selection is an explicit boundary. Production spawn must
// replace caller-supplied isolation flags with this selected decision.
final class SandboxOptOut { static boolean approved; static boolean approveLaunch(PackageManagerService pm, ApkPackage p) { return approved; } }
final class PackageManager { static void invalidatePackageInfoCache() {} }
final class Binder { static long clearCallingIdentity() { return 0; } static void restoreCallingIdentity(long value) {} }
final class PackageManagerService {
    // The installed-package snapshot the production policy reads (shared-UID members).
    static final List<ApkPackage> installed = new ArrayList<>();
    private Map<String, ApkPackage> mPackages = new LinkedHashMap<>();
    private final AndroidLaunchPolicy.Session mLaunchPolicy;
    // Permission/event side effects and enabled-state persistence are explicit
    // boundaries; admission, map publication and final removal are production.
    private final java.util.concurrent.Executor mPackageEventExecutor = Runnable::run;
    private final PermissionPublisher mPermissions = new PermissionPublisher();
    private static final class PermissionPublisher {
        Runnable publishPackage(ApkPackage pkg, Runnable publication, Object lock) {
            publication.run(); return () -> {};
        }
    }
    private static final class EnabledStore { void retire(String pkg, String owner) {} }
    private EnabledStore enabledStore() { return new EnabledStore(); }
    private void publishPackages(Map<String, ApkPackage> packages) { mPackages = packages; }
    PackageManagerService() {
        for (ApkPackage pkg : installed) mPackages.put(pkg.packageName, pkg);
        mLaunchPolicy = new AndroidLaunchPolicy.Session(mPackages.values());
    }
    // PRODUCTION_PM_LAUNCH_POLICY
    // PRODUCTION_PM_PUBLICATION
    // PRODUCTION_PM_REMOVAL
    Collection<ApkPackage> packages() { return mPackages.values(); }
    void preparePackageResources(ApkPackage pkg) { ResourcePublication.publish(pkg); }
}
// Synthetic publication sink: the real production spawn method calls this
// boundary. Its identity/output/order are consumed by the native-admission sink.
final class ResourcePublication {
    record Published(String pkg, int uid, String owner, String code, Path output) {}
    static boolean fail;
    static int publications;
    static Published published;
    static final List<String> order = new ArrayList<>();
    static void publish(ApkPackage pkg) {
        if (fail) throw new IllegalStateException("fixture resource publication failure", new IOException("fixture write failure"));
        Path output = Path.of(com.gesher.app.Device.root, "fixture-resource-sink", pkg.packageName);
        try {
            Files.createDirectories(output.getParent());
            Files.writeString(output, "pkg=" + pkg.packageName + "\nuid=" + pkg.uid()
                    + "\nowner=" + pkg.enabledStateOwner() + "\ncode=" + pkg.apkPath + "\n");
        } catch (IOException failure) { throw new IllegalStateException("fixture resource publication failure", failure); }
        published = new Published(pkg.packageName, pkg.uid(), pkg.enabledStateOwner(), pkg.apkPath, output);
        ++publications;
        order.add("resources");
    }
}
final class ApkPackage {
    static final String INSTALLATION = "2cf7b610-cbeb-4027-a259-40e1111c1a2c";
    final String packageName;
    final String apkPath;
    final Parsed parsed;
    private final int uid;
    private final boolean systemAddon;
    private String sharedUser;
    static final class Parsed {
        private final int targetSdk;
        Parsed(int targetSdk) { this.targetSdk = targetSdk; }
        int getTargetSdkVersion() { return targetSdk; }
        String[] getSplitCodePaths() { return new String[0]; }
        java.util.List<String> getRequestedPermissions() { return java.util.List.of("android.permission.INTERNET"); }
    }
    long versionCode() { return 1; }
    ApkPackage(String path) { this(path, "fixture.protected", 10001, 34, false); }
    ApkPackage(String path, String packageName, int uid, int targetSdk, boolean systemAddon) {
        this.apkPath = path;
        this.packageName = packageName;
        this.uid = uid;
        this.parsed = new Parsed(targetSdk);
        this.systemAddon = systemAddon;
    }
    int uid() { return uid; }
    boolean isSystemAddon() { return systemAddon; }
    String sharedUserId() { return sharedUser; }
    ApkPackage shared(String value) { sharedUser = value; return this; }
    boolean uidPending() { return false; } // identity admission is an explicit boundary
    void clearComponentStates() {}
    String enabledStateOwner() { return INSTALLATION; }
}
final class ApkEnrollmentVerifier {
    record Archive(String fileName, String splitName, String sha256) {}
    record Identity(String packageName, long versionCode, List<Archive> archives, List<String> currentSignerSha256) {}
    static boolean fail;
    static Identity verifyInstalled(Path directory, String name) { return verify(directory, name); }
    static Identity verify(Path directory, String name) {
        if (fail) throw new SecurityException("fixture verification failure");
        return new Identity(name, 1, List.of(new Archive("base.apk", null, "a".repeat(64))), List.of("b".repeat(64)));
    }
}
final class AppSandbox {
    static boolean failPreparation;
    static int retirements;
    static String retiredPackage;
    static void prepareStoragePolicyFile(ApkPackage pkg, File file) throws IOException {
        if (failPreparation) throw new IOException("fixture staged policy preparation failure");
        if (!Files.readString(file.toPath()).contains("installation=" + pkg.enabledStateOwner() + "\n"))
            throw new AssertionError("staged policy lost the package installation identity");
    }
    static void syncStorageAccess(String packageName, ExternalStorageAccess.Policy policy) {
        if (policy != null) throw new AssertionError("removal did not revoke storage access");
        retiredPackage = packageName;
        ++retirements;
    }
}
final class Zygote {
    static boolean protectedRole;
    static int calls;
    // The launch policy the host expects the package manager to select, written as a
    // literal by each scenario so it cannot follow a production computation.
    static int expectedPolicy = 1 << 16 | 34;
    static int policyBoundaryCalls;
    static boolean nativeProtectedRuntimeEnabled() { return protectedRole; }
    static String windowsPath(String value) { return value; }
    static int nativeStartProtectedRuntime(String value) { return 0; }
    static int nativeSpawnProtected(String pkg, String process, String path, String digest,
            String signer, String owner, String[] archives, int uid, int sdk, int launchPolicy,
            long sequence, String[] environment) throws IOException {
        // The modeled JNI boundary: the selected policy value, not a constant, must arrive.
        ++policyBoundaryCalls;
        if (sdk != 35 || sequence != 1L)
            throw new AssertionError("runtime launch SDK or sequence changed");
        if (launchPolicy != expectedPolicy)
            throw new AssertionError("native admission received launch policy 0x" + Integer.toHexString(launchPolicy)
                    + ", expected 0x" + Integer.toHexString(expectedPolicy));
        return nativeSpawnProtected(pkg, process, path, digest, signer, owner, archives, uid, sdk, sequence, environment);
    }
    // The previous boundary, kept so --spawn-source-ref can still run an earlier revision.
    static int nativeSpawnProtected(String pkg, String process, String path, String digest,
            String signer, String owner, String[] archives, int uid, int sdk, long sequence,
            String[] environment) throws IOException {
        if (archives.length != 2 || !"base.apk".equals(archives[0]) || !digest.equals(archives[1]))
            throw new AssertionError("complete archive generation lost before native admission");
        return nativeSpawnProtected(pkg, process, path, digest, signer, owner, uid, sdk, sequence, environment);
    }
    static int nativeSpawnProtected(String pkg, String process, String path, String digest,
            String signer, String owner, int uid, int sdk, long sequence, String[] environment) throws IOException {
        if (!ApkPackage.INSTALLATION.equals(owner))
            throw new AssertionError("native admission lost the installed owner identity");
        return nativeSpawnProtected(pkg, process, path, digest, signer, uid, sdk, sequence, environment);
    }
    static int nativeSpawnProtected(String pkg, String process, String path, String digest,
            String signer, int uid, int sdk, long sequence, String[] environment) throws IOException {
        ++calls;
        File policy = ExternalStorageAccess.policyFile(pkg);
        if (!policy.isFile()) throw new AssertionError("native admission ran before policy publication");
        String value = Files.readString(policy.toPath());
        if (!value.contains("pkg=" + pkg + "\nuid=" + uid + "\n")
                || !value.contains("installation=" + ApkPackage.INSTALLATION + "\n")
                || !value.contains("mode=" + ExternalStorageAccess.mode.name() + "\n"))
            throw new AssertionError("native admission received stale or wrong-identity policy");
        ResourcePublication.Published resources = ResourcePublication.published;
        if (resources == null || !resources.pkg().equals(pkg) || resources.uid() != uid
                || !resources.owner().equals(ApkPackage.INSTALLATION) || !resources.code().equals(path)
                || !Files.readString(resources.output()).contains("owner=" + ApkPackage.INSTALLATION + "\n"))
            throw new AssertionError("native admission ran without this attempt's installed resource publication");
        if (!ResourcePublication.order.equals(List.of("resources", "storage")))
            throw new AssertionError("resource/storage publication order changed: " + ResourcePublication.order);
        ResourcePublication.order.add("native");
        Map<String, String> selected = new HashMap<>();
        for (String entry : environment) {
            if (entry.startsWith("GESHER_UID=") || entry.startsWith("GESHER_BINDER_UID=")
                    || entry.startsWith("GESHER_APP_PACKAGE=") || entry.startsWith("GESHER_BINDER="))
                throw new AssertionError("caller-selected authority identity was forwarded");
            int equal = entry.indexOf('=');
            if (equal > 0 && Set.of("GESHER_INET", "GESHER_LAN", "GESHER_HOST_LOOPBACK",
                    "GESHER_ISOLATION_APPROVED").contains(entry.substring(0, equal))) {
                if (selected.put(entry.substring(0, equal), entry.substring(equal + 1)) != null)
                    throw new AssertionError("duplicate caller-selected permission or isolation flag");
            }
        }
        if (!"1".equals(selected.get("GESHER_INET")) || !"0".equals(selected.get("GESHER_LAN")) ||
                !"0".equals(selected.get("GESHER_HOST_LOOPBACK")) ||
                !(SandboxOptOut.approved ? "1" : "0").equals(selected.get("GESHER_ISOLATION_APPROVED")))
            throw new AssertionError("native admission did not receive the selected permission/isolation decision");
        return 700 + calls;
    }
}
public final class ProtectedStoragePublicationHost {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    static int spawn(ApkPackage pkg) throws Exception { return spawn(pkg, pkg.packageName); }
    static int spawn(ApkPackage pkg, String processName) throws Exception {
        return spawn(new PackageManagerService(), pkg, processName);
    }
    static int spawn(PackageManagerService pm, ApkPackage pkg, String processName) throws Exception {
        // Each attempt must invoke resource preparation; an earlier successful
        // launch cannot hide a removed, reordered or skipped boundary call.
        ResourcePublication.published = null;
        ResourcePublication.order.clear();
        // Also run the prior production method as a semantic negative control.
        // Its old signature must still reach the native admission boundary.
        for (Method method : ProtectedRuntime.class.getDeclaredMethods()) {
            if (!method.getName().equals("spawn")) continue;
            List<String> environment = List.of("GESHER_UID=0", "GESHER_BINDER_UID=0",
                    "GESHER_APP_PACKAGE=fixture.other", "GESHER_BINDER=untrusted", "GESHER_INET=0",
                    "GESHER_LAN=1", "GESHER_HOST_LOOPBACK=1", "GESHER_ISOLATION_APPROVED=1");
            // The current signature has six parameters, the preceding one five.
            Object[] arguments = method.getParameterCount() == 6
                    ? new Object[]{pm, pkg, processName, 1L, 35, environment}
                    : new Object[]{pkg, processName, 1L, 35, environment};
            try { return (Integer)method.invoke(null, arguments); }
            catch (InvocationTargetException error) {
                if (error.getCause() instanceof Exception cause) throw cause;
                throw (Error)error.getCause();
            }
        }
        throw new AssertionError("missing production spawn method");
    }
    // Each scenario states the policy Android's seapp_contexts selects for it as a literal
    // (class << 16 | seinfo target SDK) and the real AndroidLaunchPolicy must reach native
    // admission with exactly that value. Scenarios differ, so no single constant passes.
    static void expectPolicy(String label, int expected, ApkPackage launched, String process,
            ApkPackage... members) throws Exception {
        PackageManagerService.installed.clear();
        PackageManagerService.installed.addAll(List.of(members));
        Zygote.expectedPolicy = expected;
        int before = Zygote.policyBoundaryCalls;
        check(spawn(launched, process) > 700 && Zygote.policyBoundaryCalls == before + 1, label);
    }
    static void launchPolicySelection(ApkPackage pkg) throws Exception {
        ApkEnrollmentVerifier.fail = false;
        ResourcePublication.fail = false;
        ExternalStorageAccess.failPublication = false;
        String path = pkg.apkPath;
        String name = pkg.packageName;
        expectPolicy("an ordinary app reaches native admission with its own target SDK", 0x10022, pkg, name, pkg);
        expectPolicy("a sharedUserId member lowers the group's target SDK", 0x10019, pkg, name, pkg,
                new ApkPackage(path, "fixture.member", 10001, 25, false));
        expectPolicy("a member of another UID does not change the policy", 0x10022, pkg, name, pkg,
                new ApkPackage(path, "fixture.other", 10002, 25, false));
        ApkPackage legacy = new ApkPackage(path, name, 10001, 0, false);
        expectPolicy("manifest SDK 0 is packed as 0x10000 at modeled JNI (separate runtime SDK 35)", 0x10000, legacy, name, legacy);
        expectPolicy("a legacy sharedUserId member gives the launched package the legacy policy", 0x10000, pkg, name,
                pkg, new ApkPackage(path, "fixture.legacy", 10001, 0, false));
        ApkPackage addon = new ApkPackage(path, name, 10001, 34, true);
        expectPolicy("a verified system addon is privileged", 0x20022, addon, name, addon);
        expectPolicy("a system addon's GMS process is gmscore_app", 0x30022, addon, "com.google.android.gms:snet", addon);
        // Keep one modeled PM across real production publication/removal and
        // spawn methods. A fresh PM per launch would hide a Session bypass.
        ApkPackage first = new ApkPackage(path, "fixture.shared.first", 10111, 25, false).shared("fixture.group");
        ApkPackage second = new ApkPackage(path, "fixture.shared.second", 10111, 34, false).shared("fixture.group");
        PackageManagerService.installed.clear();
        PackageManagerService.installed.addAll(List.of(first, second));
        PackageManagerService retained = new PackageManagerService();
        retained.removePrepared(first.packageName);
        Zygote.expectedPolicy = 0x10019;
        check(spawn(retained, second, second.packageName) > 700,
                "the actual PM accessor and JNI retain the boot SDK after partial removal");
        ApkPackage update = new ApkPackage(path, second.packageName, 10111, 35, false).shared("fixture.group");
        retained.publishPrepared(update, retained);
        check(spawn(retained, update, update.packageName) > 700,
                "production replacement publication preserves the active shared group SDK");
        retained.removePrepared(update.packageName);
        ApkPackage reborn = new ApkPackage(path, "fixture.shared.reborn", 10111, 35, false).shared("fixture.group");
        retained.publishPrepared(reborn, retained);
        Zygote.expectedPolicy = 0x10023;
        check(spawn(retained, reborn, reborn.packageName) > 700,
                "production final removal retires policy before reusing a numeric shared UID");
        // Control: a mismatched expected value must be reported by the native boundary,
        // so a passing scenario above is not a vacuous comparison.
        Zygote.expectedPolicy = 0x10023;
        PackageManagerService.installed.clear();
        PackageManagerService.installed.add(pkg);
        int calls = Zygote.calls;
        try { spawn(pkg); throw new IllegalStateException("mismatched launch policy was accepted"); }
        catch (AssertionError expected) {
            check(Zygote.calls == calls && expected.getMessage().contains("0x10022"),
                    "a mismatched launch policy is rejected before native admission proceeds");
        }
    }
    public static void main(String[] args) throws Exception {
        com.gesher.app.Device.root = args[0];
        Files.createDirectories(Path.of(args[0]));
        check(ExternalStorageAccess.policyFile("fixture.protected").toPath().equals(
                Path.of(args[0], "system", "storage-policy", "fixture.protected")), "ordinary layout preserved");
        ApkPackage pkg = new ApkPackage(Path.of(args[0], "base.apk").toString());
        Path legacyFile = ExternalStorageAccess.policyFile(pkg.packageName).toPath();
        ExternalStorageAccess.syncPackage(new PackageManagerService(), pkg);
        check(Files.isRegularFile(legacyFile, LinkOption.NOFOLLOW_LINKS), "ordinary publication still uses a regular policy file");
        Path sibling = legacyFile.resolveSibling("fixture.untouched");
        Files.writeString(sibling, "other package snapshot");
        ExternalStorageAccess.removePackage(null, pkg.packageName);
        check(!Files.exists(legacyFile) && AppSandbox.retirements == 1
                && pkg.packageName.equals(AppSandbox.retiredPackage), "ordinary policy removal still revokes access");
        check(Files.readString(sibling).equals("other package snapshot"), "ordinary removal preserves neighboring policies");
        try { ExternalStorageAccess.configureProtectedRuntime(); throw new AssertionError("unprotected layout switch accepted"); }
        catch (SecurityException expected) { ++checks; }
        Zygote.protectedRole = true;
        ExternalStorageAccess.configureProtectedRuntime();
        check(ExternalStorageAccess.policyFile("fixture.protected").toPath().equals(
                Path.of(args[0], "system", "storage-policy", "fixture.protected", "policy")), "protected per-package layout");
        for (String invalid : new String[]{"../other", "fixture/other", "fixture\\other", "..", "", "fixture\u0000other"})
            check(ExternalStorageAccess.policyFile(invalid) == null, "policy path rejects invalid package");
        Path removedLegacy = legacyFile.resolveSibling("fixture.retired");
        Files.writeString(removedLegacy, "v=1\npkg=fixture.retired\nmode=MANAGER\n");
        ExternalStorageAccess.removePackage(null, "fixture.retired");
        check(!Files.exists(removedLegacy) && AppSandbox.retirements == 2
                && "fixture.retired".equals(AppSandbox.retiredPackage), "protected removal deletes an unpublished legacy policy and revokes access");
        check(Files.readString(sibling).equals("other package snapshot"), "legacy removal preserves neighboring policies");
        Files.writeString(legacyFile, "v=1\npkg=fixture.protected\nmode=SCOPED\n");
        AppSandbox.failPreparation = true;
        try { spawn(pkg); throw new AssertionError("failed legacy conversion launched a process"); }
        catch (UncheckedIOException expected) {
            check(Zygote.calls == 0 && ResourcePublication.order.equals(List.of("resources")),
                    "failed staged policy preparation prevents native admission during legacy conversion");
            check(Files.isDirectory(legacyFile, LinkOption.NOFOLLOW_LINKS)
                    && !Files.exists(ExternalStorageAccess.policyFile(pkg.packageName).toPath()),
                    "failed legacy conversion leaves no published policy");
            try (var children = Files.list(legacyFile)) {
                check(children.findAny().isEmpty(), "failed legacy conversion removes its temporary snapshot");
            }
        }
        AppSandbox.failPreparation = false;
        int resourcesBeforeLaunches = ResourcePublication.publications;
        check(spawn(pkg) == 701, "first launch publishes before native admission");
        check(Files.isDirectory(legacyFile)
                && Files.isRegularFile(ExternalStorageAccess.policyFile("fixture.protected").toPath()),
                "legacy regular policy file replaced by protected per-package policy directory");
        ExternalStorageAccess.mode = ExternalStorageAccess.Mode.SCOPED;
        check(spawn(pkg) == 702, "relaunch publishes current downgrade instead of reusing stale policy");
        SandboxOptOut.approved = true;
        check(spawn(pkg) == 703, "only the selected isolation decision reaches native admission");
        check(ResourcePublication.publications == resourcesBeforeLaunches + 3
                && ResourcePublication.order.equals(List.of("resources", "storage", "native")),
                "every launch publishes its installed resource identity before storage and native admission");
        String policyBeforeFailure = Files.readString(ExternalStorageAccess.policyFile(pkg.packageName).toPath());
        int resourcePublications = ResourcePublication.publications;
        int storagePublications = ExternalStorageAccess.publications;
        ResourcePublication.fail = true;
        ExternalStorageAccess.mode = ExternalStorageAccess.Mode.MANAGER;
        try { spawn(pkg); throw new AssertionError("failed resource publication launched a process"); }
        catch (IllegalStateException expected) {
            check(Zygote.calls == 3 && ResourcePublication.publications == resourcePublications
                    && ExternalStorageAccess.publications == storagePublications
                    && ResourcePublication.order.isEmpty(),
                    "resource publication failure prevents storage publication and native admission");
            check(policyBeforeFailure.equals(Files.readString(ExternalStorageAccess.policyFile(pkg.packageName).toPath())),
                    "resource publication failure leaves the actual external storage policy unchanged");
        }
        ResourcePublication.fail = false;
        ExternalStorageAccess.mode = ExternalStorageAccess.Mode.SCOPED;
        ExternalStorageAccess.failPublication = true;
        try { spawn(pkg); throw new AssertionError("failed policy publication launched a process"); }
        catch (UncheckedIOException expected) {
            check(Zygote.calls == 3 && ResourcePublication.publications == resourcePublications + 1
                    && ResourcePublication.order.equals(List.of("resources")),
                    "storage publication failure follows resource publication but prevents native admission");
        }
        ExternalStorageAccess.failPublication = false;
        ApkEnrollmentVerifier.fail = true;
        int publications = ExternalStorageAccess.publications;
        resourcePublications = ResourcePublication.publications;
        try { spawn(pkg); throw new AssertionError("unverified package launched"); }
        catch (SecurityException expected) {
            check(Zygote.calls == 3 && publications == ExternalStorageAccess.publications
                    && resourcePublications == ResourcePublication.publications && ResourcePublication.order.isEmpty(),
                    "failed verification precedes both publications and native admission");
        }
        int retirements = AppSandbox.retirements;
        ExternalStorageAccess.removePackage(new PackageManagerService(), pkg.packageName);
        check(!Files.exists(ExternalStorageAccess.policyFile(pkg.packageName).toPath())
                && Files.isDirectory(legacyFile) && AppSandbox.retirements == retirements + 1,
                "protected removal retires the current policy while retaining its package directory");
        ExternalStorageAccess.removePackage(null, pkg.packageName);
        check(AppSandbox.retirements == retirements + 2 && !Files.exists(ExternalStorageAccess.policyFile(pkg.packageName).toPath()),
                "repeated protected removal is idempotent and still reconciles revocation");
        ExternalStorageAccess.removePackage(null, "fixture.absent");
        check(!Files.exists(legacyFile.resolveSibling("fixture.absent")) && AppSandbox.retirements == retirements + 3,
                "absent protected removal does not create a policy directory");
        check(Files.readString(sibling).equals("other package snapshot"), "publication and removal leave neighboring legacy snapshots intact");
        boolean allowLegacy = args.length == 2 && Boolean.parseBoolean(args[1]);
        if (!allowLegacy && (Zygote.policyBoundaryCalls == 0 || Zygote.policyBoundaryCalls != Zygote.calls))
            throw new AssertionError("missing launch policy boundary");
        if (Zygote.policyBoundaryCalls > 0) launchPolicySelection(pkg);
        System.out.println("Protected storage publication: " + checks + " checks; host filesystem, explicit APK/resource-index/native boundaries");
    }
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    parser.add_argument('--spawn-source-ref')
    args = parser.parse_args()
    source_path = 'app/java/com/gesher/server/ProtectedRuntime.java'
    spawn = subprocess.check_output(['git', 'show', args.spawn_source_ref + ':' + source_path], cwd=ROOT).decode() \
        if args.spawn_source_ref else (ROOT / source_path).read_text()
    policy = (ROOT / 'app/java/com/gesher/server/ExternalStorageAccess.java').read_text()
    launch_policy = (ROOT / 'app/java/com/gesher/server/AndroidLaunchPolicy.java').read_text()
    methods = '\n'.join(function(policy, signature) for signature in (
        'static void configureProtectedRuntime()', 'public static File policyFile(',
        'private static boolean isDataDirAvailable()', 'private static void writeAtomically(',
        'static void removePackage(PackageManagerService pm, String packageName)'))
    print('production spawn SHA256 ' + hashlib.sha256(spawn.encode()).hexdigest(), flush=True)
    print('production policy methods SHA256 ' + hashlib.sha256(methods.encode()).hexdigest(), flush=True)
    print('production launch policy SHA256 ' + hashlib.sha256(launch_policy.encode()).hexdigest(), flush=True)
    run(args, spawn, launch_policy, methods)
    call = 'pm.androidLaunchPolicy(pkg, processName)'
    if call not in spawn:
        call = 'AndroidLaunchPolicy.of(pm.packages(), pkg, processName)' # explicit historical comparison
    if call in spawn:
        # Mutation controls: a spawn that sends a constant, or drops the policy, must fail
        # the host. The harness is not satisfied by any value the production class did not select.
        mutations = (
            ('constant ordinary policy', spawn.replace(call, '(1 << 16 | 34)'), 'native admission received launch policy'),
            ('zero policy', spawn.replace(call, '0'), 'native admission received launch policy'),
            ('omitted policy argument', spawn.replace(call + ', ', ''), 'missing launch policy boundary'),
            ('zero runtime SDK', spawn.replace('pkg.uid(), targetSdk,', 'pkg.uid(), 0,'), 'runtime launch SDK or sequence changed'),
            ('zero sequence', spawn.replace(', startSeq,', ', 0L,'), 'runtime launch SDK or sequence changed'),
        )
        for label, mutated, expected_error in mutations:
            if mutated == spawn:
                raise SystemExit('mutation control did not change production source: ' + label)
            print('mutation control (' + label + '): expecting the host to fail', flush=True)
            run(args, mutated, launch_policy, methods, expected_error=expected_error)
    # Exercise a retained PM through its actual accessor and removal method.
    pm_source = (ROOT / 'app/java/com/gesher/server/PackageManagerService.java').read_text()
    accessor = function(pm_source, 'synchronized int androidLaunchPolicy(')
    removal = function(pm_source, 'synchronized ApkPackage removePrepared(')
    if not args.spawn_source_ref:
        bypass = accessor.replace('mLaunchPolicy.of(', 'AndroidLaunchPolicy.of(')
        if bypass == accessor:
            raise SystemExit('session bypass mutation did not change production source')
        run(args, spawn, launch_policy, methods,
            expected_error='native admission received launch policy 0x10022, expected 0x10019',
            pm_launch_policy=bypass)
        missing_retire = removal.replace('mLaunchPolicy.retired(map.values(), p);', '')
        if missing_retire == removal:
            raise SystemExit('final retirement mutation did not change production source')
        run(args, spawn, launch_policy, methods,
            expected_error='native admission received launch policy 0x10019, expected 0x10023',
            pm_removal=missing_retire)


def run(args, spawn: str, launch_policy: str, methods: str, expected_error: str | None = None,
        pm_launch_policy: str | None = None, pm_removal: str | None = None) -> None:
    with tempfile.TemporaryDirectory(prefix='gesher-protected-policy-') as temporary:
        work = Path(temporary)
        pm_source = (ROOT / 'app/java/com/gesher/server/PackageManagerService.java').read_text()
        pm_host = SUPPORT.replace('// PRODUCTION_PM_LAUNCH_POLICY', pm_launch_policy or function(
            pm_source, 'synchronized int androidLaunchPolicy(')).replace(
            '// PRODUCTION_PM_PUBLICATION', function(pm_source,
                'synchronized void publishPrepared(ApkPackage p, Object publicationLock)')).replace(
            '// PRODUCTION_PM_REMOVAL', pm_removal or function(pm_source, 'synchronized ApkPackage removePrepared('))
        sources = {
            'AndroidLaunchPolicy.java': launch_policy,
            'Manifest.java': 'package android; public class Manifest { public static class permission { public static final String INTERNET = \"android.permission.INTERNET\"; } }',
            'ProtectedRuntime.java': spawn,
            'ProtectedStoragePublicationHost.java': pm_host,
            'Device.java': 'package com.gesher.app; public class Device { public static String root; public static String dataDir() { return root; } }',
            'ExternalStorageAccess.java': '''package com.gesher.server;
import java.io.*; import java.nio.file.*; import java.nio.charset.StandardCharsets; import java.util.Arrays;
import java.util.concurrent.ConcurrentHashMap; import java.util.concurrent.atomic.AtomicLong;
import com.gesher.app.Device;
final class ExternalStorageAccess {
    private static volatile boolean sProtectedPolicyDirectories;
    private static final Object PUBLICATION_LOCK = new Object();
    private static final AtomicLong PUBLICATION_REVISION = new AtomicLong();
    private record PackageKey(PackageManagerService pm, String name) {}
    private static final ConcurrentHashMap<PackageKey, Object> FAILURES = new ConcurrentHashMap<>();
    enum Mode { MANAGER, SCOPED }
    record Policy(Mode mode, int mediaMask) {}
    static Mode mode = Mode.MANAGER;
    static boolean failPublication;
    static int publications;
    static boolean declaresPermission(ApkPackage pkg) { return true; }
    // Permission/PM publication selection is covered by the separate production
    // storage contracts. Here the actual atomic writer runs at this boundary.
    static void syncPackage(PackageManagerService pm, ApkPackage pkg) {
        if (failPublication) throw new UncheckedIOException(new IOException("fixture write failure"));
        try { writeAtomically(pkg, new Policy(mode, 0), policyFile(pkg.packageName)); ++publications; ResourcePublication.order.add("storage"); }
        catch (IOException error) { throw new UncheckedIOException(error); }
    }
''' + methods + '\n}',
        }
        for name, content in sources.items():
            (work / name).write_text(content, encoding='utf-8')
        subprocess.run([str(args.java_home / 'bin/javac'), '-d', str(work),
                        *[str(work / name) for name in sources]], check=True, timeout=60)
        result = subprocess.run([str(args.java_home / 'bin/java'), '-XX:-UsePerfData', '-cp', str(work),
                                 'com.gesher.server.ProtectedStoragePublicationHost', str(work / 'data'),
                                 str(bool(args.spawn_source_ref) and expected_error is None).lower()],
                                capture_output=True, text=True, timeout=60)
        if expected_error is not None:
            if result.returncode == 0 or 'java.lang.AssertionError: ' + expected_error not in result.stderr:
                raise SystemExit('mutation control was not rejected by the host:\n' + result.stdout + result.stderr)
            print('mutation control rejected: ' + result.stderr.strip().splitlines()[0], flush=True)
            return
        print(result.stdout, end='')
        if result.returncode:
            raise SystemExit(result.stderr + 'host failed with exit code ' + str(result.returncode))


if __name__ == '__main__':
    main()
