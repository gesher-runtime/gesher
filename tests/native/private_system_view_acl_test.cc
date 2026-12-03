// SPDX-License-Identifier: Apache-2.0
// Isolated NTFS ACL controls for the real private-system-view verifier.
// This does not qualify a complete installed runtime or private-account launch.
#include "../../compat/usb_storage/private_system_view.cc"
#include <cstdio>
#include <stdexcept>

using namespace gesher::usb_storage;
namespace {
void RequireAcl(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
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
  RequireAcl(argc <= 2 && (mode == L"--all" || mode == L"--trusted-installer" ||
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
  {
    auto directory = OpenAcl(root);
    VerifyCase("trusted-source", directory->file, private_sid, server_sid, true, true);
    VerifyCase("private-output-stays-system-owned", directory->file, private_sid, server_sid, false, false);
  }
  if (mode == L"--all" || mode == L"--negative-controls") {
    const auto path = root + L"\\effective-world-writer";
    tree.Create(path, trusted + L"(A;;0x2;;;WD)");
    auto directory = OpenAcl(path);
    RequireAcl(ActualAce(directory->file, WinWorldSid, 0, INHERIT_ONLY_ACE), "real effective foreign writer exists");
    VerifyCase("effective-foreign-writer-denied", directory->file, private_sid, server_sid, true, false);
    const auto parent = root + L"\\inherited-writer", child = parent + L"\\child";
    tree.Create(parent, trusted + L"(A;OICIIO;0x2;;;WD)");
    tree.Create(child, L"O:BAG:BA");  // Explicit trusted owner, parent DACL inherited by Windows.
    auto inherited = OpenAcl(child);
    RequireAcl(ActualAce(inherited->file, WinWorldSid, INHERITED_ACE, INHERIT_ONLY_ACE),
        "Windows materialized the inherited template as an effective child write grant");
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
} catch (const std::exception& failure) {
  std::fprintf(stderr, "System-view ACL fixture: %s (Windows error %lu)\n", failure.what(), GetLastError()); return 1;
} catch (const Failure& failure) {
  std::fprintf(stderr, "System-view ACL fixture setup: %lu\n", failure.code); return 1;
}
