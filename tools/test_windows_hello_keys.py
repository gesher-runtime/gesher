#!/usr/bin/env python3
"""Run the Windows Hello key backend's host contracts (ADR 0102 step 2) on a host JVM.

WindowsHelloKeyBackend and WindowsHelloKeys are compiled unchanged apart from their
package, imports and public visibility; WindowsHelloKeys' JNI declarations are replaced
by calls into KeysNative, a scripted double of compat/devices/hello_key_jni.cc defined
in tests/biometrics/WindowsHelloKeysContracts.java.in. The contracts cover the backend
without natives, result and HRESULT mapping, argument limits, exactly one completion off
the caller's thread and only after create or sign has returned, cancel and release
ordering, a worker thread that cannot be started (the dialog cancelled, awaited and
released on the caller's thread, no completion), an OutOfMemoryError while the
signature is handed over, stable log names, and the PKCS#1 v1.5 check the Windows Hello
root applies to its first signature. No Windows call is made; the native backend's own
contracts are tests/biometrics/hello_key_windows_test.cc.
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
    "// PRODUCTION_KEY_BACKEND": ("app/java/com/gesher/server/WindowsHelloKeyBackend.java",
                                  "public interface WindowsHelloKeyBackend",
                                  "interface WindowsHelloKeyBackend"),
    "// PRODUCTION_HELLO_KEYS": ("app/java/com/gesher/server/WindowsHelloKeys.java",
                                 "final class WindowsHelloKeys", "final class WindowsHelloKeys"),
}
NATIVES = {
    "int nativeSupported(int[] hr)": "return WindowsHelloKeysContracts.KeysNative.supported(hr);",
    "byte[] nativeOpen(String name, int[] out)":
        "return WindowsHelloKeysContracts.KeysNative.open(name, out);",
    "int nativeDelete(String name, int[] hr)":
        "return WindowsHelloKeysContracts.KeysNative.delete(name, hr);",
    "long nativeStartCreate(int pid, String name, boolean replace, int[] out)":
        "return WindowsHelloKeysContracts.KeysNative.start(pid, name, replace, null, out);",
    "long nativeStartSign(int pid, String name, byte[] data, int[] out)":
        "return WindowsHelloKeysContracts.KeysNative.start(pid, name, false, data, out);",
    "byte[] nativeAwait(long handle, int[] out)":
        "return WindowsHelloKeysContracts.KeysNative.await(handle, out);",
    "void nativeCancel(long handle)": "WindowsHelloKeysContracts.KeysNative.cancel(handle);",
    "void nativeRelease(long handle)": "WindowsHelloKeysContracts.KeysNative.release(handle);",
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
    harness = (ROOT / "tests/biometrics/WindowsHelloKeysContracts.java.in").read_text()
    for marker, (relative, public, private) in SOURCES.items():
        source = read(relative, args.source_ref)
        print(Path(relative).name, "SHA256", hashlib.sha256(source.encode()).hexdigest(), flush=True)
        # The harness imports what the production files import.
        source = re.sub(r"^package .*;\n|^import .*;\n", "", source, flags=re.MULTILINE)
        if marker == "// PRODUCTION_HELLO_KEYS":
            native_count = len(re.findall(r"\bprivate static native ", source))
            if native_count != len(NATIVES):
                raise SystemExit(f"{relative}: expected {len(NATIVES)} JNI declarations, "
                                 f"found {native_count}")
            for declaration, body in NATIVES.items():
                old = "private static native " + declaration + ";"
                if source.count(old) != 1:
                    raise SystemExit(f"{relative}: expected one JNI declaration {declaration}")
                source = source.replace(old, "private static " + declaration + " { " + body + " }")
        if public not in source:
            raise SystemExit(f"{relative}: expected '{public}'")
        harness = harness.replace(marker, source.replace(public, private, 1))
    executable = lambda name: str(Path(args.java_home) / "bin" / name) if args.java_home else name
    with tempfile.TemporaryDirectory(prefix="gesher-hello-keys-") as temporary:
        work = Path(temporary)
        java = work / "WindowsHelloKeysContracts.java"
        java.write_text(harness)
        subprocess.run([executable("javac"), "-Xlint:all", "-Werror", "-d", str(work), str(java)],
                       check=True, timeout=60)
        subprocess.run([executable("java"), "-cp", str(work), "WindowsHelloKeysContracts"],
                       check=True, timeout=60)


if __name__ == "__main__":
    main()
