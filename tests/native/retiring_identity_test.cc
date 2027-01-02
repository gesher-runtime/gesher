// Copyright (C) 2027 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// How uninstall-service holds the retiring identity process
// (compat/usb_storage/retiring_identity.h), with the Windows calls that decide
// each path substituted: an ordinary open, AdjustTokenPrivileges for
// SeDebugPrivilege and the process list. Needs no elevation or service.
#include "../../compat/usb_storage/retiring_identity.h"

#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace ri = gesher::usb_storage::retiring_identity;
constexpr DWORD kPid = 4242, kScm = 700;
constexpr wchar_t kImage[] = L"gesher-usb-authority.exe";

void Check(bool value, const char* what) {
  if (!value) throw std::runtime_error(what);
}

bool Impersonating() {
  HANDLE token = nullptr;
  if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
    CloseHandle(token);
    return true;
  }
  return false;
}

// The identity service's process as an administrator without the right to
// open it sees it, and the caller's token as a policy leaves it.
struct Fake {
  static inline int opens = 0, enables = 0, lists = 0;
  static inline DWORD enable_result = ERROR_NOT_ALL_ASSIGNED;  // GetLastError after a TRUE return
  static inline BOOL enable_returns = TRUE;
  static inline bool privileged_open_works = false;
  static inline DWORD plain_open_error = ERROR_ACCESS_DENIED, privileged_open_error = ERROR_ACCESS_DENIED;
  static inline bool open_impersonated = false;
  static inline std::vector<std::vector<ri::ListedProcess>> listings;  // one per call; the last repeats
  static inline ULONGLONG now = 1000;

  static void Reset() {
    opens = enables = lists = 0;
    enable_result = ERROR_NOT_ALL_ASSIGNED;
    enable_returns = TRUE;
    privileged_open_works = false;
    plain_open_error = privileged_open_error = ERROR_ACCESS_DENIED;
    open_impersonated = false;
    listings.clear();
    now = 1000;
  }
  static HANDLE Open(DWORD pid) {
    Check(pid == kPid, "opened another process ID");
    const bool privileged = ++opens > 1;
    if (privileged) open_impersonated = Impersonating();
    if (privileged && privileged_open_works) return OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId());
    SetLastError(privileged ? privileged_open_error : plain_open_error);
    return nullptr;
  }
  static BOOL Enable(HANDLE token, TOKEN_PRIVILEGES* privilege) {
    ++enables;
    Check(token && privilege && privilege->PrivilegeCount == 1 &&
          privilege->Privileges[0].Attributes == SE_PRIVILEGE_ENABLED, "enabled something other than one privilege");
    Check(!Impersonating(), "adjusted a token while impersonating");
    SetLastError(enable_result);
    return enable_returns;
  }
  static DWORD List(std::vector<ri::ListedProcess>* processes) {
    Check(!listings.empty(), "listed processes without a fixture");
    const size_t index = static_cast<size_t>(lists) < listings.size() ? static_cast<size_t>(lists) : listings.size() - 1;
    ++lists;
    *processes = listings[index];
    return ERROR_SUCCESS;
  }
  static ULONGLONG Now() { return now; }
  static void Pause(DWORD milliseconds) { now += milliseconds; }
};

std::vector<ri::ListedProcess> Running() {
  return {{4, 0, L"System"}, {kScm, 600, L"services.exe"}, {kPid, kScm, kImage}, {9000, 1, L"explorer.exe"}};
}
std::vector<ri::ListedProcess> Without(DWORD pid) {
  std::vector<ri::ListedProcess> result;
  for (const auto& process : Running()) if (process.pid != pid) result.push_back(process);
  return result;
}

void PlainOpenIsUsedFirst() {
  struct Plain : Fake {
    static HANDLE Open(DWORD) { ++opens; return OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId()); }
  };
  Fake::Reset();
  ri::Retained retained;
  Check(retained.Retain<Plain>(kPid, kImage) == ERROR_SUCCESS && retained.process() && !retained.listed(),
        "an ordinary open did not pin the process");
  Check(Fake::opens == 1 && Fake::enables == 0 && Fake::lists == 0, "an ordinary open went on to debug or the list");
}

