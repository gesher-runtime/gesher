#!/usr/bin/env python3
"""Run the production auth (IAuthService) contracts of ADR 0091 on a host JVM.

The Android and system-server boundaries are stand-ins with android-16.0.0_r4's
constant values; AuthService, FingerprintService, WindowsHello, WindowsHelloBackend,
WindowsFingerprintBackend, DeviceCredential, ConfirmCredential and OwnerWatch are
compiled unchanged apart from their package, imports, boundary type qualification and
public class visibility; StandIn, the dispatch the service's Binder uses, is compiled
the same way, and WindowsFingerprint with only its JNI declarations replaced by declared
blocking boundary doubles (its Session implementation is unchanged). Tests cover the
sensor-less AOSP answers with no Windows Hello backend, and, with isolated test doubles
only, the device-credential confirmation outcomes, cancellation, replacement, client
death and callback ordering; the one availability decision (natives, Windows build
22000, Windows Hello's answer at start and now) behind canAuthenticate, prompts
and the confirm-credential intent; that intent's results; when a prompt's
owner counts as having left the foreground; the fingerprint reader as a Class 2
sensor (ADR 0100) on BiometricPrompt and the legacy FingerprintManager, their shared
lockout and the refusal of key-bound and Strong requests; WindowsFingerprint's availability
cache (one bounded query at boot, none while a prompt is live); and AOSP's permission on every
IAuthService method through the Binder-facing path. With UserAuthKeys, HelloKeyRoot and
UserAuthReleases (ADR 0102 step 3; tests/biometrics/UserAuthKeyContracts.java.in) compiled
the same way, the contracts also cover the Windows Hello root over a software Windows Hello
key double (creation, the PKCS#1 v1.5 gate and its per-build refusal, lost roots, records
that cannot be read now, through HelloKeyRoot.Dpapi over a stand-in for its natives too,
NTE_BAD_KEY_STATE after an administrator's password reset, lost only on a local account
(a seal round trip, two logon sessions, the kind of account, the records copied aside
and left in place until a new root replaces them), a setup the user declines and its offer again, the unwrap) and auth's four
user-auth key transactions through the Binder-facing path (handles, one redemption per
confirmed handle and uid, process death and expiry, timeout windows and their validities
across restarts, tampered requests). No Windows, WinBio,
DPAPI or hardware-backed authentication is exercised.
Use --source-ref to run the contracts against another revision of the sources.
"""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = {
    "// PRODUCTION_WINDOWS_FINGERPRINT": ("app/java/com/gesher/server/WindowsFingerprint.java",
                                        "final class WindowsFingerprint", "final class WindowsFingerprint"),
    "// PRODUCTION_LEGACY_FINGERPRINT": ("app/java/com/gesher/server/FingerprintService.java",
                                       "public final class FingerprintService", "final class FingerprintService"),
    "// PRODUCTION_FINGERPRINT": ("app/java/com/gesher/server/WindowsFingerprintBackend.java",
                                  "public interface WindowsFingerprintBackend",
                                  "interface WindowsFingerprintBackend"),
    "// PRODUCTION_WINDOWS_HELLO": ("app/java/com/gesher/server/WindowsHello.java",
                                    "final class WindowsHello", "final class WindowsHello"),
    "// PRODUCTION_BACKEND": ("app/java/com/gesher/server/WindowsHelloBackend.java",
                              "public interface WindowsHelloBackend", "interface WindowsHelloBackend"),
    "// PRODUCTION_SERVICE": ("app/java/com/gesher/server/AuthService.java",
                              "public final class AuthService", "final class AuthService"),
    "// PRODUCTION_CREDENTIAL": ("app/java/com/gesher/server/DeviceCredential.java",
                                 "final class DeviceCredential", "final class DeviceCredential"),
    "// PRODUCTION_WATCH": ("app/java/com/gesher/server/OwnerWatch.java",
                            "final class OwnerWatch", "final class OwnerWatch"),
    "// PRODUCTION_CONFIRM": ("app/java/com/gesher/server/ConfirmCredential.java",
                              "final class ConfirmCredential", "final class ConfirmCredential"),
    # The Binder-facing dispatch: every IAuthService call an app makes goes through it.
    "// PRODUCTION_STANDIN": ("app/java/com/gesher/server/StandIn.java",
                              "public final class StandIn", "final class StandIn"),
    # ADR 0102: the Windows Hello root and the user-auth key transactions on auth.
    "// PRODUCTION_KEY_BACKEND": ("app/java/com/gesher/server/WindowsHelloKeyBackend.java",
                                  "public interface WindowsHelloKeyBackend",
                                  "interface WindowsHelloKeyBackend"),
    "// PRODUCTION_USER_AUTH_KEYS": ("app/java/com/gesher/server/UserAuthKeys.java",
                                     "public final class UserAuthKeys", "final class UserAuthKeys"),
    "// PRODUCTION_HELLO_KEY_ROOT": ("app/java/com/gesher/server/HelloKeyRoot.java",
                                     "final class HelloKeyRoot", "final class HelloKeyRoot"),
    "// PRODUCTION_USER_AUTH_RELEASES": ("app/java/com/gesher/server/UserAuthReleases.java",
                                         "final class UserAuthReleases",
                                         "final class UserAuthReleases"),
}
# The root's DPAPI and account natives are the only native declarations replaced: the
# contracts give the root a sealer and an account double, and the host has no DPAPI;
# HostDpapi stands in for the natives' answers (none loaded, a Win32 error, a key the
# password reset replaced, or a reversible transformation; a logon session and the kind of
# account) to exercise HelloKeyRoot.Dpapi.
ROOT_NATIVES = {
    "byte[] nativeCrypt(byte[] bytes, boolean protect, int[] error)":
        "return HostDpapi.crypt(bytes, protect, error);",
    "long nativeLogonSession()": "return HostDpapi.logonSession;",
    "int nativeAccountKind()": "return HostDpapi.accountKind;",
}


