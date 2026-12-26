#!/usr/bin/env python3
"""Build and run the abstract AF_UNIX connect-policy table (#733, PR #862).

The test includes the unchanged production header compat/binder/android_connect_policy.h
and checks every row of DESIGN.md's connect matrix against Android's two rules
(sepolicy domain.te self connectto and the mls connectto constraint, with
seapp_contexts domains and levels). The same source is built on Windows by
ci.yml windows-host-contracts with cl /std:c++17 /W4 /WX.

Host execution checks the decision table only; it does not exercise a broker.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST = ROOT / "tests/native/android_connect_policy_test.cc"


def compiler() -> str:
    for name in (os.environ.get("CXX"), "c++", "g++", "clang++"):
        if name and shutil.which(name):
            return name
    raise SystemExit("no C++ compiler found")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true", help="build with ASan and UBSan")
    args = parser.parse_args()
    flags = ["-std=c++17", "-Wall", "-Wextra", "-Wpedantic", "-Wconversion", "-Werror", "-O1"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    with tempfile.TemporaryDirectory() as folder:
        binary = Path(folder) / "android_connect_policy_test"
        build = subprocess.run([compiler(), *flags, str(TEST), "-o", str(binary)],
                               capture_output=True, text=True)
        if build.returncode != 0:
            sys.stdout.write(build.stdout + build.stderr)
            print("FAIL  android connect policy: build failed")
            return 1
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        sys.stdout.write(result.stdout + result.stderr)
        return result.returncode


if __name__ == "__main__":
    sys.exit(main())
