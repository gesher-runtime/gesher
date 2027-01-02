// Copyright (C) 2027 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// How uninstall-service holds the protected runtime identity's service
// process (GesherProtectedRuntime, NT SERVICE\GesherProtectedRuntime) while
// it retires it. SERVICE_STOPPED can precede the process's exit, and the
// installer goes on to delete the registration, remove transports and
// replace binaries only once that exact process has exited.
//
// An elevated administrator is usually not on that process's DACL. The pin
// then uses the caller's assigned SeDebugPrivilege on a disposable token. A
// policy can withhold that privilege from administrators ("Debug programs");
// AdjustTokenPrivileges then succeeds with ERROR_NOT_ALL_ASSIGNED. In that one
// case, and no other, the process is followed in the system's process list
// instead of by a handle: the process ID reported by the SCM, its parent and
// its image name, without opening it. While the process lives, its entry (ID,
// parent, name) stays listed, so a missing entry proves that it has exited. A
// reused ID can only delay that proof until the caller's deadline; it can
// never end the wait early.
#pragma once
#include <windows.h>
#include <tlhelp32.h>

#include <cstdlib>
#include <iterator>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::usb_storage::retiring_identity {

struct ListedProcess { DWORD pid = 0; DWORD parent = 0; std::wstring name; };
// A process followed in the list, never opened.
struct ListedIdentity { DWORD pid = 0; DWORD parent = 0; };

inline bool SameName(std::wstring_view a, std::wstring_view b) {
  return a.size() == b.size() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
      b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
inline std::wstring_view BaseName(std::wstring_view path) {
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

// The real Windows calls. Tests substitute each of them.
struct SystemAccess {
  static HANDLE Open(DWORD pid) {
    return OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
  }
  static BOOL Enable(HANDLE token, TOKEN_PRIVILEGES* privilege) {
    return AdjustTokenPrivileges(token, FALSE, privilege, 0, nullptr, nullptr);
  }
  static DWORD List(std::vector<ListedProcess>* processes) try {
    // A snapshot taken while processes start can fail with ERROR_BAD_LENGTH.
    for (int attempt = 0; attempt < 5; ++attempt) {
      processes->clear();
      const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (snapshot == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_BAD_LENGTH) continue;
        return error ? error : ERROR_GEN_FAILURE;
      }
      PROCESSENTRY32W item{};
      item.dwSize = sizeof(item);
      DWORD status = ERROR_SUCCESS;
      if (Process32FirstW(snapshot, &item)) {
        do {
          item.szExeFile[std::size(item.szExeFile) - 1] = L'\0';
          processes->push_back({item.th32ProcessID, item.th32ParentProcessID, item.szExeFile});
        } while (Process32NextW(snapshot, &item));
      }
      status = GetLastError();
      CloseHandle(snapshot);
      return status == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : (status ? status : ERROR_GEN_FAILURE);
    }
    return ERROR_BAD_LENGTH;
  } catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }
  static ULONGLONG Now() { return GetTickCount64(); }
  static void Pause(DWORD milliseconds) { Sleep(milliseconds); }
};

// Ordinary access first. Then only the caller's assigned SeDebugPrivilege,
// enabled on a disposable duplicate of the process token around this one
// open. *debug_unassigned (when given) is set only when that enable step
// reported ERROR_NOT_ALL_ASSIGNED: the caller's token does not hold the
// privilege. The same code from any other step (an open, the thread token)
// leaves it false.
template<class Access = SystemAccess>
DWORD Pin(DWORD pid, HANDLE* process, bool* debug_unassigned = nullptr) {
  if (debug_unassigned) *debug_unassigned = false;
  *process = Access::Open(pid);
  if (*process) return ERROR_SUCCESS;
  DWORD status = GetLastError();
  if (status != ERROR_ACCESS_DENIED) return status ? status : ERROR_ACCESS_DENIED;
  // An elevated installer can control the protected SCM registration without
  // having an enabled debug privilege for its private account's process. Use
  // only the caller's assigned privilege, on a disposable token for this pin.
  HANDLE raw = nullptr;
  if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw)) {
    CloseHandle(raw);
    return ERROR_ACCESS_DENIED;
  }
  status = GetLastError();
  if (status != ERROR_NO_TOKEN) return status;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &raw)) return GetLastError();
  HANDLE query = nullptr;
  const BOOL duplicated = DuplicateTokenEx(raw, TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_IMPERSONATE,
      nullptr, SecurityImpersonation, TokenImpersonation, &query);
  status = duplicated ? ERROR_SUCCESS : GetLastError();
  CloseHandle(raw);
  if (!duplicated) return status ? status : ERROR_ACCESS_DENIED;
  TOKEN_PRIVILEGES privilege{};
  privilege.PrivilegeCount = 1;
  privilege.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  if (!LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &privilege.Privileges[0].Luid)) {
    status = GetLastError();
  } else {
    SetLastError(ERROR_SUCCESS);
    const BOOL enabled = Access::Enable(query, &privilege);
    // TRUE with ERROR_NOT_ALL_ASSIGNED is not permission to proceed: it is
    // how AdjustTokenPrivileges reports a privilege the token does not hold.
    status = GetLastError();
    if (enabled && status == ERROR_NOT_ALL_ASSIGNED && debug_unassigned) *debug_unassigned = true;
    if (!enabled && status == ERROR_SUCCESS) status = ERROR_GEN_FAILURE;
    if (status == ERROR_SUCCESS && !SetThreadToken(nullptr, query)) status = GetLastError();
    if (status == ERROR_SUCCESS) {
      *process = Access::Open(pid);
      status = *process ? ERROR_SUCCESS : GetLastError();
      if (!*process && status == ERROR_SUCCESS) status = ERROR_ACCESS_DENIED;
      if (!RevertToSelf()) std::abort();
    }
  }
  CloseHandle(query);
  return status;
}

