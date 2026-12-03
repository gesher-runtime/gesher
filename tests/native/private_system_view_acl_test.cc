// SPDX-License-Identifier: Apache-2.0
// Isolated NTFS ACL controls for the real private-system-view verifier.
// This does not qualify a complete installed runtime or private-account launch.
#include "../../compat/usb_storage/private_system_view.cc"
#include <cstdio>
#include <stdexcept>

using namespace gesher::usb_storage;
namespace {
struct AclFixtureFailure : std::runtime_error {
  DWORD code;
  AclFixtureFailure(const char* message, DWORD error) : std::runtime_error(message), code(error) {}
};
void RequireAcl(bool value, const char* message) {
  if (!value) throw AclFixtureFailure(message, GetLastError());
}
struct AclTree {
  std::vector<std::wstring> created;
  ~AclTree() { for (auto it = created.rbegin(); it != created.rend(); ++it) RemoveDirectoryW(it->c_str()); }
  void Create(const std::wstring& path, const std::wstring& policy) {
    Local descriptor;
    RequireAcl(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1,
        reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data), nullptr), "parse isolated ACL fixture");
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.data, FALSE};
    RequireAcl(CreateDirectoryW(path.c_str(), &attributes), "create exclusive ACL fixture directory");
    created.push_back(path);
  }
};
std::unique_ptr<Owned> OpenAcl(const std::wstring& path) {
  auto result = std::make_unique<Owned>();
  result->file = CreateFileW(path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  RequireAcl(result->file != INVALID_HANDLE_VALUE, "open actual ACL fixture");
  return result;
}
bool ActualAce(HANDLE file, WELL_KNOWN_SID_TYPE who, BYTE required, BYTE forbidden, PSID exact = nullptr) {
  PACL acl = nullptr; Local descriptor;
  RequireAcl(GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
      &acl, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data)) == ERROR_SUCCESS && acl,
      "query actual NTFS DACL");
  for (DWORD i = 0; i < acl->AceCount; ++i) {
    void* pointer = nullptr; RequireAcl(GetAce(acl, i, &pointer), "inspect actual NTFS ACE");
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(pointer);
    if (ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
        (ace->Header.AceFlags & required) == required && !(ace->Header.AceFlags & forbidden) &&
        (ace->Mask & (FILE_WRITE_DATA | GENERIC_ALL)) &&
        (exact ? EqualSid(const_cast<DWORD*>(&ace->SidStart), exact) :
                 IsWellKnownSid(const_cast<DWORD*>(&ace->SidStart), who))) return true;
  }
  return false;
}
std::unique_ptr<Owned> RestrictedQueryToken() {
  auto primary = std::make_unique<Owned>();
  RequireAcl(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &primary->file), "query fixture token");
  DWORD bytes = 0;
  GetTokenInformation(primary->file, TokenPrivileges, nullptr, 0, &bytes);
  RequireAcl(bytes >= sizeof(TOKEN_PRIVILEGES), "size token privilege inventory");
  std::vector<BYTE> privileges(bytes);
  RequireAcl(GetTokenInformation(primary->file, TokenPrivileges, privileges.data(), bytes, &bytes), "read token privileges");
  const auto* inventory = reinterpret_cast<const TOKEN_PRIVILEGES*>(privileges.data());
  BYTE world[SECURITY_MAX_SID_SIZE]{}; DWORD sid_bytes = sizeof(world);
  RequireAcl(CreateWellKnownSid(WinWorldSid, nullptr, world, &sid_bytes), "create World restriction SID");
  SID_AND_ATTRIBUTES restriction{world, 0};
  auto restricted = std::make_unique<Owned>();
  // Remove every privilege from this disposable clone, including change-notify.
  // The additional restricting SID makes both access-check passes require World;
  // the process token and thread identity are never changed or impersonated.
  RequireAcl(CreateRestrictedToken(primary->file, 0, 0, nullptr, inventory->PrivilegeCount,
      const_cast<LUID_AND_ATTRIBUTES*>(inventory->Privileges), 1, &restriction, &restricted->file),
      "create privilege-free restricted access-check token");
  RequireAcl(IsTokenRestricted(restricted->file), "actual query token is restricted");
  auto query = std::make_unique<Owned>();
  RequireAcl(DuplicateTokenEx(restricted->file, TOKEN_QUERY, nullptr, SecurityIdentification,
      TokenImpersonation, &query->file), "retain only identification query rights");
  TOKEN_PRIVILEGES none{}; bytes = sizeof(none);
  RequireAcl(GetTokenInformation(query->file, TokenPrivileges, &none, bytes, &bytes) && none.PrivilegeCount == 0,
      "query token has no privileges");
  return query;
}
void FileAddAccess(const char* name, HANDLE file, HANDLE query, bool expected) {
  Local descriptor;
  RequireAcl(GetSecurityInfo(file, SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      nullptr, nullptr, nullptr, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data)) == ERROR_SUCCESS,
      "query complete actual descriptor for kernel AccessCheck");
  GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
  alignas(PRIVILEGE_SET) BYTE privileges[1024]{};
  DWORD privilege_bytes = sizeof(privileges), granted = 0; BOOL allowed = FALSE;
  RequireAcl(AccessCheck(descriptor.data, query, FILE_ADD_FILE, &mapping,
      reinterpret_cast<PRIVILEGE_SET*>(privileges), &privilege_bytes, &granted, &allowed), "kernel file-add AccessCheck");
  std::printf("System-view kernel AccessCheck %s: allowed=%d granted=%lu\n", name, allowed != FALSE, granted);
  RequireAcl((allowed != FALSE) == expected && ((granted & FILE_ADD_FILE) != 0) == expected,
      "kernel effective write access disagrees with the IO/effective ACE premise");
}
void VerifyCase(const char* name, HANDLE file, PSID private_sid, PSID server_sid, bool source, bool allowed) {
  if (source) {
    PSID owner = nullptr; Local descriptor;
    RequireAcl(GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr,
        nullptr, nullptr, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.data)) == ERROR_SUCCESS && owner &&
        (IsWellKnownSid(owner, WinLocalSystemSid) || IsWellKnownSid(owner, WinBuiltinAdministratorsSid)),
        "source ACL control must have a real trusted owner, not fail on ownership");
  }
  DWORD status = ERROR_SUCCESS; const char* stage = nullptr;
  try { Verify(file, private_sid, server_sid, source, false, &stage); }
  catch (const Failure& failure) { status = failure.code; }
  std::printf("System-view ACL %s: status=%lu stage=%s\n", name, status, stage ? stage : "none");
  RequireAcl(allowed ? status == ERROR_SUCCESS : status == ERROR_ACCESS_DENIED,
      "production verifier disagrees with the actual ACL contract");
}
}