void AssignedDebugPinsAHandle() {
  Fake::Reset();
  Fake::enable_result = ERROR_SUCCESS;
  Fake::privileged_open_works = true;
  ri::Retained retained;
  Check(retained.Retain<Fake>(kPid, kImage) == ERROR_SUCCESS && retained.process() && !retained.listed(),
        "an assigned debug privilege did not pin a handle");
  Check(Fake::opens == 2 && Fake::enables == 1 && Fake::lists == 0 && Fake::open_impersonated,
        "the privileged open was not made once, under the disposable token");
  Check(!Impersonating(), "the disposable token stayed on the thread");
}

// The reported case: an elevated administrator whose token does not hold
// SeDebugPrivilege. AdjustTokenPrivileges returns TRUE with 1300.
void UnassignedDebugFollowsTheListing() {
  Fake::Reset();
  Fake::listings = {Running()};
  ri::Retained retained;
  Check(retained.Retain<Fake>(kPid, kImage) == ERROR_SUCCESS, "retirement without debug failed to retain the process");
  Check(!retained.process() && retained.listed() && retained.listing().pid == kPid &&
        retained.listing().parent == kScm, "the listing is not the SCM's process");
  Check(Fake::opens == 1 && Fake::enables == 1 && Fake::lists == 1, "no debug still opened the process again");
  Check(!Impersonating(), "a refused privilege left a token on the thread");
}

// A refusal other than an unassigned privilege never falls back.
void OtherFailuresDoNotFallBack() {
  Fake::Reset();
  Fake::enable_result = ERROR_SUCCESS;  // assigned and enabled, yet the open is still denied
  Fake::listings = {Running()};
  ri::Retained denied;
  Check(denied.Retain<Fake>(kPid, kImage) == ERROR_ACCESS_DENIED && !denied.listed() && Fake::lists == 0,
        "a denied privileged open fell back to the listing");
  Check(!Impersonating(), "a denied privileged open left a token on the thread");

  Fake::Reset();
  Fake::enable_returns = FALSE;
  Fake::enable_result = ERROR_INVALID_HANDLE;
  Fake::listings = {Running()};
  ri::Retained failed;
  Check(failed.Retain<Fake>(kPid, kImage) == ERROR_INVALID_HANDLE && !failed.listed() && Fake::lists == 0,
        "a failed adjustment fell back to the listing");

  Fake::Reset();
  Fake::listings = {Running()};
  Check(ImpersonateSelf(SecurityImpersonation), "impersonate for the fixture");
  ri::Retained impersonating;
  const DWORD status = impersonating.Retain<Fake>(kPid, kImage);
  Check(RevertToSelf(), "revert the fixture");
  Check(status == ERROR_ACCESS_DENIED && Fake::enables == 0 && Fake::lists == 0,
        "an impersonating caller adjusted a privilege or fell back");
}

// ERROR_NOT_ALL_ASSIGNED (1300) from any step but the privilege's enable is
// an ordinary failure: it is returned, and the process list is never read.
void OtherNotAllAssignedDoesNotFallBack() {
  bool unassigned = true;
  HANDLE process = nullptr;
  Fake::Reset();
  Fake::listings = {Running()};
  Check(ri::Pin<Fake>(kPid, &process, &unassigned) == ERROR_NOT_ALL_ASSIGNED && !process && unassigned,
        "the enable step's 1300 is not reported as an unassigned privilege");

  Fake::Reset();
  Fake::plain_open_error = ERROR_NOT_ALL_ASSIGNED;
  Fake::listings = {Running()};
  ri::Retained plain;
  Check(plain.Retain<Fake>(kPid, kImage) == ERROR_NOT_ALL_ASSIGNED && !plain.listed() && Fake::enables == 0 &&
            Fake::lists == 0, "a 1300 from the ordinary open fell back to the listing");
  Fake::Reset();
  Fake::plain_open_error = ERROR_NOT_ALL_ASSIGNED;
  Check(ri::Pin<Fake>(kPid, &process, &unassigned) == ERROR_NOT_ALL_ASSIGNED && !unassigned,
        "a 1300 from the ordinary open was taken for an unassigned privilege");

  Fake::Reset();
  Fake::enable_result = ERROR_SUCCESS;
  Fake::privileged_open_error = ERROR_NOT_ALL_ASSIGNED;
  Fake::listings = {Running()};
  ri::Retained privileged;
  Check(privileged.Retain<Fake>(kPid, kImage) == ERROR_NOT_ALL_ASSIGNED && !privileged.listed() &&
            Fake::enables == 1 && Fake::lists == 0, "a 1300 from the privileged open fell back to the listing");
  Check(!Impersonating(), "a failed privileged open left a token on the thread");

  Fake::Reset();
  Fake::enable_returns = FALSE;  // a failed call, not the TRUE-with-1300 of an unheld privilege
  Fake::listings = {Running()};
  ri::Retained failed;
  Check(failed.Retain<Fake>(kPid, kImage) == ERROR_NOT_ALL_ASSIGNED && !failed.listed() && Fake::lists == 0,
        "a failed enable with 1300 fell back to the listing");
}

