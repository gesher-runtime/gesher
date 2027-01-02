#!/usr/bin/env python3
# Copyright (C) 2027 The Gesher Authors
# SPDX-License-Identifier: Apache-2.0
"""The protected runtime Setup's failure path, read from its Pascal source.

Inno Setup runs this code only inside Setup, so these checks hold its fixed
Windows layouts, text offsets and the one recovery branch to what they must
be. test_shared_runtime_package.py compiles the same script with ISCC.
"""
import ctypes
import re
import unittest
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[2] / "tools" / "package"
BROKER = (PACKAGE / "gesher-usb-broker.iss").read_text(encoding="utf-8")
SETUP = (PACKAGE / "gesher.iss").read_text(encoding="utf-8")


def function(source, name):
    match = re.search(r"^(?:function|procedure) " + re.escape(name) + r"\b.*?^end;$", source, re.M | re.S)
    if not match:
        raise AssertionError(name + " is missing")
    return match.group(0)


def record(source, name):
    match = re.search(r"^  " + re.escape(name) + r" = record(.*?)^  end;", source, re.M | re.S)
    if not match:
        raise AssertionError(name + " is missing")
    size = 0
    body = " ".join(line.split("//")[0] for line in match.group(1).splitlines())
    for line in body.split(";"):
        line = " ".join(line.split())
        if not line:
            continue
        names, kind = line.rsplit(":", 1)
        count = len([n for n in names.split(",") if n.strip()])
        kind = kind.strip()
        array = re.fullmatch(r"array\[0\.\.(\d+)\] of Char", kind)
        if array:
            size += count * 2 * (int(array.group(1)) + 1)
        elif kind in ("Cardinal", "Integer"):
            size += count * 4
        else:
            raise AssertionError("unexpected field type " + kind)
    return size


class ProcessEntry32W(ctypes.Structure):  # tlhelp32.h in a 32-bit process.
    _fields_ = [(name, ctypes.c_uint32) for name in (
        "dwSize", "cntUsage", "th32ProcessID", "th32DefaultHeapID", "th32ModuleID",
        "cntThreads", "th32ParentProcessID", "pcPriClassBase", "dwFlags")] + [
        ("szExeFile", ctypes.c_uint16 * 260)]


class ServiceStatusProcess(ctypes.Structure):  # winsvc.h
    _fields_ = [(name, ctypes.c_uint32) for name in (
        "dwServiceType", "dwCurrentState", "dwControlsAccepted", "dwWin32ExitCode",
        "dwServiceSpecificExitCode", "dwCheckPoint", "dwWaitHint", "dwProcessId", "dwServiceFlags")]


class BrokerSetupTest(unittest.TestCase):
    def test_native_records_match_windows_layouts(self):
        entry = ctypes.sizeof(ProcessEntry32W)
        status = ctypes.sizeof(ServiceStatusProcess)
        self.assertEqual(record(BROKER, "TNativeProcessEntry"), entry)
        self.assertEqual(record(BROKER, "TNativeServiceStatusProcess"), status)
        self.assertEqual(record(BROKER, "TNativeServiceStatus"), 28)
        listed = function(BROKER, "ListedIdentity")
        self.assertIn("SizeOf(Entry) <> %d" % entry, listed)
        self.assertEqual(listed.count("Entry.Size := %d;" % entry), 2)
        retire = function(BROKER, "RetireStrandedIdentity")
        self.assertIn("SizeOf(Status) <> %d" % status, retire)
        self.assertEqual(len(re.findall(r"QueryServiceStatusEx\(Service, 0, Status, (\d+), Needed\)", retire)), 3)
        self.assertEqual(set(re.findall(r"QueryServiceStatusEx\(Service, 0, Status, (\d+), Needed\)", retire)),
                         {str(status)})

    def test_windows_error_is_read_after_its_label(self):
        run = function(BROKER, "RunAuthority")
        label = "(Windows error "
        self.assertIn("Pos('%s', Line)" % label, run)
        self.assertIn("Copy(Line, At + %d, 12)" % len(label), run)
        # The authority's own words, which the script reads.
        service = (PACKAGE.parents[1] / "compat" / "usb_storage" / "usb_authority_service.cc").read_text(encoding="utf-8")
        self.assertIn('"Gesher USB authority installer failed (Windows error %lu).\\n"', service)

    def test_only_an_unassigned_privilege_starts_the_recovery(self):
        prepare = function(BROKER, "PrepareToInstall")
        self.assertEqual(prepare.count("RetireStrandedIdentity()"), 1)
        branch = prepare[prepare.index("if WindowsError = 1300 then"):prepare.index("if Retired <> 0 then")]
        self.assertIn("RetireStrandedIdentity()", branch)
        self.assertEqual(branch.count("RunAuthority(Previous, 'uninstall-service', Path, Code, WindowsError)"), 1)
        self.assertIn("No runtime files were replaced.", prepare)
        self.assertIn("', Windows error ' + IntToStr(WindowsError)", prepare)
        retire = function(BROKER, "RetireStrandedIdentity")
        # Only after the previous authority removed its own service.
        self.assertLess(retire.index("ServiceAbsent(Manager, 'GesherUsbAuthority')"),
                        retire.index("ControlService(Service, 1, Stopping)"))
        # The process is observed before STOP and must be unlisted before success.
        self.assertLess(retire.index("ListedIdentity(Pid, Parent, Found)"),
                        retire.index("ControlService(Service, 1, Stopping)"))
        self.assertRegex(retire, r"if \(Result = 0\) and not Found then\s+begin\s+Log\('Stranded identity service: process")

    def test_every_authority_verb_logs_its_output(self):
        self.assertNotIn("Exec(Previous,", BROKER)
        self.assertIn("RunAuthority(Exe, Verb, Dir, Code, WindowsError)", function(BROKER, "RunBroker"))


class OrdinarySetupTest(unittest.TestCase):
    def test_the_childs_reason_is_shown(self):
        prepare = function(SETUP, "PrepareToInstall")
        label = "PrepareToInstall failed: "
        self.assertIn("Pos('%s', RuntimeLines[I])" % label, prepare)
        self.assertIn("Copy(RuntimeLines[I], At + %d, Length(RuntimeLines[I]))" % len(label), prepare)
        self.assertRegex(prepare, r"if RuntimeReason <> '' then\s+Result := 'The protected Android runtime was not installed")
        # The generic text remains only for a failure without a reason.
        self.assertIn("retry after completing Windows consent.", prepare)

    def test_no_stale_reason_is_shown(self):
        prepare = function(SETUP, "PrepareToInstall")
        # The child's log is removed before it runs: a log from an earlier try
        # cannot supply this try's reason.
        self.assertLess(prepare.index("RuntimeLog := ExpandConstant("), prepare.index("DeleteFile(RuntimeLog);"))
        self.assertLess(prepare.index("DeleteFile(RuntimeLog);"), prepare.index("ShellExec('runas', RuntimeSetup,"))


if __name__ == "__main__":
    unittest.main()