def read(relative: str, ref: str | None) -> str:
    if ref:
        return subprocess.check_output(["git", "show", ref + ":" + relative], cwd=ROOT, text=True)
    return (ROOT / relative).read_text()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-ref")
    parser.add_argument("--java-home", default=os.environ.get("JAVA_HOME"))
    args = parser.parse_args()
    harness = (ROOT / "tests/biometrics/AuthServiceContracts.java.in").read_text()
    for marker, (relative, public, private) in SOURCES.items():
        source = read(relative, args.source_ref)
        print(Path(relative).name, "SHA256", hashlib.sha256(source.encode()).hexdigest(), flush=True)
        # The harness declares java.util.* once; Android types are its stand-ins.
        source = re.sub(r"^package .*;\n|^import .*;\n", "", source, flags=re.MULTILINE)
        # StandIn's extension signatures use fully qualified Android boundary types.
        source = source.replace("android.os.Parcel", "Parcel").replace(
            "android.os.RemoteException", "RemoteException")
        if marker == "// PRODUCTION_WINDOWS_FINGERPRINT":
            # Replace JNI declarations only; verify, Session.run and cancel stay production code.
            declarations = {
                "int nativeAvailability(int[] hr)": "return FingerprintNative.availability(hr);",
                "long nativeStart(int pid, String title, String subtitle,\n"
                "            String description, String negativeText, boolean credentialAllowed,\n"
                "            int attemptsLeft, int[] out)":
                    "return FingerprintNative.start();",
                "int nativeForegroundPromptOwner()": "return FingerprintNative.foregroundPromptOwner();",
                "int nativeNext(long handle)": "return FingerprintNative.next(handle);",
                "void nativeCancel(long handle)": "FingerprintNative.cancel(handle);",
                "void nativeRelease(long handle)": "FingerprintNative.release(handle);",
            }
            for declaration, body in declarations.items():
                old = "private static native " + declaration + ";"
                if source.count(old) != 1:
                    raise SystemExit(f"{relative}: expected one JNI declaration {declaration}")
                source = source.replace(old, "private static " + declaration + " { " + body + " }")
        if marker == "// PRODUCTION_HELLO_KEY_ROOT":
            declarations = re.findall(r"\bstatic native ", source)
            if len(declarations) != len(ROOT_NATIVES):
                raise SystemExit(f"{relative}: expected exactly the JNI declarations "
                                 + ", ".join(ROOT_NATIVES))
            for declaration, body in ROOT_NATIVES.items():
                old = "private static native " + declaration + ";"
                if source.count(old) != 1:
                    raise SystemExit(f"{relative}: expected one JNI declaration {declaration}")
                source = source.replace(old, "private static " + declaration + " { " + body + " }")
        if public not in source:
            raise SystemExit(f"{relative}: expected '{public}'")
        harness = harness.replace(marker, source.replace(public, private, 1))
    # The ADR 0102 contracts are their own file, compiled with the harness.
    harness = harness.replace("// USER_AUTH_KEY_CONTRACTS",
                              (ROOT / "tests/biometrics/UserAuthKeyContracts.java.in").read_text())
    executable = lambda name: str(Path(args.java_home) / "bin" / name) if args.java_home else name
    with tempfile.TemporaryDirectory(prefix="gesher-auth-") as temporary:
        work = Path(temporary)
        java = work / "AuthServiceContracts.java"
        java.write_text(harness)
        subprocess.run([executable("javac"), "-Xlint:all", "-Werror", "-d", str(work), str(java)],
                       check=True, timeout=60)
        subprocess.run([executable("java"), "-cp", str(work), "AuthServiceContracts"],
                       check=True, timeout=30)


if __name__ == "__main__":
    main()
