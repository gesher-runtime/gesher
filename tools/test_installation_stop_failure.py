#!/usr/bin/env python3
"""A failed stop leaves no installation fence behind (issue #988).

Compiles the production Session::ChangeInstallation, Session::Isolation,
Session::Transition and Session::LiftFailedStopFence
(compat/usb_storage/protected_runtime_session.cc) with the host C++ compiler
against a fake authority: a fake binder registration, StopInstallation and data
transition. It checks that a stop-only fence (the system server's force stop
before an update, an uninstall or an isolation change) whose binder revocation
or stop fails, and an isolation preparation whose stop fails, lift the fence
they put up, so later launches are admitted and the change can be tried again,
while a fence that was already up, an uninstall's own revocation, a pending or
unreadable transition, a retired owner and a fence whose binder restore failed
stay fenced, and that the failure's record keeps its stage and names where the
lift stopped. Nothing here runs Windows or a protected device.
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

FIXTURE = r'''
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
using DWORD = unsigned long;
using ULONGLONG = unsigned long long;
using HANDLE = void*;
constexpr DWORD ERROR_SUCCESS = 0, ERROR_ACCESS_DENIED = 5, ERROR_INVALID_DATA = 13, ERROR_GEN_FAILURE = 31,
    ERROR_INVALID_PARAMETER = 87, ERROR_BUSY = 170;
ULONGLONG GetTickCount64() { return 1000; }
namespace wire {
enum class Operation { kStopInstallation, kRevokeInstallation, kRestoreInstallation, kRetireInstallation,
                       kPrepareIsolation, kCommitIsolation };
struct Request {
  Operation operation{};
  unsigned pid = 0, uid = 0, target_sdk = 0, flags = 0;
  unsigned long long start_time = 0, start_sequence = 0, lifetime_milliseconds = 0;
};
std::vector<std::u16string> g_payload;
struct Reader {
  explicit Reader(const std::vector<std::byte>&) {}
  bool Read(std::u16string* value) {
    if (g_payload.empty()) return false;
    *value = g_payload.front(); g_payload.erase(g_payload.begin()); return true;
  }
  bool empty() const { return g_payload.empty(); }
};
}  // namespace wire
std::wstring Wide(const std::u16string& value) { return std::wstring(value.begin(), value.end()); }
bool PackageName(const std::wstring& value) { return !value.empty() && value.find(L'.') != value.npos; }
bool ValidInstallationOwner(const std::wstring& value) { return value.size() == 36; }
enum class LifecycleLog { kStartup, kInstallation, kAbstractTransport };
struct ProtectedIdentityCleanup {};
struct StartupExits {};
std::vector<std::string> g_records;
// A record is "stage=status", followed by its launch_stage when it has one
// (where lifting a failed stop's fence stopped).
void RecordStartup(const std::wstring&, const char* stage, DWORD status,
                   const ProtectedIdentityCleanup& = {}, const char* launch_stage = "none", const StartupExits& = {},
                   std::string_view = {}, const char* = nullptr, LifecycleLog = LifecycleLog::kStartup,
                   const char* = nullptr) noexcept {
  std::string record = std::string(stage) + "=" + std::to_string(status);
  if (std::string_view(launch_stage) != "none") record += std::string(" ") + launch_stage;
  g_records.push_back(record);
}
struct RestoreTiming {
  ULONGLONG refresh_ms = 0, grants_ms = 0;
  unsigned revoked_entries = 0;
  const char* data_mode = "none";
};
void NoteSlowRestore(const std::wstring&, const std::wstring&, ULONGLONG, const RestoreTiming&) {}
std::wstring ProtectedRevocationPath(const std::wstring& directory, const std::wstring& owner,
                                     const std::wstring& package) {
  return directory + L"\\revoked." + owner + L"." + package;
}
std::set<std::wstring> g_markers;
DWORD ProtectedRevocationMarker(const std::wstring& path, bool create) {
  if (create) g_markers.insert(path); else g_markers.erase(path);
  return ERROR_SUCCESS;
}
enum class PrivatePackageMode { kPrivate, kDesktop, kPendingPrivate, kPendingDesktop };
struct PrivatePackageTransition {
  std::wstring data_root, package, owner, journal_directory;
  HANDLE private_token = nullptr, desktop_token = nullptr;
  void* system_server_sid = nullptr;
  bool to_desktop = false;
  std::function<DWORD()> stop_installation;
  const char** diagnostic_stage = nullptr;
};
// The fake data transition: its mode, and how a preparation fails.
PrivatePackageMode g_mode = PrivatePackageMode::kPrivate;
DWORD g_open_failure = ERROR_SUCCESS;  // before the preparation's stop (isolation.transaction-open)
DWORD g_query_failure = ERROR_SUCCESS; // only reading the data mode fails
bool g_pending_then_fail = false;      // fails after marking the data pending
DWORD QueryPrivatePackageTransition(const PrivatePackageTransition&, PrivatePackageMode* mode) {
  if (g_open_failure) return g_open_failure;
  if (g_query_failure) return g_query_failure;
  *mode = g_mode; return ERROR_SUCCESS;
}
DWORD PreparePrivatePackageTransition(const PrivatePackageTransition& spec) {
  if (spec.diagnostic_stage) *spec.diagnostic_stage = "isolation.transaction-open";
  if (g_open_failure) return g_open_failure;
  if (spec.diagnostic_stage) *spec.diagnostic_stage = "isolation.stop-installation";
  const DWORD stopped = spec.stop_installation();
  if (stopped != ERROR_SUCCESS) return stopped;
  if (g_pending_then_fail) {
    g_mode = spec.to_desktop ? PrivatePackageMode::kPendingDesktop : PrivatePackageMode::kPendingPrivate;
    return ERROR_GEN_FAILURE;
  }
  g_mode = spec.to_desktop ? PrivatePackageMode::kPendingDesktop : PrivatePackageMode::kPendingPrivate;
  return ERROR_SUCCESS;
}
DWORD CommitPrivatePackageTransition(const PrivatePackageTransition&) {
  g_mode = g_mode == PrivatePackageMode::kPendingDesktop ? PrivatePackageMode::kDesktop : PrivatePackageMode::kPrivate;
  return ERROR_SUCCESS;
}
DWORD RefreshPrivatePackageTransition(const PrivatePackageTransition&, bool& deferred) {
  deferred = false; return ERROR_SUCCESS;
}
bool g_retired = false;
DWORD g_journal_failure = ERROR_SUCCESS, g_owner_directory_failure = ERROR_SUCCESS;
struct ProtectedOwnerJournal {
  DWORD Open(const std::wstring&) { return g_journal_failure; }
  DWORD Retired(std::wstring_view, bool* retired) const { *retired = g_retired; return ERROR_SUCCESS; }
};
struct Handle {};
struct Entry {
  bool system_server = true, initialized = true;
  std::wstring package, installation;
};
// The binder registration: revoked owners are refused by the binder authority.
// As ProtectedPeers, restoring an owner that is not revoked succeeds.
struct Registration {
  std::set<std::wstring> revoked;
  DWORD revoke_result = ERROR_SUCCESS, restore_result = ERROR_SUCCESS;
  DWORD RevokeInstallation(const std::wstring& owner) {
    if (revoke_result) return revoke_result;
    revoked.insert(owner); return ERROR_SUCCESS;
  }
  int restores = 0;
  DWORD RestoreInstallation(const std::wstring& owner) {
    ++restores;
    if (restore_result) return restore_result;
    revoked.erase(owner); return ERROR_SUCCESS;
  }
};
struct Options { bool persistent_device = true; };
struct Token { HANDLE token() const { return nullptr; } };
struct DesktopToken { HANDLE get() const { return nullptr; } };
struct Sid { void* value = nullptr; };
struct Profile { Sid sid; };
class Session {
 public:
  DWORD ChangeInstallation(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload);
  DWORD Isolation(Entry& entry, const wire::Request& request, const std::vector<std::byte>& payload);
  // As Spawn admits a launch once its data mode is settled.
  bool LaunchAdmitted(const std::wstring& package, const std::wstring& owner) const {
    return !revoked_installations_.count({package, owner}) && !registration_->revoked.count(owner);
  }
  DWORD stop_result = ERROR_SUCCESS;
  int stops = 0;
  std::unique_ptr<Registration> registration_ = std::make_unique<Registration>();
  std::set<std::pair<std::wstring, std::wstring>> revoked_installations_;
  std::map<std::pair<std::wstring, std::wstring>, unsigned long long> stopped_through_;
 private:
  const char* LiftFailedStopFence(const std::wstring& package, const std::wstring& owner);
  PrivatePackageTransition Transition(const std::wstring& package, const std::wstring& owner, bool desktop);
  DWORD StopInstallation(const std::wstring&, const std::wstring&) { ++stops; return stop_result; }
  DWORD RetireOwner(const std::wstring&, const std::wstring&) { return ERROR_SUCCESS; }
  DWORD PinOwner(const Entry&, Handle*) { return ERROR_SUCCESS; }
  DWORD PrepareOwnerDirectory(const std::wstring& package, std::wstring* directory) {
    if (g_owner_directory_failure) return g_owner_directory_failure;
    *directory = owner_state_ + L"\\" + package; return ERROR_SUCCESS;
  }
  DWORD DesktopGrants(const std::wstring&, bool, unsigned* revoked_entries = nullptr) {
    if (revoked_entries) *revoked_entries = 0;
    return ERROR_SUCCESS;
  }
  Options options_;
  std::wstring directory_ = L"C:\\state\\logs", root_ = L"C:\\state", owner_state_ = L"C:\\state\\owners",
      data_ = L"C:\\data";
  std::unique_ptr<Token> identity_ = std::make_unique<Token>();
  DesktopToken desktop_token_;
  std::unique_ptr<Profile> service_profile_ = std::make_unique<Profile>();
};
@CHANGE@
@LIFT@
@TRANSITION@
@ISOLATION@

namespace {
const std::wstring kPackage = L"com.aurora.store", kOwner = L"01234567-89ab-cdef-0123-456789abcdef";
int failures = 0;
void Check(bool ok, const char* what) {
  if (!ok) { std::fprintf(stderr, "FAIL %s\n", what); ++failures; }
}
void Reset() {
  g_mode = PrivatePackageMode::kPrivate; g_open_failure = ERROR_SUCCESS; g_query_failure = ERROR_SUCCESS;
  g_pending_then_fail = false;
  g_retired = false; g_records.clear(); g_markers.clear();
  g_journal_failure = ERROR_SUCCESS; g_owner_directory_failure = ERROR_SUCCESS;
}
DWORD Change(Session& session, wire::Operation operation, unsigned long long stop_through = 0) {
  Entry entry; wire::Request request; request.operation = operation; request.start_sequence = stop_through;
  wire::g_payload = {u"com.aurora.store", u"01234567-89ab-cdef-0123-456789abcdef"};
  return session.ChangeInstallation(entry, request, {});
}
DWORD Isolate(Session& session, wire::Operation operation, bool desktop) {
  Entry entry; wire::Request request; request.operation = operation; request.flags = desktop ? 1 : 0;
  wire::g_payload = {u"com.aurora.store", u"01234567-89ab-cdef-0123-456789abcdef"};
  return session.Isolation(entry, request, {});
}
bool Recorded(const char* record) {
  return std::find(g_records.begin(), g_records.end(), record) != g_records.end();
}
}  // namespace

int main() {
  {
    Reset(); Session session;
    Check(Change(session, wire::Operation::kStopInstallation, 7) == ERROR_SUCCESS, "a stop succeeds");
    Check(session.LaunchAdmitted(kPackage, kOwner), "a successful stop readmits later launches");
  }
  {
    // The reporter's first failure: the force stop before an isolation change.
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED;
    Check(Change(session, wire::Operation::kStopInstallation, 7) == ERROR_ACCESS_DENIED, "a failed stop is reported");
    Check(Recorded("installation.stop-users=5"), "a failed stop is recorded");
    Check(session.LaunchAdmitted(kPackage, kOwner), "a failed stop leaves no fence: later launches are admitted");
    Check(session.stopped_through_[{kPackage, kOwner}] == 7, "launches from before the failed stop stay refused");
    session.stop_result = ERROR_SUCCESS;
    Check(Change(session, wire::Operation::kStopInstallation, 9) == ERROR_SUCCESS, "the stop can be retried");
    Check(session.LaunchAdmitted(kPackage, kOwner), "the retried stop readmits later launches");
    Check(Isolate(session, wire::Operation::kPrepareIsolation, true) == ERROR_SUCCESS, "the isolation change can be retried");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "a prepared isolation change stays fenced until committed");
    Check(Isolate(session, wire::Operation::kCommitIsolation, true) == ERROR_SUCCESS, "the isolation change commits");
    Check(session.LaunchAdmitted(kPackage, kOwner) && g_mode == PrivatePackageMode::kDesktop,
          "the committed change readmits launches in the new mode");
    session.stop_result = ERROR_ACCESS_DENIED;
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_ACCESS_DENIED, "an uninstall's failed stop is reported");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "an uninstall's failed stop keeps its revocation");
    session.stop_result = ERROR_SUCCESS;
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_SUCCESS, "the uninstall's revocation can be retried");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "an uninstall's revocation stays");
  }
  {
    // A fence that was already up when the stop failed is not lifted by it.
    Reset(); Session session;
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_SUCCESS, "an uninstall revokes");
    session.stop_result = ERROR_ACCESS_DENIED;
    Check(Change(session, wire::Operation::kStopInstallation, 3) == ERROR_ACCESS_DENIED, "a later failed stop is reported");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "a failed stop keeps a fence that was already up");
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_ACCESS_DENIED, "a retried uninstall stop is reported");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "an uninstall whose stop failed stays fenced");
  }
  {
    // A retired owner is never readmitted, as after a successful stop.
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED; g_retired = true;
    Check(Change(session, wire::Operation::kStopInstallation, 3) == ERROR_ACCESS_DENIED, "a retired owner's failed stop");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "a retired owner stays fenced");
    Check(Recorded("installation.stop-users=5 installation.lift-fence-owner-journal"),
          "a retired owner's kept fence is recorded with the stop");
  }
  {
    // The fence is lifted only once the binder registration is restored.
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED;
    session.registration_->restore_result = ERROR_GEN_FAILURE;
    Check(Change(session, wire::Operation::kStopInstallation, 3) == ERROR_ACCESS_DENIED, "a failed stop whose restore fails");
    Check(session.revoked_installations_.count({kPackage, kOwner}) && !session.LaunchAdmitted(kPackage, kOwner),
          "a failed stop whose binder restore failed stays fenced");
    Check(Recorded("installation.stop-users=5 installation.lift-fence-restore-binder"),
          "the failed restore is recorded with the stop, which stays the reported stage");
    session.registration_->restore_result = ERROR_SUCCESS; session.stop_result = ERROR_SUCCESS;
    Check(Change(session, wire::Operation::kStopInstallation, 5) == ERROR_SUCCESS &&
          !session.LaunchAdmitted(kPackage, kOwner), "a later stop finds the fence still up and keeps it");
  }
  {
    // A stop-only fence whose binder revocation failed stopped nothing.
    Reset(); Session session; session.registration_->revoke_result = ERROR_GEN_FAILURE;
    Check(Change(session, wire::Operation::kStopInstallation, 7) == ERROR_GEN_FAILURE, "a failed binder revocation");
    Check(Recorded("installation.revoke-binder=31"), "a failed binder revocation is recorded");
    Check(session.stops == 0 && session.LaunchAdmitted(kPackage, kOwner),
          "a failed binder revocation leaves no fence: later launches are admitted");
    Check(session.stopped_through_[{kPackage, kOwner}] == 7, "launches from before the failed revocation stay refused");
    session.registration_->revoke_result = ERROR_SUCCESS;
    Check(Change(session, wire::Operation::kStopInstallation, 9) == ERROR_SUCCESS &&
          session.LaunchAdmitted(kPackage, kOwner), "the stop can be retried after a failed revocation");
  }
  {
    // An uninstall whose binder revocation failed keeps its fence.
    Reset(); Session session; session.registration_->revoke_result = ERROR_GEN_FAILURE;
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_GEN_FAILURE, "an uninstall's failed revocation");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "an uninstall whose binder revocation failed stays fenced");
  }
  {
    // An isolation preparation whose own stop fails changed nothing.
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED;
    Check(Isolate(session, wire::Operation::kPrepareIsolation, true) == ERROR_ACCESS_DENIED, "a failed preparation stop");
    Check(Recorded("isolation.stop-installation=5"), "the failed preparation stage is recorded");
    Check(session.LaunchAdmitted(kPackage, kOwner) && g_mode == PrivatePackageMode::kPrivate,
          "a preparation whose stop failed leaves the app running in its current mode");
  }
  {
    // A preparation whose stop failed and whose data mode cannot then be read
    // stays fenced: it may have been left pending.
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED; g_query_failure = ERROR_GEN_FAILURE;
    Check(Isolate(session, wire::Operation::kPrepareIsolation, true) == ERROR_ACCESS_DENIED,
          "a failed preparation stop with an unreadable data mode");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "a preparation whose data mode cannot be read stays fenced");
    Check(Recorded("isolation.stop-installation=5"), "the preparation's own stage stays its record");
  }
  {
    // A preparation whose stop failed keeps the fence when the binder restore fails.
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED;
    session.registration_->restore_result = ERROR_GEN_FAILURE;
    Check(Isolate(session, wire::Operation::kPrepareIsolation, true) == ERROR_ACCESS_DENIED,
          "a failed preparation stop whose restore fails");
    Check(session.revoked_installations_.count({kPackage, kOwner}) != 0, "its fence stays up");
    Check(Recorded("isolation.stop-installation=5 installation.lift-fence-restore-binder"),
          "the failed restore is recorded with the preparation's stage");
  }
  {
    // A preparation that fails before its stop puts up no fence.
    Reset(); Session session; g_open_failure = ERROR_ACCESS_DENIED;
    Check(Isolate(session, wire::Operation::kPrepareIsolation, true) == ERROR_ACCESS_DENIED, "a failed transaction open");
    Check(session.stops == 0 && session.LaunchAdmitted(kPackage, kOwner), "a preparation that never stopped leaves no fence");
  }
  {
    // A preparation that marked the data pending stays fenced until finished.
    Reset(); Session session; g_pending_then_fail = true;
    Check(Isolate(session, wire::Operation::kPrepareIsolation, true) == ERROR_GEN_FAILURE, "a failed pending preparation");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "a pending transition stays fenced");
  }
  {
    // A preparation of an installation that was already fenced keeps the fence.
    Reset(); Session session;
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_SUCCESS, "an uninstall revokes");
    session.stop_result = ERROR_ACCESS_DENIED;
    Check(Isolate(session, wire::Operation::kPrepareIsolation, true) == ERROR_ACCESS_DENIED, "a fenced preparation fails");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "a preparation keeps a fence that was already up");
  }
  {
    // A revocation whose data mode cannot be read records where it stopped.
    Reset(); Session session; g_open_failure = ERROR_ACCESS_DENIED;
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_ACCESS_DENIED, "an unreadable data mode");
    Check(Recorded("installation.revoke-query-data-mode=5"), "the revocation's data-mode failure is recorded");
  }
  {
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED;
    Check(Change(session, wire::Operation::kRestoreInstallation) == ERROR_ACCESS_DENIED, "QA restore failed stop");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "QA a restore whose stop failed stays fenced");
  }
  {
    Reset(); Session session;
    Check(Change(session, wire::Operation::kRevokeInstallation) == ERROR_SUCCESS, "QA uninstall revokes");
    session.registration_->revoke_result = ERROR_GEN_FAILURE;
    Check(Change(session, wire::Operation::kStopInstallation, 3) == ERROR_GEN_FAILURE, "QA later failed revocation");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "QA failed revocation keeps a fence that was already up");
  }
  {
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED; g_journal_failure = ERROR_GEN_FAILURE;
    Check(Change(session, wire::Operation::kStopInstallation, 3) == ERROR_ACCESS_DENIED, "QA journal");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "QA unreadable owner journal stays fenced");
    Check(Recorded("installation.stop-users=5 installation.lift-fence-owner-journal"), "QA journal record");
  }
  {
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED; g_owner_directory_failure = ERROR_GEN_FAILURE;
    Check(Change(session, wire::Operation::kStopInstallation, 3) == ERROR_ACCESS_DENIED, "QA owner dir");
    Check(!session.LaunchAdmitted(kPackage, kOwner), "QA owner directory failure stays fenced");
    Check(Recorded("installation.stop-users=5 installation.lift-fence-owner-directory"), "QA owner dir record");
  }
  {
    Reset(); Session session; session.stop_result = ERROR_ACCESS_DENIED; g_mode = PrivatePackageMode::kDesktop;
    Check(Isolate(session, wire::Operation::kPrepareIsolation, false) == ERROR_ACCESS_DENIED, "QA desktop prep");
    Check(session.LaunchAdmitted(kPackage, kOwner) && g_mode == PrivatePackageMode::kDesktop, "QA desktop->private failed stop readmits");
  }
  {
    Reset(); Session session; g_open_failure = ERROR_ACCESS_DENIED;
    Isolate(session, wire::Operation::kPrepareIsolation, true);
    Check(session.registration_->restores == 0, "QA no restore without a fence");
  }
  if (failures) return 1;
  std::puts("PASS installation stop failure");
  return 0;
}
'''


def contracts(session: str) -> None:
    spawn = method(session, "DWORD Session::Spawn(")
    # The fixture's LaunchAdmitted models these two refusals of a launch.
    for needle in ("if (revoked_installations_.count(installation_key)) return ERROR_ACCESS_DENIED;",
                   "if (stopped != stopped_through_.end() && request.start_sequence <= stopped->second) "
                   "return ERROR_ACCESS_DENIED;"):
        if needle not in spawn:
            raise AssertionError("Spawn's installation admission moved: " + needle)


def native_test(cxx: str, session: str, work: Path) -> None:
    fixture = (FIXTURE
               .replace("@CHANGE@", method(session, "DWORD Session::ChangeInstallation("))
               .replace("@LIFT@", method(session, "const char* Session::LiftFailedStopFence("))
               .replace("@TRANSITION@", method(session, "PrivatePackageTransition Session::Transition("))
               .replace("@ISOLATION@", method(session, "DWORD Session::Isolation(")))
    path = work / "installation_stop_failure.cc"
    path.write_text(fixture, encoding="utf-8")
    binary = work / "installation_stop_failure"
    subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    str(path), "-o", str(binary)], check=True, timeout=120)
    subprocess.run([str(binary)], check=True, timeout=15)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()
    session = (ROOT / SESSION).read_text(encoding="utf-8")
    contracts(session)
    with tempfile.TemporaryDirectory(prefix="gesher-installation-stop-") as temporary:
        native_test(args.cxx, session, Path(temporary))


if __name__ == "__main__":
    main()
