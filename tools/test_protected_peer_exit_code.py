#!/usr/bin/env python3
"""A protected command keeps its own exit code (issue #1011).

On the installed device every command an app ran (getprop, mount, which, sh)
ended with status 109 (ERROR_BROKEN_PIPE) instead of its own: the guest runtime
closes its authority pipe from its static teardown while exit() runs, and the
authority then terminated the still-exiting process with the transport status,
which the parent's waitpid and Java's Process.exitValue() read back.

Compiles the production Session::EndServe and Session::TerminateTree
(compat/usb_storage/protected_runtime_session.cc), the production
StopRetainedProcess (compat/usb_storage/authority_launch.cc) and the real
protected_app_failure.h with the host C++ compiler against a fake process model
with a virtual clock: a process that closed its pipe and exits on its own keeps
its exit code (0 and 1), a process that stays alive is still terminated after
the bounded grace, a stop ends the grace at once, other transport failures and
the system server are terminated as before, and a marked app still waits. Nothing
here runs Windows or a protected device.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from test_install_metadata_comparison import method  # noqa: E402

SESSION = "compat/usb_storage/protected_runtime_session.cc"
LAUNCH = "compat/usb_storage/authority_launch.cc"

FIXTURE = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "protected_app_failure.h"
namespace app_failure = gesher::usb_storage::app_failure;
using DWORD = unsigned long;
using BOOL = int;
constexpr BOOL FALSE = 0;
using HANDLE = void*;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_INVALID_DATA = 13, ERROR_GEN_FAILURE = 31, ERROR_BROKEN_PIPE = 109,
    ERROR_NO_DATA = 232, ERROR_OPERATION_ABORTED = 995, ERROR_TIMEOUT = 1460;
constexpr DWORD WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 258, WAIT_FAILED = 0xFFFFFFFF, INFINITE = 0xFFFFFFFF;
constexpr DWORD kNever = 0xFFFFFFFF;

// A Windows object on a virtual clock: an event, or a process that ends on its
// own at `exits_at` with `own_code` unless it is terminated first.
struct Object {
  bool process = false;
  bool signaled = false;
  DWORD exits_at = kNever;
  DWORD own_code = 0;
  DWORD code = 259;  // STILL_ACTIVE
  bool terminated = false;
};
DWORD g_now = 0;
Object* As(HANDLE handle) { return static_cast<Object*>(handle); }
void Settle(Object* object) {
  if (object->process && !object->signaled && object->exits_at != kNever && object->exits_at <= g_now) {
    object->signaled = true; object->code = object->own_code;
  }
}
DWORD WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout) {
  if (all) std::abort();
  // Each object becomes signaled at its own time; the earliest within the timeout wins.
  DWORD best = kNever, index = 0;
  for (DWORD i = 0; i < count; ++i) {
    Object* object = As(handles[i]);
    Settle(object);
    const DWORD at = object->signaled ? g_now : object->process ? object->exits_at : kNever;
    if (at < best) { best = at; index = i; }
  }
  if (best == kNever || (timeout != INFINITE && best > g_now + timeout)) {
    if (timeout == INFINITE) std::abort();
    g_now += timeout;
    return WAIT_TIMEOUT;
  }
  g_now = best;
  Settle(As(handles[index]));
  return WAIT_OBJECT_0 + index;
}
DWORD WaitForSingleObject(HANDLE handle, DWORD timeout) { return WaitForMultipleObjects(1, &handle, 0, timeout); }
BOOL TerminateProcess(HANDLE handle, DWORD code) {
  Object* object = As(handle);
  Settle(object);
  if (object->signaled) return 0;
  // An exiting process that has not been signaled yet is still terminated
  // with the caller's code: the race behind 109.
  object->signaled = true; object->code = code; object->terminated = true;
  return 1;
}
DWORD GetLastError() { return 5; }
BOOL SetEvent(HANDLE handle) { As(handle)->signaled = true; return 1; }
std::vector<std::string> g_records;
void RecordStartup(const std::wstring&, const char* phase, DWORD status) {
  g_records.push_back(std::string(phase) + "=" + std::to_string(status));
}

@STOP@

struct Launch {
  Object object{};
  HANDLE process() { return &object; }
};
struct Handle {
  bool open = true;
  void reset() { open = false; }
};
struct BlockSession {
  int revokes = 0;
  DWORD Revoke() { ++revokes; return ERROR_SUCCESS; }
};
struct Entry {
  std::unique_ptr<Launch> launch = std::make_unique<Launch>();
  uint64_t registration = 0;
  uint64_t parent = 0;
  bool system_server = false;
  bool fork_child = false;
  bool webview_failure = false;
  std::atomic<bool> finished{false};
  std::array<Handle, 3> standard;
  std::shared_ptr<BlockSession> block;
};
struct Registration {
  std::vector<uint64_t> revoked;
  void Revoke(uint64_t registration) { revoked.push_back(registration); }
};

struct Session {
  std::mutex mutex_;
  Object stop_object{};
  HANDLE stop_ = &stop_object;
  std::wstring root_ = L"C:\\device";
  std::map<uint64_t, std::unique_ptr<Entry>> processes_;
  std::unique_ptr<Registration> registration_ = std::make_unique<Registration>();
  Entry& Add(uint64_t registration, uint64_t parent = 0) {
    auto entry = std::make_unique<Entry>();
    entry->registration = registration; entry->parent = parent;
    Entry& created = *entry;
    processes_[registration] = std::move(entry);
    return created;
  }
  void EndServe(Entry& entry, DWORD status);
  DWORD TerminateTree(Entry& entry, DWORD code);
};

@END@

@TERMINATE@

int failures = 0;
void Check(bool condition, const char* label) {
  if (!condition) { std::fprintf(stderr, "FAIL %s\n", label); ++failures; }
}
// A command whose runtime closed its pipe (`status`) and that ends with
// `own_code` `exits_in` virtual milliseconds later, unless terminated first.
struct Run {
  Session session;
  Entry* entry;
  explicit Run(DWORD own_code, DWORD exits_in, DWORD status, bool system_server = false) {
    g_now = 0; g_records.clear();
    entry = &session.Add(7);
    entry->system_server = system_server;
    entry->launch->object.process = true;
    entry->launch->object.own_code = own_code;
    entry->launch->object.exits_at = exits_in;
    this->status = status;
  }
  DWORD status;
  void End() { session.EndServe(*entry, status); }
  const Object& process() const { return entry->launch->object; }
};

int main() {
  const DWORD grace = app_failure::kExitGraceMilliseconds;
  {
    // `which su` with no match: exit 1, its pipe closed while exiting.
    Run run(1, 3, ERROR_BROKEN_PIPE); run.End();
    Check(run.process().code == 1 && !run.process().terminated, "exit 1 after a broken pipe reaches the parent as 1");
    Check(g_now == 3, "the authority waits only until the command ends");
    Check(run.entry->finished.load() && !run.entry->standard[0].open, "the command's record is finished and its pipes released");
    Check(run.session.registration_->revoked == std::vector<uint64_t>{7}, "its registration is still revoked");
    Check(g_records.empty() && !run.session.stop_object.signaled, "an ordinary end records nothing and stops nothing");
  }
  {
    Run run(0, 1, ERROR_BROKEN_PIPE); run.End();
    Check(run.process().code == 0 && !run.process().terminated, "exit 0 after a broken pipe reaches the parent as 0");
  }
  {
    Run run(1, 2, ERROR_NO_DATA); run.End();
    Check(run.process().code == 1 && !run.process().terminated, "exit 1 after a closing pipe (ERROR_NO_DATA) reaches the parent as 1");
  }
  {
    // A command that already ended before its pipe status was read.
    Run run(1, 0, ERROR_OPERATION_ABORTED); run.End();
    Check(run.process().code == 1 && !run.process().terminated && g_now == 0, "an ended command keeps its code at once");
  }
  {
    // It closed its pipe but stays alive: still terminated, after the grace.
    Run run(0, kNever, ERROR_BROKEN_PIPE); run.End();
    Check(run.process().terminated && run.process().code == ERROR_BROKEN_PIPE, "a live process without its pipe is terminated");
    Check(g_now >= grace && g_now <= grace + 5000, "only after the bounded grace");
  }
  {
    // It would end after the grace: terminated at the grace's end.
    Run run(1, grace + 1000, ERROR_BROKEN_PIPE); run.End();
    Check(run.process().terminated && run.process().code == ERROR_BROKEN_PIPE, "a slower process is terminated after the grace");
  }
  {
    // A stop that is already requested wins: no grace.
    Run run(1, 50, ERROR_BROKEN_PIPE); run.session.stop_object.signaled = true; run.End();
    Check(run.process().terminated && run.process().code == ERROR_BROKEN_PIPE && g_now == 0, "a requested stop ends it at once");
  }
  {
    // Any other transport failure terminates at once, as before.
    for (DWORD status : {ERROR_INVALID_DATA, ERROR_TIMEOUT, ERROR_GEN_FAILURE}) {
      Run run(1, 50, status); run.End();
      Check(run.process().terminated && run.process().code == status && g_now == 0, "another failure terminates at once");
    }
  }
  {
    // The system server's end stops the device at once, as before.
    Run run(0, 50, ERROR_BROKEN_PIPE, true); run.End();
    Check(run.process().terminated && g_now == 0 && run.session.stop_object.signaled, "the system server is stopped at once");
  }
  {
    // A marked app still waits whatever ended its connection (unchanged).
    Run run(1, 40, ERROR_INVALID_DATA); run.entry->webview_failure = true; run.End();
    Check(run.process().code == 1 && !run.process().terminated && g_now == 40, "a marked app keeps its exit code");
  }
  {
    // A command's own live child is still terminated with the transport status.
    Run run(1, 3, ERROR_BROKEN_PIPE);
    Entry& child = run.session.Add(8, 7);
    child.launch->object.process = true;
    run.End();
    Check(run.process().code == 1, "the parent keeps its code");
    Check(child.launch->object.terminated && child.launch->object.code == ERROR_BROKEN_PIPE, "its live child is still terminated");
  }
  if (failures) return 1;
  std::puts("PASS protected peer exit code");
  return 0;
}
'''


def contracts(session: str) -> None:
    serve = method(session, "void Session::Serve(Entry& entry) {")
    # Every end of the connection loop goes through EndServe with its status.
    if not serve.rstrip().endswith("EndServe(entry, status);\n}") or serve.count("EndServe(") != 1:
        raise AssertionError("Serve must end by calling EndServe(entry, status)")
    if "TerminateTree(" in serve:
        raise AssertionError("Serve terminates its peer outside EndServe")


def native_test(cxx: str, session: str, launch: str, work: Path) -> None:
    fixture = (FIXTURE
               .replace("@STOP@", method(launch, "DWORD StopRetainedProcess(HANDLE process, DWORD exit_code, "
                                                 "DWORD timeout_milliseconds) {"))
               .replace("@END@", method(session, "void Session::EndServe(Entry& entry, DWORD status) {"))
               .replace("@TERMINATE@", method(session, "DWORD Session::TerminateTree(Entry& entry, DWORD code) {")))
    path = work / "protected_peer_exit_code.cc"
    path.write_text(fixture, encoding="utf-8")
    binary = work / "protected_peer_exit_code"
    subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-I", str(ROOT / "compat/usb_storage"), str(path), "-o", str(binary)], check=True, timeout=120)
    subprocess.run([str(binary)], check=True, timeout=15)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    session = (ROOT / SESSION).read_text(encoding="utf-8")
    launch = (ROOT / LAUNCH).read_text(encoding="utf-8")
    contracts(session)
    with tempfile.TemporaryDirectory(prefix="gesher-peer-exit-code-") as temporary:
        native_test(args.cxx, session, launch, Path(temporary))


if __name__ == "__main__":
    main()
