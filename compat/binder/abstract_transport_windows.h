// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The protected broker's abstract AF_UNIX transport directory on Windows
// (#733, abstract_transport.h): who may own it and who may open it.
//
// The protected session (LocalSystem) creates it before it starts binderd as
// it creates every protected root (protected_private_directory.h
// PrivateDirectory: owned by SYSTEM, a protected DACL of SYSTEM and
// Administrators, then the broker's account granted with inheritance), and
// then checks it exactly as binderd will (Problem). A directory that fails
// (another owner, another trustee, an inherited DACL: Explorer's Continue,
// say) is removed with what is in it and made again (Remove); a link there,
// or a second failure, and binderd starts without one (abstract_transport.h
// PrepareDirectory). binderd checks it again before it binds anything there.
// No AppContainer, package or other account is granted the directory or, by
// inheritance, a transport in it: no application can open or connect to a
// transport file, and none ever held a handle to the directory. The broker
// connects a client's socket to a
// transport itself, with its own token (abstract_native.h Table::Connect);
// the application listens and accepts on its own socket, which needs no
// access to the file.
//
// binderd uses a directory only if it is a real directory (no reparse point)
// whose owner is SYSTEM, Administrators or the broker's account and whose DACL
// is protected and grants those three only (and OWNER RIGHTS no more than
// READ_CONTROL, as PrivateDirectory accepts); anything else is refused, not
// repaired: repairing it is the session's (Remove), before binderd starts.
//
// Header-only, Win32: binderd and a Windows host test include it unchanged
// (cl /std:c++17 /W4 /WX, and llvm-mingw -Werror).

#include <windows.h>
#include <aclapi.h>
#include <winternl.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

#include "abstract_transport.h"

namespace gesher::abstract_transport {

// SYSTEM, Administrators or the broker's account.
inline bool Trusted(PSID sid, PSID broker) {
  return sid && IsValidSid(sid) &&
         (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid) ||
          (broker && EqualSid(sid, broker)));
}

// Why a directory with this owner, DACL and control cannot hold the broker's
// transports, or null.
inline const char* SecurityProblem(PSID owner, PACL dacl, SECURITY_DESCRIPTOR_CONTROL control, PSID broker) {
  if (!broker || !IsValidSid(broker)) return "no broker account";
  if (!Trusted(owner, broker)) return "the transport directory's owner is not SYSTEM, Administrators or the broker";
  if (!dacl || !IsValidAcl(dacl)) return "the transport directory has no valid DACL";
  if (!(control & SE_DACL_PROTECTED)) return "the transport directory inherits access";
  bool broker_granted = false;
  for (DWORD i = 0; i < dacl->AceCount; ++i) {
    void* entry = nullptr;
    if (!GetAce(dacl, i, &entry)) return "the transport directory's DACL cannot be read";
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) {
      return "the transport directory's DACL has an entry of another kind";
    }
    PSID principal = const_cast<DWORD*>(&ace->SidStart);
    if (IsValidSid(principal) && IsWellKnownSid(principal, WinCreatorOwnerRightsSid) &&
        ace->Mask == READ_CONTROL) continue;
    if (!Trusted(principal, broker)) return "the transport directory grants someone else";
    if (EqualSid(principal, broker)) broker_granted = true;
  }
  if (!broker_granted) return "the transport directory does not grant the broker";
  return nullptr;
}