void ListingMustBeTheService() {
  ri::ListedIdentity identity;
  Fake::Reset();
  Fake::listings = {Running()};
  Check(ri::Observe<Fake>(kPid, L"GESHER-USB-AUTHORITY.EXE", &identity) == ERROR_SUCCESS, "the name is not compared without case");
  Fake::listings = {Without(kPid)};
  Check(ri::Observe<Fake>(kPid, kImage, &identity) == ERROR_PROCESS_ABORTED, "an exited process was observed");
  auto other = Running();
  other[2].name = L"notepad.exe";
  Fake::listings = {other};
  Check(ri::Observe<Fake>(kPid, kImage, &identity) == ERROR_ACCESS_DENIED, "another image was accepted");
  auto orphan = Running();
  orphan[1].name = L"cmd.exe";
  Fake::listings = {orphan};
  Check(ri::Observe<Fake>(kPid, kImage, &identity) == ERROR_ACCESS_DENIED, "a process not started by services.exe was accepted");
  Fake::listings = {Without(kScm)};
  Check(ri::Observe<Fake>(kPid, kImage, &identity) == ERROR_ACCESS_DENIED, "a process with no listed parent was accepted");
  auto twice = Running();
  twice.push_back(twice[2]);
  Fake::listings = {twice};
  Check(ri::Observe<Fake>(kPid, kImage, &identity) == ERROR_INVALID_DATA, "a doubled entry was accepted");
}

void WaitEndsOnlyWhenTheProcessIsGone() {
  const ri::ListedIdentity identity{kPid, kScm};
  Fake::Reset();
  Fake::listings = {Running(), Running(), Running(), Without(kPid)};
  Check(ri::WaitUnlisted<Fake>(identity, kImage, Fake::now + 15000) == ERROR_SUCCESS && Fake::lists == 4,
        "the wait did not end when the entry left the list");

  // The ID reused by an unrelated process means the service's process exited.
  Fake::Reset();
  auto reused = Without(kPid);
  reused.push_back({kPid, 9000, L"conhost.exe"});
  Fake::listings = {reused};
  Check(ri::WaitUnlisted<Fake>(identity, kImage, Fake::now + 15000) == ERROR_SUCCESS, "a reused ID kept the wait");

  // Still listed at the deadline: a timeout, never success.
  Fake::Reset();
  Fake::listings = {Running()};
  Check(ri::WaitUnlisted<Fake>(identity, kImage, Fake::now + 15000) == ERROR_TIMEOUT && Fake::now >= 16000,
        "a live process ended the wait");
  Check(ri::WaitUnlisted<Fake>(ri::ListedIdentity{}, kImage, Fake::now) == ERROR_INVALID_PARAMETER,
        "an empty listing was waited on");
}

void NamesAndTheRealList() {
  Check(ri::BaseName(L"C:\\Program Files\\Gesher Raw USB Broker\\gesher-usb-authority.exe") == kImage &&
        ri::BaseName(kImage) == kImage, "the image's base name");
  std::vector<ri::ListedProcess> processes;
  Check(ri::SystemAccess::List(&processes) == ERROR_SUCCESS, "list the system's processes");
  wchar_t path[MAX_PATH]{};
  const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
  Check(length && length < MAX_PATH, "own image path");
  bool self = false;
  for (const auto& process : processes) {
    if (process.pid == GetCurrentProcessId() && ri::SameName(process.name, ri::BaseName(path))) self = true;
  }
  Check(self, "the real list does not show this process by its image name");
}
}  // namespace

int main() {
  try {
    PlainOpenIsUsedFirst();
    AssignedDebugPinsAHandle();
    UnassignedDebugFollowsTheListing();
    OtherFailuresDoNotFallBack();
    OtherNotAllAssignedDoesNotFallBack();
    ListingMustBeTheService();
    WaitEndsOnlyWhenTheProcessIsGone();
    NamesAndTheRealList();
  } catch (const std::exception& failure) {
    std::fprintf(stderr, "retiring identity: %s\n", failure.what());
    return 1;
  }
  std::puts("retiring identity: all checks passed");
  return 0;
}
