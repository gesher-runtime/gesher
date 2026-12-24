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
// refuses one owned by anyone but SYSTEM or Administrators or granting anyone
// else. binderd checks the same before it binds anything there (Problem).
// No AppContainer, package or other account is granted the directory or, by
// inheritance, a transport in it: no application can open or connect to a
// transport file, and none ever held a handle to the directory. The broker connects a client's socket to a
// transport itself, with its own token (abstract_native.h Table::Connect);
// the application listens and accepts on its own socket, which needs no
// access to the file.
//
// binderd uses a directory only if it is a real directory (no reparse point)
// whose owner is SYSTEM, Administrators or the broker's account and whose DACL
// is protected and grants those three only (and OWNER RIGHTS no more than
// READ_CONTROL, as PrivateDirectory accepts); anything else is refused, not
// repaired, since only an administrator could have put it in the protected
// parent.
//
// Header-only, Win32: binderd and a Windows host test include it unchanged
// (cl /std:c++17 /W4 /WX, and llvm-mingw -Werror).

#include <windows.h>
#include <aclapi.h>

#include <string>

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

}  // namespace gesher::abstract_transport
