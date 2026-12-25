#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0
"""Compile and run the production LocationFixBackoff with tests/location/LocationFixBackoffHost.

LocationManagerService's poll asks Windows only when the backoff allows (issue #964): after
three identical failures in a row, every 2, 4, 8, 16 and at most 30 s. Needs only a JDK.
--source-ref compiles the backoff of an older revision as a negative control: before the
backoff there is no such class, and the run fails.
"""
from __future__ import annotations
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RELATIVE = "app/java/com/gesher/server/LocationFixBackoff.java"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--java-home", type=Path, default=os.environ.get("JAVA_HOME"))
    parser.add_argument("--source-ref", help="Use an older revision's backoff as a negative control")
    args = parser.parse_args()
    javac = str(args.java_home / "bin/javac") if args.java_home else shutil.which("javac")
    java = str(args.java_home / "bin/java") if args.java_home else shutil.which("java")
    if not javac or not java:
        parser.error("a JDK is required (--java-home or javac on PATH)")
    with tempfile.TemporaryDirectory(prefix="gesher-location-backoff-") as temporary:
        work = Path(temporary)
        source = ROOT / RELATIVE
        if args.source_ref:
            shown = subprocess.run(["git", "show", args.source_ref + ":" + RELATIVE], cwd=ROOT,
                                   capture_output=True)
            if shown.returncode != 0:
                print(f"{args.source_ref} has no {RELATIVE}: no backoff", file=sys.stderr)
                return 1
            source = work / "LocationFixBackoff.java"
            source.write_bytes(shown.stdout)
        classes = work / "classes"
        classes.mkdir()
        subprocess.run([javac, "-encoding", "UTF-8", "-d", str(classes), str(source),
                        str(ROOT / "tests/location/LocationFixBackoffHost.java")], check=True)
        return subprocess.run([java, "-XX:-UsePerfData", "-cp", str(classes),
                               "com.gesher.server.LocationFixBackoffHost"], timeout=60).returncode


if __name__ == "__main__":
    sys.exit(main())
