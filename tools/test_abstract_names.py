#!/usr/bin/env python3
"""Build and run the broker's abstract AF_UNIX name registry test (#733, PR #862).

The test includes the unchanged production header compat/binder/abstract_names.h:
one namespace per Gesher environment, bind collisions for every caller
(EADDRINUSE), ECONNREFUSED for a name with no listener, EACCES from Android's
connect policy, and release of a name; the protected broker's resolution of a
name held as a native socket (ResolveNative: no listener and a released last
reference before the policy) and which namespace a process's name goes to
(Route: never a second one in an environment); and where the protected broker's
transports live (abstract_transport.h: the environment's abstract-<hash>
directory in the protected parent, whose transports fit sun_path where the data
root's tmp\\server would not, and whose name IsDirectoryName tells apart from
the desktop users' <SID> directories), and how the protected session prepares it
(PrepareDirectory: a directory it cannot use is removed and made again, or
binderd starts without one; startup goes on). The same source is built on Windows by
ci.yml windows-host-contracts with cl /std:c++17 /W4 /WX.

Host execution checks the registry only; the broker's sockets, its capability
collector and Winsock run on Windows (CI and HUMAN_TEST.md).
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
TEST = ROOT / "tests/native/abstract_names_test.cc"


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
        binary = Path(folder) / "abstract_names_test"
        build = subprocess.run([compiler(), *flags, str(TEST), "-o", str(binary)],
                               capture_output=True, text=True)
        if build.returncode != 0:
            sys.stdout.write(build.stdout + build.stderr)
            print("FAIL  abstract names: build failed")
            return 1
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        sys.stdout.write(result.stdout + result.stderr)
        return result.returncode


if __name__ == "__main__":
    sys.exit(main())