// Why the directory at `path` cannot hold the broker's transports, or null.
inline const char* Problem(const std::wstring& path, PSID broker) {
  const HANDLE directory = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (directory == INVALID_HANDLE_VALUE) return "the transport directory cannot be opened";
  BY_HANDLE_FILE_INFORMATION information{};
  const char* problem = nullptr;
  if (!GetFileInformationByHandle(directory, &information)) {
    problem = "the transport directory cannot be read";
  } else if (!(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
             (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    problem = "the transport directory is not a plain directory";
  } else {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (GetSecurityInfo(directory, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS ||
        !GetSecurityDescriptorControl(descriptor, &control, &revision)) {
      problem = "the transport directory's security cannot be read";
    } else {
      problem = SecurityProblem(owner, dacl, control, broker);
    }
    if (descriptor) LocalFree(descriptor);
  }
  CloseHandle(directory);
  return problem;
}

// --- removing a directory the session refused (abstract_transport.h) ------

// IO_REPARSE_TAG_AF_UNIX: an AF_UNIX socket file, which every transport is.
inline constexpr DWORD kAfUnixReparseTag = 0x80000023;
// Bounds of a removal: nested directories, and entries in all.
inline constexpr unsigned kRemoveDepth = 8;
inline constexpr size_t kRemoveEntries = 4096;

namespace remove_internal {

// NtCreateFile's options (winternl.h names some of them, not all SDKs alike).
inline constexpr ULONG kOpen = 0x00000001;              // FILE_OPEN
inline constexpr ULONG kSynchronousIo = 0x00000020;     // FILE_SYNCHRONOUS_IO_NONALERT
inline constexpr ULONG kOpenReparsePoint = 0x00200000;  // FILE_OPEN_REPARSE_POINT
inline constexpr ULONG kCaseInsensitive = 0x00000040;   // OBJ_CASE_INSENSITIVE
// FILE_INFO_BY_HANDLE_CLASS FileDispositionInfoEx and its flags (Windows 10
// 1607 and later), declared here since older SDK settings leave them out.
inline constexpr int kDispositionInfoEx = 21;
inline constexpr ULONG kDispositionDelete = 0x00000001;
inline constexpr ULONG kDispositionPosix = 0x00000002;
inline constexpr ULONG kDispositionIgnoreReadOnly = 0x00000010;

struct File {
  HANDLE value = INVALID_HANDLE_VALUE;
  File() = default;
  explicit File(HANDLE raw) : value(raw) {}
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() { Close(); }
  void Close() {
    if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
    value = INVALID_HANDLE_VALUE;
  }
  bool valid() const { return value && value != INVALID_HANDLE_VALUE; }
};

inline DWORD NtError(NTSTATUS status) {
  using Convert = ULONG(WINAPI*)(NTSTATUS);
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto convert = ntdll ? reinterpret_cast<Convert>(reinterpret_cast<void*>(
      GetProcAddress(ntdll, "RtlNtStatusToDosError"))) : nullptr;
  const DWORD error = convert ? convert(status) : ERROR_GEN_FAILURE;
  return error ? error : ERROR_GEN_FAILURE;
}

// What a removal opens each entry with first: enough to learn what it is
// (Kind) and to delete it. A directory is opened again to be listed.
inline constexpr ACCESS_MASK kEntryAccess = DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
inline constexpr ACCESS_MASK kListAccess = kEntryAccess | FILE_LIST_DIRECTORY;

// Opens `name`, one component, relative to the pinned `parent`, never
// through a link (the link itself is opened; Kind refuses it).
inline DWORD OpenChild(HANDLE parent, const std::wstring& name, File* result, ACCESS_MASK access = kEntryAccess) {
  using Create = NTSTATUS(WINAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
                                   PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto create = ntdll ? reinterpret_cast<Create>(reinterpret_cast<void*>(
      GetProcAddress(ntdll, "NtCreateFile"))) : nullptr;
  if (!create) return ERROR_PROC_NOT_FOUND;
  if (name.empty() || name.size() > 255 || name.find_first_of(L"\\/:") != std::wstring::npos ||
      name.find(L'\0') != std::wstring::npos || name == L"." || name == L"..") return ERROR_INVALID_NAME;
  UNICODE_STRING text{};
  text.Length = text.MaximumLength = static_cast<USHORT>(name.size() * sizeof(wchar_t));
  text.Buffer = const_cast<wchar_t*>(name.c_str());
  OBJECT_ATTRIBUTES attributes{};
  attributes.Length = sizeof(attributes);
  attributes.RootDirectory = parent;
  attributes.ObjectName = &text;
  attributes.Attributes = kCaseInsensitive;
  IO_STATUS_BLOCK io{};
  HANDLE handle = INVALID_HANDLE_VALUE;
  const NTSTATUS status = create(&handle, access, &attributes, &io, nullptr, 0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, kOpen, kOpenReparsePoint | kSynchronousIo, nullptr, 0);
  if (status < 0) return NtError(status);
  result->value = handle;
  return ERROR_SUCCESS;
}

// The entries directly in the pinned `directory`, at most `budget` of them.
inline DWORD Entries(HANDLE directory, size_t budget, std::vector<std::wstring>* names) {
  alignas(FILE_ID_BOTH_DIR_INFO) BYTE buffer[16384];
  bool restart = true;
  for (;;) {
    if (!GetFileInformationByHandleEx(directory, restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
                                      buffer, sizeof(buffer))) {
      const DWORD error = GetLastError();
      return error == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : error;
    }
    restart = false;
    size_t offset = 0;
    for (;;) {
      if (offset > sizeof(buffer) - offsetof(FILE_ID_BOTH_DIR_INFO, FileName)) return ERROR_INVALID_DATA;
      const auto* item = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer + offset);
      if (item->FileNameLength % sizeof(wchar_t) ||
          item->FileNameLength > sizeof(buffer) - offset - offsetof(FILE_ID_BOTH_DIR_INFO, FileName)) {
        return ERROR_INVALID_DATA;
      }
      std::wstring name(item->FileName, item->FileNameLength / sizeof(wchar_t));
      if (name != L"." && name != L"..") {
        if (names->size() >= budget) return ERROR_NOT_ENOUGH_QUOTA;
        names->push_back(std::move(name));
      }
      if (!item->NextEntryOffset) break;
      if (item->NextEntryOffset > sizeof(buffer) - offset) return ERROR_INVALID_DATA;
      offset += item->NextEntryOffset;
    }
  }
}

// Deletes the object `file` names, at once where the volume allows it (POSIX
// semantics: the name is gone before the handle closes).
inline DWORD Delete(HANDLE file) {
  struct { ULONG Flags; } extended{kDispositionDelete | kDispositionPosix | kDispositionIgnoreReadOnly};
  if (SetFileInformationByHandle(file, static_cast<FILE_INFO_BY_HANDLE_CLASS>(kDispositionInfoEx),
                                 &extended, sizeof(extended))) return ERROR_SUCCESS;
  // A volume or a Windows without these flags, or one that refuses them for
  // this object (ACCESS_DENIED): the classic disposition below, whose name
  // goes when the last handle closes; every handle of the entry is closed
  // before its parent is deleted.
  const DWORD error = GetLastError();
  if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED && error != ERROR_INVALID_FUNCTION &&
      error != ERROR_ACCESS_DENIED) {
    return error;
  }
  FILE_DISPOSITION_INFO plain{};
  plain.DeleteFile = TRUE;
  if (SetFileInformationByHandle(file, FileDispositionInfo, &plain, sizeof(plain))) return ERROR_SUCCESS;
  const DWORD refused = GetLastError();
  if (refused != ERROR_ACCESS_DENIED) return refused;
  // Read-only, where Windows (before 10 1809) cannot ignore it: clear the
  // attribute on the same object (no name is resolved), then delete it.
  const File writable(ReOpenFile(file, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));
  FILE_BASIC_INFO basic{};
  if (!writable.valid() || !GetFileInformationByHandleEx(writable.value, FileBasicInfo, &basic, sizeof(basic)) ||
      !(basic.FileAttributes & FILE_ATTRIBUTE_READONLY)) return refused;
  basic.FileAttributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
  if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  basic.CreationTime.QuadPart = basic.LastAccessTime.QuadPart = 0;  // 0: unchanged
  basic.LastWriteTime.QuadPart = basic.ChangeTime.QuadPart = 0;
  if (!SetFileInformationByHandle(writable.value, FileBasicInfo, &basic, sizeof(basic))) return refused;
  return SetFileInformationByHandle(file, FileDispositionInfo, &plain, sizeof(plain)) ? ERROR_SUCCESS : GetLastError();
}

// What the pinned `file` is: a directory, a transport (a plain or AF_UNIX
// file with one name), or a link (any other reparse point, or a second
// hard link) that the removal refuses.
inline DWORD Kind(HANDLE file, bool* directory, bool* link) {
  *directory = false;
  *link = false;
  FILE_ATTRIBUTE_TAG_INFO tag{};
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof(tag)) ||
      !GetFileInformationByHandle(file, &information)) return GetLastError();
  *directory = (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    *link = *directory || tag.ReparseTag != kAfUnixReparseTag;
  }
  if (!*directory && information.nNumberOfLinks != 1) *link = true;
  return *link ? ERROR_REPARSE_POINT_ENCOUNTERED : ERROR_SUCCESS;
}

// Whether two handles name one object: its volume and 128-bit file id
// (FILE_ID_INFO; ReFS ids do not fit the 64-bit file index), or, where the
// file system or Windows does not answer FileIdInfo, its volume and 64-bit
// file index.
inline bool Same(HANDLE first, HANDLE second) {
  FILE_ID_INFO a_id{}, b_id{};
  if (GetFileInformationByHandleEx(first, FileIdInfo, &a_id, sizeof(a_id)) &&
      GetFileInformationByHandleEx(second, FileIdInfo, &b_id, sizeof(b_id))) {
    return a_id.VolumeSerialNumber == b_id.VolumeSerialNumber &&
           std::memcmp(&a_id.FileId, &b_id.FileId, sizeof(a_id.FileId)) == 0;
  }
  BY_HANDLE_FILE_INFORMATION a{}, b{};
  return GetFileInformationByHandle(first, &a) && GetFileInformationByHandle(second, &b) &&
         a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh &&
         a.nFileIndexLow == b.nFileIndexLow;
}

// Where a removal stopped, for the session's log and the Windows test.
inline void Stopped(const char** stage, const char* where) {
  if (stage) *stage = where;
}

// Removes everything in the pinned `directory`, then the directory. Each
// subdirectory is emptied and deleted, and its handles closed, before the
// next entry: nothing of it is open when its parent is deleted.
inline DWORD RemoveTree(HANDLE directory, unsigned depth, size_t* budget, bool* link, const char** stage) {
  std::vector<std::wstring> names;
  DWORD status = Entries(directory, *budget, &names);
  if (status != ERROR_SUCCESS) return Stopped(stage, "list"), status;
  *budget -= names.size();
  for (const auto& name : names) {
    File child;
    status = OpenChild(directory, name, &child);
    if (status == ERROR_FILE_NOT_FOUND) continue;  // gone since it was listed
    if (status != ERROR_SUCCESS) return Stopped(stage, "open"), status;
    bool is_directory = false;
    status = Kind(child.value, &is_directory, link);
    if (status != ERROR_SUCCESS) return Stopped(stage, *link ? "link" : "kind"), status;
    if (!is_directory) {
      status = Delete(child.value);
      if (status != ERROR_SUCCESS) return Stopped(stage, "delete a file"), status;
      continue;
    }
    if (depth == 0) return Stopped(stage, "depth"), ERROR_NOT_ENOUGH_QUOTA;
    // The directory again, by its one name in the pinned parent (a link is
    // never followed), now able to list it: the same object, still a plain
    // directory, or the removal stops.
    File listing;
    status = OpenChild(directory, name, &listing, kListAccess);
    if (status != ERROR_SUCCESS) return Stopped(stage, "open a directory to list"), status;
    if (!Same(child.value, listing.value)) return Stopped(stage, "a directory replaced"), ERROR_FILE_INVALID;
    child.Close();
    status = RemoveTree(listing.value, depth - 1, budget, link, stage);
    if (status != ERROR_SUCCESS) return status;
  }
  status = Delete(directory);
  if (status != ERROR_SUCCESS) Stopped(stage, "delete a directory");
  return status;
}

}  // namespace remove_internal

