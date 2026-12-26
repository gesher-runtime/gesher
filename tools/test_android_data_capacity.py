#!/usr/bin/env python3
"""Exercise binderd's Android data capacity query and reply (#844).

The production functions are inserted verbatim from compat/binder/binderd.cc.
Windows file/volume APIs, broker admission, pipe I/O and the private
diagnostic log are observed boundaries; this is not a Windows or
AppContainer run. The guest's fallback to its own data directory is covered
by tools/test_statvfs_contracts.py.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
CASES = ("capacity", "reply")


def section(source: str, first: str, following: str) -> str:
    if source.count(first) != 1 or source.count(following) != 1:
        raise ValueError("production section boundaries changed: " + first)
    start = source.index(first)
    return source[start:source.index(following, start)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT / "compat/binder/binderd.cc")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--case", action="append", choices=CASES)
    args = parser.parse_args()
    source = args.source.read_text(encoding="utf-8")
    wire_header = ROOT / "compat/posix/include/gesher/rooted_storage_wire.h"
    replacements = {
        "@ROOTED_STORAGE_WIRE@": re.sub(r"^#pragma once$\n", "", wire_header.read_text(encoding="utf-8"), flags=re.M),
        "@CAPACITY_IMPLEMENTATION@": section(
            source, "// The volume capacity of the profile's Android data directory",
            "// Directory and media deliveries are independent"),
    }
    template = (ROOT / "tests/native/android_data_capacity_host_test.cc.in").read_text(encoding="utf-8")
    for marker, value in replacements.items():
        if template.count(marker) != 1:
            raise ValueError("missing or ambiguous template marker: " + marker)
        template = template.replace(marker, value)
        print(marker.strip("@") + " SHA256 " + hashlib.sha256(value.encode()).hexdigest(), flush=True)
    failed = []
    with tempfile.TemporaryDirectory(prefix="gesher-android-data-capacity-") as temporary:
        folder = Path(temporary)
        generated = folder / "android_data_capacity_host_test.cc"
        executable = folder / "android_data_capacity_host_test"
        generated.write_text(template, encoding="utf-8")
        command = shlex.split(args.cxx) + [
            "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fno-exceptions",
            str(generated), "-o", str(executable),
        ]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(command, check=True, timeout=120)
        env = os.environ.copy()
        if args.sanitize:
            env["UBSAN_OPTIONS"] = "halt_on_error=1:" + env.get("UBSAN_OPTIONS", "")
        for case in args.case or CASES:
            result = subprocess.run([str(executable), case], text=True, env=env, cwd=folder,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
            print(result.stdout, end="", flush=True)
            if result.returncode:
                failed.append(case)
                print(f"FAIL {case}: exit={result.returncode}\n{result.stderr[:12000]}", flush=True)
            else:
                print("PASS " + case, flush=True)
    return int(bool(failed))


if __name__ == "__main__":
    raise SystemExit(main())