int wmain(int argc, wchar_t** argv) try {
  const std::wstring_view mode = argc == 2 ? argv[1] : L"--all";
  RequireAcl(argc <= 2 && (mode == L"--all" || mode == L"--trusted-installer" || mode == L"--inherit-only" ||
      mode == L"--negative-controls"), "choose a fixed ACL contract group");
  // No token privileges are enabled or altered. The elevated Windows runner
  // can assign its existing Administrators owner to its own new fixture.
  wchar_t temporary[MAX_PATH]{};
  RequireAcl(GetTempPathW(MAX_PATH, temporary), "get isolated fixture parent");
  const std::wstring root = std::wstring(temporary) + L"gesher-source-acl-" +
      std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  const std::wstring trusted = L"O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  AclTree tree; tree.Create(root, trusted);
  Local private_text, server_text;
  RequireAcl(ConvertStringSidToSidW(L"S-1-5-21-100-200-300-400", reinterpret_cast<PSID*>(&private_text.data)) &&
      ConvertStringSidToSidW(L"S-1-15-2-100-200-300-400-500-600-700", reinterpret_cast<PSID*>(&server_text.data)),
      "create isolated verifier principals");
  const PSID private_sid = private_text.data, server_sid = server_text.data;
  const auto query = RestrictedQueryToken();
  {
    auto directory = OpenAcl(root);
    VerifyCase("trusted-source", directory->file, private_sid, server_sid, true, true);
    VerifyCase("private-output-stays-system-owned", directory->file, private_sid, server_sid, false, false);
  }
  {
    const auto path = root + L"\\generation-enumeration";
    tree.Create(path, trusted);
    auto pin = std::make_unique<Owned>();
    pin->file = CreateFileW(path.c_str(), FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    RequireAcl(pin->file != INVALID_HANDLE_VALUE, "retain actual all-access generation pin without delete sharing");
    BoundGenerations(path);
    auto deletion = std::make_unique<Owned>();
    deletion->file = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    const DWORD delete_error = GetLastError();
    RequireAcl(deletion->file == INVALID_HANDLE_VALUE && delete_error == ERROR_SHARING_VIOLATION,
        "generation pin still rejects a concurrent DELETE open");
    const auto renamed = root + L"\\renamed-generation";
    const BOOL moved = MoveFileExW(path.c_str(), renamed.c_str(), 0);
    const DWORD move_error = GetLastError();
    if (moved) tree.created.push_back(renamed);
    RequireAcl(!moved && move_error == ERROR_SHARING_VIOLATION,
        "generation pin still rejects an actual rename");
    std::puts("System-view generations: read-only enumeration succeeded; retained pin denied DELETE and rename");
  }
  if (mode == L"--all" || mode == L"--inherit-only") {
    const auto creator = root + L"\\creator-owner-template";
    tree.Create(creator, trusted + L"(A;OICIIO;GA;;;CO)");
    auto directory = OpenAcl(creator);
    RequireAcl(ActualAce(directory->file, WinCreatorOwnerSid, INHERIT_ONLY_ACE, 0),
        "Windows retained the real CreatorOwner inheritance-only mutation template");
    FileAddAccess("creator-owner-template", directory->file, query->file, false);
    VerifyCase("inherit-only-creator-owner", directory->file, private_sid, server_sid, true, true);
    const auto world = root + L"\\world-template";
    tree.Create(world, trusted + L"(A;OICIIO;0x2;;;WD)");
    auto world_directory = OpenAcl(world);
    RequireAcl(ActualAce(world_directory->file, WinWorldSid, INHERIT_ONLY_ACE, 0), "Windows retained World's IO template");
    FileAddAccess("world-template", world_directory->file, query->file, false);
    VerifyCase("inherit-only-world-template", world_directory->file, private_sid, server_sid, true, true);
  }
  if (mode == L"--all" || mode == L"--negative-controls" || mode == L"--inherit-only") {
    const auto path = root + L"\\effective-world-writer";
    tree.Create(path, trusted + L"(A;;0x2;;;WD)");
    auto directory = OpenAcl(path);
    RequireAcl(ActualAce(directory->file, WinWorldSid, 0, INHERIT_ONLY_ACE), "real effective foreign writer exists");
    FileAddAccess("effective-world-writer", directory->file, query->file, true);
    VerifyCase("effective-foreign-writer-denied", directory->file, private_sid, server_sid, true, false);
    const auto parent = root + L"\\inherited-writer", child = parent + L"\\child";
    tree.Create(parent, trusted + L"(A;OICIIO;0x2;;;WD)");
    tree.Create(child, L"O:BAG:BA");  // Explicit trusted owner, parent DACL inherited by Windows.
    auto inherited = OpenAcl(child);
    RequireAcl(ActualAce(inherited->file, WinWorldSid, INHERITED_ACE, INHERIT_ONLY_ACE),
        "Windows materialized the inherited template as an effective child write grant");
    FileAddAccess("effective-inherited-world-writer", inherited->file, query->file, true);
    VerifyCase("effective-inherited-writer-denied", inherited->file, private_sid, server_sid, true, false);
    const auto fake = root + L"\\nearby-service-writer";
    tree.Create(fake, trusted + L"(A;OICI;FA;;;S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478465)");
    auto service = OpenAcl(fake);
    Local expected;
    RequireAcl(ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478465",
        reinterpret_cast<PSID*>(&expected.data)) && ActualAce(service->file, WinNullSid, 0, INHERIT_ONLY_ACE, expected.data),
        "real DACL retained the nearby fake service's effective mutation ACE");
    VerifyCase("nearby-service-sid-denied", service->file, private_sid, server_sid, true, false);
  }
  if (mode == L"--all" || mode == L"--trusted-installer") {
    const auto path = root + L"\\trusted-installer-writer";
    tree.Create(path, trusted + L"(A;OICI;FA;;;S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464)");
    auto directory = OpenAcl(path);
    Local expected;
    RequireAcl(ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
        reinterpret_cast<PSID*>(&expected.data)) && ActualAce(directory->file, WinNullSid, 0, INHERIT_ONLY_ACE, expected.data),
        "real DACL retained TrustedInstaller's effective mutation ACE");
    VerifyCase("machine-installer-source-writer", directory->file, private_sid, server_sid, true, true);
  }
  std::puts("System-view ACL selected NTFS contract group passed");
  return 0;
} catch (const AclFixtureFailure& failure) {
  std::fprintf(stderr, "System-view ACL fixture: %s (Windows error %lu)\n", failure.what(), failure.code); return 1;
} catch (const std::exception& failure) {
  std::fprintf(stderr, "System-view ACL fixture: %s (Windows error %lu)\n", failure.what(), GetLastError()); return 1;
} catch (const Failure& failure) {
  std::fprintf(stderr, "System-view ACL fixture setup: %lu\n", failure.code); return 1;
}