// Removes the transport directory at `path` and everything in it, for a
// directory the session refused (abstract_transport.h PrepareDirectory).
// The directory is pinned, and every entry is opened relative to its pinned
// parent without following a link. Transports (AF_UNIX socket files), plain
// files and plain directories are removed; a reparse point of any other kind
// or a file with a second hard link, at the path or in it, stops the removal
// with *link set (the rest is left as it is), as do more than kRemoveDepth
// levels or kRemoveEntries entries (ERROR_NOT_ENOUGH_QUOTA). 0 if nothing is
// left at `path`, including when nothing was there; otherwise `stage`, if
// given, names the step that stopped it.
inline DWORD Remove(const std::wstring& path, bool* link, const char** stage = nullptr) {
  *link = false;
  remove_internal::Stopped(stage, nullptr);
  remove_internal::File directory(CreateFileW(path.c_str(), DELETE | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES |
      SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!directory.valid()) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
    return remove_internal::Stopped(stage, "open the directory"), error;
  }
  bool is_directory = false;
  DWORD status = remove_internal::Kind(directory.value, &is_directory, link);
  if (status != ERROR_SUCCESS) return remove_internal::Stopped(stage, *link ? "link" : "kind"), status;
  // A file in the directory's place, with one name, is removed as well.
  if (!is_directory) {
    status = remove_internal::Delete(directory.value);
    if (status != ERROR_SUCCESS) remove_internal::Stopped(stage, "delete a file");
    return status;
  }
  size_t budget = kRemoveEntries;
  return remove_internal::RemoveTree(directory.value, kRemoveDepth, &budget, link, stage);
}

