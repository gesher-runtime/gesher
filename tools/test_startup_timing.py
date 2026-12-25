#!/usr/bin/env python3
"""Startup timing diagnostics for a protected device (issue #964).

Runs the production StartupTiming lines on the host JVM, compiles the production
SlowRestoreRecord (protected_runtime_session.cc) with the host C++ compiler, and
checks that the system server and the protected authority log them around the
phases they measure. tests/windows/shell/ControlPanelLogsChecks.ps1 runs both kinds of
line through the real filtered diagnostics export. Nothing here runs Windows or a
protected device.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from test_install_metadata_comparison import method  # noqa: E402

SESSION = "compat/usb_storage/protected_runtime_session.cc"
SERVER = "app/java/com/gesher/server/SystemServer.java"

NATIVE_FIXTURE = r'''
#include <cstdio>
#include <cstdlib>
#include <string>
using ULONGLONG = unsigned long long;
namespace {
@PACKAGE_NAME@
@TIMING@;
constexpr ULONGLONG kSlowRestoreMs = 250;
@RECORD@
void Check(bool ok, const char* what) { if (!ok) { std::fprintf(stderr, "FAIL %s\n", what); std::exit(1); } }
}
int main() {
  RestoreTiming timing;
  Check(SlowRestoreRecord(L"com.waze", 249, timing).empty(), "below the threshold is quiet");
  timing.refresh_ms = 812; timing.grants_ms = 12340; timing.revoked_entries = 5321; timing.data_mode = "private";
  Check(SlowRestoreRecord(L"com.waze", 13950, timing) ==
        "protected authority: install-restore com.waze total_ms=13950 refresh_ms=812 grants_ms=12340 "
        "revoked_entries=5321 data_mode=private\r\n", "slow restore record");
  Check(SlowRestoreRecord(L"bad\\path", 13950, timing).empty(), "only a valid package name is written");
  Check(SlowRestoreRecord(L"com.example.\u05d0", 13950, timing).empty(), "never a non-ASCII name");
  RestoreTiming plain;
  Check(SlowRestoreRecord(L"com.example", 300, plain) ==
        "protected authority: install-restore com.example total_ms=300 refresh_ms=0 grants_ms=0 "
        "revoked_entries=0 data_mode=none\r\n", "restore without data identities");
  std::puts("PASS SlowRestoreRecord");
  return 0;
}
'''

# The shape filtered diagnostics keeps: no path separator, "name" label or run of
# 16 base64 characters (tools/package/gesher-diagnostics-filter.ps1).
ENCODED_RUN = re.compile(r"[A-Za-z0-9+/_-]{16,}")


def native_test(cxx: str, work: Path) -> None:
    source = (ROOT / SESSION).read_text(encoding="utf-8")
    fixture = (NATIVE_FIXTURE
               .replace("@PACKAGE_NAME@", method(source, "bool PackageName("))
               .replace("@TIMING@", method(source, "struct RestoreTiming {"))
               .replace("@RECORD@", method(source, "std::string SlowRestoreRecord(")))
    path = work / "slow_restore.cc"
    path.write_text(fixture, encoding="utf-8")
    binary = work / "slow_restore"
    subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", str(path), "-o", str(binary)],
                   check=True, timeout=120)
    subprocess.run([str(binary)], check=True, timeout=15)
    record = "protected authority: install-restore com.ideomobile.hapoalim total_ms=13950 refresh_ms=812 " \
             "grants_ms=12340 revoked_entries=5321 data_mode=private"
    if "/" in record or "\\" in record or ENCODED_RUN.search(record):
        raise AssertionError("record shape would be filtered: " + record)


def java_test(java_home: Path | None, work: Path) -> None:
    javac = str(java_home / "bin/javac") if java_home else "javac"
    java = str(java_home / "bin/java") if java_home else "java"
    classes = work / "classes"
    classes.mkdir()
    subprocess.run([javac, "--release", "11", "-encoding", "UTF-8", "-d", str(classes),
                    str(ROOT / "app/java/com/gesher/server/StartupTiming.java"),
                    str(ROOT / "tests/logging/StartupTimingHost.java")], check=True, timeout=120)
    subprocess.run([java, "-cp", str(classes), "com.gesher.server.StartupTimingHost"], check=True, timeout=30)


def contracts() -> None:
    server = (ROOT / SERVER).read_text(encoding="utf-8")
    ordered = [
        'long recoverStart = SystemClock.uptimeMillis();',
        'PrivateDataActions.recover(created.pm);',
        'log(StartupTiming.phase("data-recovery", SystemClock.uptimeMillis() - recoverStart));',
        'long restoreStart = SystemClock.uptimeMillis();',
        'boolean changed = Zygote.changeProtectedInstallation(pkg, false);',
        'StartupTiming.slowInstallation(pkg.packageName,',
        'throw new IOException("Cannot recover private installation: " + pkg.packageName);',
        'log(StartupTiming.restoreTotal(SystemClock.uptimeMillis() - restoreStart, restored, slow));',
        'long storageStart = SystemClock.uptimeMillis();',
        'ExternalStorageAccess.syncAll(created.pm);',
        'log(StartupTiming.phase("storage-sync", SystemClock.uptimeMillis() - storageStart));',
    ]
    position = 0
    for needle in ordered:
        found = server.find(needle, position)
        if found < 0:
            raise AssertionError("SystemServer startup timing moved or missing: " + needle)
        position = found + len(needle)
    session = (ROOT / SESSION).read_text(encoding="utf-8")
    change = method(session, "DWORD Session::ChangeInstallation(")
    for needle in ("const ULONGLONG began = GetTickCount64();",
                   "timing.refresh_ms = GetTickCount64() - refresh_began;",
                   "DesktopGrants(package, mode == PrivatePackageMode::kDesktop, &timing.revoked_entries);",
                   "timing.grants_ms = GetTickCount64() - grants_began;"):
        if needle not in change:
            raise AssertionError("authority restore timing moved or missing: " + needle)
    if change.count("NoteSlowRestore(root_ + L\"\\\\logs\", package, GetTickCount64() - began, timing);") != 2:
        raise AssertionError("both restore outcomes (restored, deferred) must note a slow restore")
    note = method(session, "void NoteSlowRestore(")
    for needle in ("OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT", "information.nNumberOfLinks != 1",
                   'L"\\\\system_server.log"'):
        if needle not in note:
            raise AssertionError("slow restore note must append only to the existing log: " + needle)
    grants = method(session, "DWORD Session::DesktopGrants(")
    if "container::RevokeTree(path, desktop, &visited)" not in grants:
        raise AssertionError("DesktopGrants must count the objects RevokeTree visits")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--java-home", type=Path)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    contracts()
    with tempfile.TemporaryDirectory(prefix="gesher-startup-timing-") as temporary:
        work = Path(temporary)
        java_test(args.java_home, work)
        native_test(args.cxx, work)
    print("PASS startup timing diagnostics")


if __name__ == "__main__":
    main()
