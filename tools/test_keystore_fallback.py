#!/usr/bin/env python3
"""Run the production software keystore with only the app data directory supplied by a fixture."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "tests/biometrics/keystore"


def check_process_lock(command, directory):
    directory.mkdir()
    subprocess.run([*command, "race-seed", str(directory), str(directory.parent)], check=True, timeout=60)
    children = []
    try:
        for phase in ("race-first", "race-second"):
            children.append(subprocess.Popen([*command, phase, str(directory), str(directory.parent)]))
        deadline = time.monotonic() + 6
        while not (directory / "second-attempt").exists():
            if time.monotonic() >= deadline or any(child.poll() is not None for child in children):
                raise AssertionError("keystore writers did not reach the race barrier")
            time.sleep(0.01)
        deadline = time.monotonic() + 1
        while time.monotonic() < deadline:
            if (directory / "second-finished").exists():
                raise AssertionError("a second process published while the first held the store lock")
            time.sleep(0.01)
        (directory / "release-first").touch()
        for child in children:
            if child.wait(timeout=15) != 0:
                raise AssertionError("concurrent AndroidKeyStore writer failed")
    finally:
        for child in children:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=15)
    subprocess.run([*command, "race-check", str(directory), str(directory.parent)], check=True, timeout=60)


def build_crypto_library(java_home, work, cxx="cl"):
    library = work / "libgesher_account_crypto.so"
    if os.name == "nt":
        native = [cxx, "/nologo", "/LD", "/W4", "/WX", "/TC",
                    "/I" + str(java_home / "include"),
                    "/I" + str(java_home / "include/win32"),
                    str(ROOT / "tests/native/keystore_crypto_jni_test.c"),
                    "/Fe:" + str(library), "/link", "crypt32.lib"]
    else:
        print("Isolated Linux serialization fixture; no Windows DPAPI evidence", flush=True)
        native = ["cc", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                  "-I" + str(java_home / "include"),
                  "-I" + str(java_home / "include/linux"),
                  str(ROOT / "tests/native/keystore_crypto_linux_fixture.c"), "-o", str(library)]
    subprocess.run(native, cwd=work, check=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--java-home", type=Path, required=True)
    parser.add_argument("--framework-classes", type=Path, required=True,
                        help="Exact framework compiler classes, as a directory or ZIP/JAR archive")
    parser.add_argument("--core-classes", type=Path, required=True,
                        help="Exact core compiler classes, as a directory or ZIP/JAR archive")
    parser.add_argument("--cxx", default="cl", help="MSVC compiler in a configured developer shell")
    args = parser.parse_args()

    java_bin = args.java_home / "bin"
    with tempfile.TemporaryDirectory(prefix="gesher-software-keystore-") as name:
        work = Path(name)
        classes = work / "classes"
        # The production provider resolves its companion from the runtime boot jar.
        # Build the actual native entry point, changing only JNI's host ABI.
        build_crypto_library(args.java_home, work, args.cxx)
        android = os.pathsep.join(map(str, (args.framework_classes, args.core_classes)))
        sources = [
            *sorted((ROOT / "app/java/com/gesher/app").glob("AndroidKeyStore*.java")),
            *FIXTURE.rglob("*.java"),
        ]
        subprocess.run(
            [str(java_bin / "javac"), "-encoding", "UTF-8", "-cp", android, "-d", str(classes),
             *map(str, sources)], check=True, timeout=60
        )
        command = [str(java_bin / "java"), "-cp", os.pathsep.join((str(classes), android)),
                   "com.gesher.tests.AndroidKeyStoreContracts"]
        for phase in ("seed", "reject-unarchived", "seed-scrubbed-fixture", "missing-native",
                      "failed-persistence", "migrate", "reload", "recursive", "tamper"):
            subprocess.run(
                [*command, phase, str(work), str(work)], check=True, timeout=60
            )
        check_process_lock(command, work / "second-process")


if __name__ == "__main__":
    main()