// Bound of the protected parent's entries that RemoveAll lists: the desktop
// users' <SID> directories and the environments' transport directories.
inline constexpr size_t kParentEntries = 4096;

// Removes every transport directory (IsDirectoryName) in the protected
// parent at `parent`, as uninstall-service does once both services have
// stopped: nothing else in the parent (the desktop users' <SID> directories,
// which uninstall retains) is opened. The parent is pinned without following
// a link and must be a plain directory owned by SYSTEM or Administrators, as
// the session creates it; each transport directory is opened by its one name
// in the pinned parent and removed as Remove removes one (a link in it stops
// that one with *link set, and the others are still removed). 0 if none is
// left, including when there is no parent; otherwise the first failure, with
// `stage` naming its step. `removed`, if given, counts the directories
// removed.
inline DWORD RemoveAll(const std::wstring& parent, size_t* removed, bool* link, const char** stage = nullptr) {
  using namespace remove_internal;
  *link = false;
  if (removed) *removed = 0;
  Stopped(stage, nullptr);
  const File pinned(CreateFileW(parent.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!pinned.valid()) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return ERROR_SUCCESS;
    return Stopped(stage, "open the parent"), error;
  }
  bool is_directory = false, parent_link = false;
  DWORD status = Kind(pinned.value, &is_directory, &parent_link);
  if (status != ERROR_SUCCESS || !is_directory) {
    *link = parent_link;
    return Stopped(stage, parent_link ? "the parent is a link" : "the parent is not a directory"),
           status != ERROR_SUCCESS ? status : ERROR_DIRECTORY;
  }
  PSID owner = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  status = GetSecurityInfo(pinned.value, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr,
                           nullptr, &descriptor);
  const bool trusted = status == ERROR_SUCCESS && Trusted(owner, nullptr);
  if (descriptor) LocalFree(descriptor);
  if (status != ERROR_SUCCESS) return Stopped(stage, "read the parent's owner"), status;
  if (!trusted) return Stopped(stage, "the parent's owner"), ERROR_ACCESS_DENIED;
  std::vector<std::wstring> names;
  status = Entries(pinned.value, kParentEntries, &names);
  if (status != ERROR_SUCCESS) return Stopped(stage, "list the parent"), status;
  DWORD first = ERROR_SUCCESS;
  for (const auto& name : names) {
    if (!IsDirectoryName(name)) continue;
    const char* failed = nullptr;
    bool found_link = false;
    File directory;
    status = OpenChild(pinned.value, name, &directory, kListAccess);
    if (status == ERROR_FILE_NOT_FOUND) continue;  // gone since it was listed
    if (status != ERROR_SUCCESS) {
      failed = "open a transport directory";
    } else if ((status = Kind(directory.value, &is_directory, &found_link)) != ERROR_SUCCESS) {
      failed = found_link ? "link" : "kind";
    } else if (!is_directory) {
      status = Delete(directory.value);
      if (status != ERROR_SUCCESS) failed = "delete a file";
    } else {
      size_t budget = kRemoveEntries;
      status = RemoveTree(directory.value, kRemoveDepth, &budget, &found_link, &failed);
    }
    if (status == ERROR_SUCCESS) {
      if (removed) ++*removed;
      continue;
    }
    if (found_link) *link = true;
    if (first == ERROR_SUCCESS) {
      first = status;
      Stopped(stage, failed);
    }
  }
  return first;
}

}  // namespace gesher::abstract_transport
