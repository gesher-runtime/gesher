#!/usr/bin/env python3
"""Standalone APK admission stages its verification copy under $ANDROID_DATA/system (#941).

The JVM check runs production Device.createSystemTempDirectory with java.io.tmpdir set to
the Windows text an inherited TMPDIR can carry, which the runtime's path model reads as
relative (Device's two process calls are stubbed). ApkPackage itself needs the Android
framework, so its use of that helper is checked in its source; --source-ref checks an earlier ApkPackage and must fail there.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
APK_PACKAGE = "app/java/com/gesher/server/ApkPackage.java"


def staging_source_problem(source: str) -> str | None:
    match = re.search(r"static ApkPackage parseStandaloneInput\(.*?\n    }\n", source, re.S)
    if match is None:
        return "parseStandaloneInput not found"
    body = match.group(0)
    if "Device.createSystemTempDirectory(" not in body:
        return "parseStandaloneInput does not stage under $ANDROID_DATA/system"
    if re.search(r"Files\.createTempDirectory\(\s*\"", body):
        return "parseStandaloneInput still stages under java.io.tmpdir"
    return None


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--java-home", required=True, type=Path)
    parser.add_argument("--source-ref", help="Check an earlier ApkPackage as a negative control")
    args = parser.parse_args()
    if args.source_ref:
        source = subprocess.run(["git", "show", args.source_ref + ":" + APK_PACKAGE], cwd=ROOT,
                                check=True, capture_output=True, text=True).stdout
    else:
        source = (ROOT / APK_PACKAGE).read_text(encoding="utf-8")
    problem = staging_source_problem(source)
    if problem:
        raise SystemExit("ApkPackage: " + problem)
    with tempfile.TemporaryDirectory(prefix="gesher-admission-staging-") as temporary:
        work = Path(temporary)
        classes = work / "classes"
        classes.mkdir()
        subprocess.run([str(args.java_home / "bin/javac"), "-J-XX:-UsePerfData",
                        "-J-Djava.io.tmpdir=" + str(work), "-encoding", "UTF-8", "-d", str(classes),
                        str(ROOT / "app/java/com/gesher/server/Device.java"),
                        # Device links against two process calls only; Zygote itself
                        # needs the Android framework.
                        str(ROOT / "tests/apk-admission/stubs/com/gesher/server/Zygote.java"),
                        str(ROOT / "tests/apk-admission/AdmissionStagingHost.java")], check=True)
        data = work / "data"
        data.mkdir()
        cwd = work / "cwd"
        cwd.mkdir()
        # On this host the Windows text is one relative name; make it resolvable, as the
        # reporter's runtime did, so the default's relative placement is observable.
        windows_temp = "C:\\Users\\runner\\AppData\\Local\\Temp"
        (cwd / windows_temp).mkdir()
        environment = dict(os.environ, ANDROID_DATA=str(data))
        subprocess.run([str(args.java_home / "bin/java"), "-XX:-UsePerfData",
                        "-Djava.io.tmpdir=" + windows_temp,
                        "-cp", str(classes), "AdmissionStagingHost"],
                       cwd=cwd, env=environment, check=True, timeout=60)


if __name__ == "__main__":
    main()
