#!/usr/bin/env python3
"""Run the production AndroidLaunchPolicy contracts on a host JVM (#733, PR #862).

AndroidLaunchPolicy is compiled unchanged apart from its package and imports,
against a stand-in ApkPackage that exposes only the UID, verified system-addon
status and the parsed manifest's target SDK. The contracts check the
seapp_contexts inputs the package manager sends with an app's enrollment:
the shared-UID minimum target SDK and privileged flag
(SharedUserSetting.fixSeInfoLocked), the GMS process-name selectors and the
wire form. Use --source-ref to run them against another revision.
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
SOURCE = "app/java/com/gesher/server/AndroidLaunchPolicy.java"
HARNESS = "tests/binder/AndroidLaunchPolicyContracts.java.in"


def read(relative: str, ref: str | None) -> str:
    if ref:
        return subprocess.check_output(["git", "show", f"{ref}:{relative}"], cwd=ROOT, text=True)
    return (ROOT / relative).read_text(encoding="utf-8")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-ref")
    parser.add_argument("--java-home", default=os.environ.get("JAVA_HOME"))
    args = parser.parse_args()
    source = read(SOURCE, args.source_ref)
    print(Path(SOURCE).name, "SHA256", hashlib.sha256(source.encode()).hexdigest(), flush=True)
    # The harness imports java.util once and declares the ApkPackage stand-in.
    source = re.sub(r"^package .*;\n|^import .*;\n", "", source, flags=re.MULTILINE)
    if "final class AndroidLaunchPolicy" not in source:
        raise SystemExit(f"{SOURCE}: expected 'final class AndroidLaunchPolicy'")
    harness = (ROOT / HARNESS).read_text(encoding="utf-8").replace(
        "// PRODUCTION_POLICY", source.replace("final class AndroidLaunchPolicy",
                                               "static final class AndroidLaunchPolicy", 1))
    executable = lambda name: str(Path(args.java_home) / "bin" / name) if args.java_home else name
    with tempfile.TemporaryDirectory(prefix="gesher-launch-policy-") as temporary:
        work = Path(temporary)
        java = work / "AndroidLaunchPolicyContracts.java"
        java.write_text(harness, encoding="utf-8")
        subprocess.run([executable("javac"), "-Xlint:all", "-Werror", "-d", str(work), str(java)],
                       check=True, timeout=60)
        subprocess.run([executable("java"), "-cp", str(work), "AndroidLaunchPolicyContracts"],
                       check=True, timeout=30)


if __name__ == "__main__":
    main()