// Records the listed process that the SCM reports for the running service:
// one entry with that ID, named like `image_name`, started by services.exe.
template<class Access = SystemAccess>
DWORD Observe(DWORD pid, std::wstring_view image_name, ListedIdentity* identity) try {
  std::vector<ListedProcess> processes;
  const DWORD status = Access::List(&processes);
  if (status != ERROR_SUCCESS) return status;
  const ListedProcess* found = nullptr;
  for (const auto& process : processes) {
    if (process.pid != pid) continue;
    if (found) return ERROR_INVALID_DATA;
    found = &process;
  }
  // The service exited between the SCM's report and the list: retry later.
  if (!found || !pid) return ERROR_PROCESS_ABORTED;
  if (!SameName(found->name, image_name)) return ERROR_ACCESS_DENIED;
  bool started_by_scm = false;
  for (const auto& process : processes) {
    if (process.pid == found->parent && found->parent) started_by_scm = SameName(process.name, L"services.exe");
  }
  if (!started_by_scm) return ERROR_ACCESS_DENIED;
  *identity = {found->pid, found->parent};
  return ERROR_SUCCESS;
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

// Waits until no listed process has the observed ID, parent and name.
template<class Access = SystemAccess>
DWORD WaitUnlisted(const ListedIdentity& identity, std::wstring_view image_name, ULONGLONG deadline) try {
  if (!identity.pid) return ERROR_INVALID_PARAMETER;
  std::vector<ListedProcess> processes;
  for (;;) {
    const DWORD status = Access::List(&processes);
    if (status != ERROR_SUCCESS) return status;
    bool listed = false;
    for (const auto& process : processes) {
      if (process.pid == identity.pid && process.parent == identity.parent &&
          SameName(process.name, image_name)) listed = true;
    }
    if (!listed) return ERROR_SUCCESS;
    if (Access::Now() >= deadline) return ERROR_TIMEOUT;
    Access::Pause(25);
  }
} catch (const std::bad_alloc&) { return ERROR_NOT_ENOUGH_MEMORY; }

// The retiring process: a handle when one could be opened, else its listing.
class Retained {
 public:
  Retained() = default;
  Retained(const Retained&) = delete;
  Retained& operator=(const Retained&) = delete;
  ~Retained() { if (process_) CloseHandle(process_); }
  HANDLE process() const { return process_; }
  bool listed() const { return listed_.pid != 0; }
  const ListedIdentity& listing() const { return listed_; }

  template<class Access = SystemAccess>
  DWORD Retain(DWORD pid, std::wstring_view image_name) {
    if (process_ || listed_.pid) return ERROR_INVALID_PARAMETER;
    bool debug_unassigned = false;
    const DWORD status = Pin<Access>(pid, &process_, &debug_unassigned);
    // Only an unassigned debug privilege, as the enable step reported it,
    // falls back. Any other failure, including a privileged open that is
    // still denied or a 1300 from another step, stops retirement.
    if (!debug_unassigned) return status;
    return Observe<Access>(pid, image_name, &listed_);
  }
 private:
  HANDLE process_ = nullptr;
  ListedIdentity listed_;
};
}  // namespace gesher::usb_storage::retiring_identity
