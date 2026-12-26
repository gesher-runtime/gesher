// Actual Windows primitives used by the production migration, without private
// service enrollment. Full distinct-identity migration remains installed QA.
#include "../../compat/usb_storage/private_data_migration.cc"
#include <cstdio>
using namespace gesher::usb_storage;
const char* primitive_phase = "DPAPI rewrap";
namespace {
void Check(bool ok, const char* message) { if (!ok) { std::fprintf(stderr, "%s (%lu)\n", message, GetLastError()); std::exit(1); } }
Handle File(const std::wstring& path, DWORD access, DWORD share, DWORD create = OPEN_EXISTING, DWORD flags = 0) {
  Handle file(CreateFileW(path.c_str(), access, share, nullptr, create, flags, nullptr)); Check(file.value != INVALID_HANDLE_VALUE, "open"); return file;
}
void Put(const std::wstring& path, const std::vector<BYTE>& bytes) { auto file = File(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS); Write(file.value, bytes); }
void PutEa(const std::wstring& path, DWORD flags = 0) {
  auto file = File(path, GENERIC_READ | GENERIC_WRITE, 0, OPEN_EXISTING, flags);
  const char name[] = "GESHER.USER.XATTR", value[] = "private-xattr";
  std::vector<BYTE> bytes(8 + sizeof(name) + sizeof(value)); bytes[5] = sizeof(name) - 1;
  const USHORT size = sizeof(value); std::memcpy(bytes.data() + 6, &size, 2); std::memcpy(bytes.data() + 8, name, sizeof(name)); std::memcpy(bytes.data() + 8 + sizeof(name), value, sizeof(value));
  using Set = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG); auto set = reinterpret_cast<Set>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetEaFile")); IO_STATUS_BLOCK io{};
  Check(set && set(file.value, &io, bytes.data(), static_cast<ULONG>(bytes.size())) >= 0, "real EA setup"); Check(!Eas(file.value).empty(), "real EA exists");
}
void CheckSourceResume(const std::wstring& base, HANDLE token) {
  const auto source = base + L"-original", replacement = base + L"-replacement", path = base + L".journal";
  Check(CreateDirectoryW(source.c_str(), nullptr) && CreateDirectoryW(replacement.c_str(), nullptr), "resume roots");
  const auto leaf = source + L"\\record", other = replacement + L"\\record";
  Put(leaf, {1}); Put(other, {1});
  Check(SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_READONLY), "replacement marker");
  {
    auto root = File(source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto replaced = File(replacement, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto journal = File(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_NEW);
    const char* stage = "";
    PrivateDataMigration migration;
    migration.desktop_token = token;
    migration.diagnostic_stage = &stage;
    Journal state;
    bool inspected = false;
    const auto intent = [&](HANDLE parent, std::wstring_view name, std::wstring_view) {
      inspected = true;
      Handle metadata(Open(parent, name, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, FILE_OPEN, false, 0));
      ClearReadOnly(metadata.value);
      return false;
    };
    const auto scan = [&](HANDLE directory, bool fresh) {
      inspected = false;
      try {
        const auto nodes = InventoryMigrationSource(migration, directory, journal.value, state, fresh, intent);
        Check(nodes.size() == 2, "resume source contains one file");
        return DWORD(ERROR_SUCCESS);
      } catch (const Failure& failure) { return failure.code; }
    };
    Check(scan(root.value, true) == ERROR_SUCCESS && inspected, "fresh source inventory");
    const auto original = ReadSmall(journal.value);
    Check(original.size() == sizeof(state), "durable source journal");
    std::memcpy(&state, original.data(), sizeof(state));
    Check(state.version == 2 && state.phase == 1 && Same(state.source, Id(root.value)), "source journal binding");
    Check(scan(root.value, false) == ERROR_SUCCESS && inspected, "unchanged source resumes");
    Check(scan(replaced.value, false) == ERROR_RETRY && !inspected &&
        !std::strcmp(stage, "data.private-migration.source-root-mismatch"), "reject replacement before metadata callback");
    const DWORD attributes = GetFileAttributesW(other.c_str());
    Check(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY), "replacement kept read-only");
    const auto rewrite = [&](BYTE value) {
      auto file = File(leaf, GENERIC_READ | GENERIC_WRITE, 0);
      Write(file.value, {&value, 1});
    };
    rewrite(2);
    Check(scan(root.value, false) == ERROR_RETRY && inspected &&
        !std::strcmp(stage, "data.private-migration.source-inventory-mismatch"), "reject changed contents");
    Check(ReadSmall(journal.value) == original && !std::memcmp(&state, original.data(), sizeof(state)),
        "failed resume never advances or replaces journal");
    rewrite(1);
    Check(scan(root.value, false) == ERROR_SUCCESS, "original source can still resume");
  }
  Check(SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_NORMAL), "clear replacement marker");
  Check(DeleteFileW(other.c_str()) && DeleteFileW(leaf.c_str()) && DeleteFileW(path.c_str()), "delete resume files");
  Check(RemoveDirectoryW(source.c_str()) && RemoveDirectoryW(replacement.c_str()), "delete resume roots");
}
std::vector<std::wstring> Names(const std::wstring& directory) {
  auto handle = File(directory, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  return Children(handle.value);
}
Journal ReadJournal(HANDLE file) {
  const auto bytes = ReadSmall(file); Journal state; Check(bytes.size() == sizeof(state), "journal size");
  std::memcpy(&state, bytes.data(), sizeof(state)); return state;
}
// Lets this (administrator) test create SYSTEM-owned objects as the service does.
bool RestorePrivilege(bool enable) {
  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &raw)) return false;
  Handle token(raw); TOKEN_PRIVILEGES privileges{1, {{{0, 0}, enable ? DWORD(SE_PRIVILEGE_ENABLED) : DWORD(0)}}};
  if (!LookupPrivilegeValueW(nullptr, L"SeRestorePrivilege", &privileges.Privileges[0].Luid)) return false;
  return AdjustTokenPrivileges(token.value, FALSE, &privileges, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
}
// Replaces a directory's DACL (protected); false when Windows refuses. Owner
// rights may not cover WRITE_DAC once only SYSTEM is granted (the CI runner's
// directories are owned by a group whose implicit rights do not apply), so a
// denied open is retried with SeRestorePrivilege, which this (administrator)
// test holds, as the restore step needs.
bool Restrict(const std::wstring& path, const wchar_t* sddl) {
  Local descriptor; PACL acl = nullptr; BOOL present = FALSE, defaulted = FALSE;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr) ||
      !GetSecurityDescriptorDacl(descriptor.value, &present, &acl, &defaulted) || !present) return false;
  const auto open = [&] {
    return CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  };
  Handle directory(open());
  if (directory.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && RestorePrivilege(true)) {
    directory.value = open();
    RestorePrivilege(false);
  }
  return directory.value != INVALID_HANDLE_VALUE && SetSecurityInfo(directory.value, SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS;
}
// Wine does not enforce directory permissions, so a denied reader cannot be
// tested there; on Windows a permission that is not enforced is a failure.
bool UnderWine() { return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr; }
// Only SYSTEM may read it: this (non-service) test process is denied the listing.
constexpr wchar_t kSystemOnly[] = L"D:P(A;OICI;FA;;;SY)";
constexpr wchar_t kEveryone[] = L"D:P(A;OICI;FA;;;WD)";
// A first migration that finds the protected target already present (ADR 0101):
// an empty directory is adopted by identity, anything in it is a conflict that
// changes nothing, and the adopted directory survives an interrupted copy.
void CheckExistingTarget(const std::wstring& base, HANDLE token) {
  primitive_phase = "existing protected target";
  const auto parent = base + L"-target-parent", target = parent + L"\\data";
  Check(CreateDirectoryW(parent.c_str(), nullptr), "target parent");
  auto pinned = File(parent, FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | FILE_ADD_FILE | FILE_READ_ATTRIBUTES | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  const char* stage = "";
  int verified = 0;
  const auto verify = [&](HANDLE) { ++verified; };
  const auto inspect = [&](const std::function<void(HANDLE)>& check, FILE_ID_INFO* id) {
    try { *id = ExistingTarget(pinned.value, L"data", check, &stage); return DWORD(ERROR_SUCCESS); }
    catch (const Failure& failure) { return failure.code; }
  };
  FILE_ID_INFO id{};
  Check(inspect(verify, &id) == ERROR_SUCCESS && Zero(id) && verified == 0 &&
      !std::strcmp(stage, "data.private-migration.target-existing"), "absent target is not adopted");
  Check(CreateDirectoryW(target.c_str(), nullptr), "empty target");
  FILE_ID_INFO expected{};
  { auto directory = File(target, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS); expected = Id(directory.value); }
  Check(inspect(verify, &id) == ERROR_SUCCESS && Same(id, expected) && verified == 1, "empty, verified target adopted by identity");
  Check(inspect([](HANDLE) { throw Failure{ERROR_ACCESS_DENIED}; }, &id) == ERROR_ACCESS_DENIED &&
      !std::strcmp(stage, "data.private-migration.target-existing-security"), "an untrusted empty target is refused at its security check");
  // Any content: the conflict stage, ERROR_ALREADY_EXISTS, and nothing changes.
  const std::vector<BYTE> content{7, 8, 9};
  Put(target + L"\\app.db", content);
  Check(inspect(verify, &id) == ERROR_ALREADY_EXISTS && !std::strcmp(stage, "data.private-migration.target-conflict"),
      "target with a child is a conflict");
  {
    auto file = File(target + L"\\app.db", GENERIC_READ, FILE_SHARE_READ);
    Check(ReadSmall(file.value) == content && Names(target) == std::vector<std::wstring>{L"app.db"}, "conflict leaves the target unchanged");
  }
  Check(DeleteFileW((target + L"\\app.db").c_str()), "remove child");
  Check(CreateDirectoryW((target + L"\\user_de").c_str(), nullptr), "empty child directory");
  Check(inspect(verify, &id) == ERROR_ALREADY_EXISTS && !std::strcmp(stage, "data.private-migration.target-conflict"),
      "target with only an empty child directory is a conflict");
  Check(RemoveDirectoryW((target + L"\\user_de").c_str()), "remove child directory");
  PutEa(target, FILE_FLAG_BACKUP_SEMANTICS);
  Check(inspect(verify, &id) == ERROR_ALREADY_EXISTS && !std::strcmp(stage, "data.private-migration.target-conflict"),
      "target with only an extended attribute is a conflict");
  { auto directory = File(target, GENERIC_READ | GENERIC_WRITE, 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    Check(!Eas(directory.value).empty(), "conflict keeps the extended attribute"); EraseEas(directory.value); }
  Check(inspect(verify, &id) == ERROR_SUCCESS && Same(id, expected), "target empty again after the attribute is removed");
  Put(target + L":gesher-note", content);
  Check(inspect(verify, &id) == ERROR_ALREADY_EXISTS && !std::strcmp(stage, "data.private-migration.target-conflict"),
      "target with only an alternate stream is a conflict");
  Check(DeleteFileW((target + L":gesher-note").c_str()), "remove target stream");
  // An EFS-encrypted empty target would encrypt every copied file for its creator.
  if (EncryptFileW(target.c_str()) && (GetFileAttributesW(target.c_str()) & FILE_ATTRIBUTE_ENCRYPTED)) {
    Check(inspect(verify, &id) == ERROR_FILE_ENCRYPTED && !std::strcmp(stage, "data.private-migration.target-existing-encrypted"),
        "an encrypted empty target is refused");
    Check(DecryptFileW(target.c_str(), 0), "decrypt target");
    std::puts("existing target: EFS-encrypted empty target refused");
  } else {
    std::puts("existing target: EFS case skipped (EFS unavailable here)");
  }
  Check(RemoveDirectoryW(target.c_str()), "remove empty target");
  Put(target, content);
  Check(inspect(verify, &id) == ERROR_DIRECTORY && !std::strcmp(stage, "data.private-migration.target-existing"),
      "a file at the target is refused before the conflict stage");
  Check(DeleteFileW(target.c_str()), "remove target file");
  // A target with data whose permissions deny the reader cannot be told empty
  // or not: a distinct stage, before its security check, and nothing changes.
  Check(CreateDirectoryW(target.c_str(), nullptr), "unreadable target");
  Put(target + L"\\app.db", content);
  Check(Restrict(target, kSystemOnly), "deny the reader");
  verified = 0;
  const DWORD unreadable = inspect(verify, &id);
  if (unreadable == ERROR_ALREADY_EXISTS && UnderWine()) {
    std::puts("existing target: unreadable case skipped (Wine does not enforce directory permissions)");
  } else {
    Check(unreadable == ERROR_ACCESS_DENIED && verified == 0 && !std::strcmp(stage, "data.private-migration.target-existing-unreadable"),
        "a target the reader is denied is reported at its own stage, not adopted");
    std::puts("existing target: unreadable target reported at its own stage");
  }
  Check(Restrict(target, kEveryone), "restore the reader");
  Check(Names(target) == std::vector<std::wstring>{L"app.db"} && DeleteFileW((target + L"\\app.db").c_str()) &&
      RemoveDirectoryW(target.c_str()), "the unreadable target is unchanged");
  // A target being deleted (STATUS_DELETE_PENDING, reported as access denied)
  // is not an unreadable one: it fails at the stage of the step that looked.
  Check(CreateDirectoryW(target.c_str(), nullptr), "target to delete");
  {
    // The handle that keeps it pending has no DELETE access, so a later open
    // that does not share delete meets the pending deletion, not a sharing
    // violation.
    auto holding = File(target, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    {
      auto deleting = File(target, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
      FILE_DISPOSITION_INFO disposition{TRUE};
      Check(SetFileInformationByHandle(deleting.value, FileDispositionInfo, &disposition, sizeof(disposition)), "mark the target for deletion");
    }
    verified = 0;
    const DWORD pending = inspect(verify, &id);
    if (pending != ERROR_ACCESS_DENIED && UnderWine()) {
      std::puts("existing target: delete-pending case skipped (Wine reopens a directory marked for deletion)");
    } else {
      Check(pending == ERROR_ACCESS_DENIED && verified == 0 && !std::strcmp(stage, "data.private-migration.target-existing"),
          "a target being deleted keeps the stage of the step that looked, not the unreadable one");
      std::puts("existing target: target being deleted keeps its stage");
    }
  }
  Check(GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES, "the target marked for deletion is gone");
  std::puts("existing target: absent, empty (adopted), child, empty child directory, EA, stream, file, unreadable and being deleted passed");

  primitive_phase = "target after the old runtime stopped";
  // The second look, after the old runtime's processes are stopped, happens
  // whatever the first look found, and records what it finds now.
  const auto after_stop = [&](const FILE_ID_INFO& adopted, FILE_ID_INFO* found) {
    try { *found = TargetAfterStop(adopted, [&] { return ExistingTarget(pinned.value, L"data", verify, &stage); }, &stage); return DWORD(ERROR_SUCCESS); }
    catch (const Failure& failure) { return failure.code; }
  };
  const FILE_ID_INFO none{};
  Check(after_stop(none, &id) == ERROR_SUCCESS && Zero(id), "still no target after the stop");
  Check(CreateDirectoryW(target.c_str(), nullptr), "a target appears after the first look");
  { auto directory = File(target, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS); expected = Id(directory.value); }
  Check(after_stop(none, &id) == ERROR_SUCCESS && Same(id, expected) && !std::strcmp(stage, "data.private-migration.target-adopt"),
      "an empty target that appeared after the first look is recorded, not taken for a published generation");
  Check(after_stop(expected, &id) == ERROR_SUCCESS && Same(id, expected), "the adopted target is still the same after the stop");
  Put(target + L"\\app.db", content);
  Check(after_stop(none, &id) == ERROR_ALREADY_EXISTS && !std::strcmp(stage, "data.private-migration.target-conflict"),
      "data that appeared after the first look is a conflict");
  Check(after_stop(expected, &id) == ERROR_ALREADY_EXISTS && !std::strcmp(stage, "data.private-migration.target-conflict"),
      "data written into the adopted target before the stop is a conflict");
  Check(DeleteFileW((target + L"\\app.db").c_str()), "remove the data again");
  Check(CreateDirectoryW((parent + L"\\other").c_str(), nullptr) && RemoveDirectoryW(target.c_str()) &&
      MoveFileW((parent + L"\\other").c_str(), target.c_str()), "replace the target after the first look");
  Check(after_stop(expected, &id) == ERROR_NOT_SAME_OBJECT && !std::strcmp(stage, "data.private-migration.target-adopt"),
      "another directory than the adopted one is refused after the stop");
  Check(RemoveDirectoryW(target.c_str()), "the target disappears after the first look");
  Check(after_stop(expected, &id) == ERROR_SUCCESS && Zero(id), "a vanished adopted target is no longer recorded");
  std::puts("target after the stop: absent, appeared empty, same, data appeared, replaced and vanished passed");

  primitive_phase = "adopted target publication";
  const auto journal_path = parent + L"\\journal";
  auto journal = File(journal_path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_NEW);
  Check(CreateDirectoryW(target.c_str(), nullptr), "adopted target");
  { auto directory = File(target, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS); expected = Id(directory.value); }
  Journal state; state.phase = 2; state.target = expected; Save(journal.value, state);
  int sealed = 0;
  const auto destination = [&](bool* published) {
    return PublicationDestination(pinned.value, L"data", L"migration-stage", state, journal.value, nullptr,
        [&](HANDLE file) { Check(Same(Id(file), expected), "the adopted target itself is sealed"); ++sealed; }, published, &stage);
  };
  bool published = false;
  {
    auto chosen = destination(&published);
    Check(published && Same(Id(chosen.value), expected) && Same(ReadJournal(journal.value).target, expected) && sealed == 1,
        "the adopted target is sealed as the publication destination and stays journaled");
  }
  // Recopying into the adopted target after an interrupted copy (the
  // crash-and-retry recovery). Created objects carry the private descriptor
  // with a SYSTEM owner, which needs SeRestorePrivilege outside the service.
  const auto copier = User(token);
  Security security(reinterpret_cast<const TOKEN_USER*>(copier.data())->User.Sid);
  const auto private_objects = [&] {
    if (!RestorePrivilege(true)) return false;
    try {
      Handle probe(Open(pinned.value, L"descriptor-probe", FILE_ALL_ACCESS, FILE_CREATE, true, FILE_SHARE_READ | FILE_SHARE_WRITE, security.sd.value));
      FILE_DISPOSITION_INFO remove{TRUE}; Win(SetFileInformationByHandle(probe.value, FileDispositionInfo, &remove, sizeof(remove)));
      security.Verify(probe.value); return true;
    } catch (const Failure&) { return false; }
  };
  if (private_objects()) {
    {
      // The adopted directory receives exactly the private descriptor: owner,
      // protected DACL and integrity label, as a stage created with it.
      auto directory = File(target, READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
      bool trusted = true; try { security.Verify(directory.value); } catch (const Failure&) { trusted = false; }
      Check(!trusted, "an inherited descriptor is not the published one");
      security.Seal(directory.value, true); security.Verify(directory.value);
      Local descriptor; PACL label = nullptr;
      Check(GetSecurityInfo(directory.value, SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, &label,
          reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value)) == ERROR_SUCCESS && label && label->AceCount == 1, "sealed label");
      void* ace = nullptr; Check(GetAce(label, 0, &ace) && static_cast<ACE_HEADER*>(ace)->AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE &&
          IsWellKnownSid(reinterpret_cast<PSID>(&static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace)->SidStart), WinLowLabelSid), "sealed with the low label");
    }
    const auto recovery = base + L"-adopted-recovery";
    Check(CreateDirectoryW(recovery.c_str(), nullptr) && CreateDirectoryW((recovery + L"\\sub").c_str(), nullptr), "recovery tree");
    Put(recovery + L"\\a", {1, 2, 3}); Put(recovery + L"\\sub\\b", content);
    PrivateDataMigration unused;
    {
      auto root = File(recovery, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
      auto saved = Inventory(root.value);
      {
        auto chosen = destination(&published);
        CopyTree(saved, chosen.value, security, unused, false);
      }
      // The interruption: one object missing, another only partly written.
      Check(DeleteFileW((target + L"\\sub\\b").c_str()), "interrupt: remove a copied file");
      { auto partial = File(target + L"\\a", GENERIC_READ | GENERIC_WRITE, 0); const BYTE one = 1; Write(partial.value, {&one, 1}); }
      {
        auto chosen = destination(&published);
        Check(published && Same(Id(chosen.value), expected) && sealed == 3, "retry selects and seals the same adopted target again");
        CopyTree(saved, chosen.value, security, unused, false);
        auto copied = Inventory(chosen.value);
        Check(InventoryDigest(copied, false) == InventoryDigest(saved, false), "retry completes the adopted target exactly");
      }
      Check(Same(ReadJournal(journal.value).target, expected), "retry keeps the adopted identity journaled");
    }
    for (const auto& path : {target + L"\\sub\\b", target + L"\\a", recovery + L"\\sub\\b", recovery + L"\\a"}) {
      SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL); Check(DeleteFileW(path.c_str()), "remove copied file");
    }
    Check(RemoveDirectoryW((target + L"\\sub").c_str()) && RemoveDirectoryW((recovery + L"\\sub").c_str()) &&
        RemoveDirectoryW(recovery.c_str()), "remove copied directories");
    RestorePrivilege(false);
    std::puts("adopted target: interrupted copy recovered in place passed");
  } else {
    RestorePrivilege(false);
    std::puts("adopted target: interrupted-copy recovery skipped (cannot create SYSTEM-owned private objects here)");
  }
  // Another directory under the target's name is never copied into.
  // (Created before the original is removed, so no file system can reuse its identity.)
  Check(CreateDirectoryW((parent + L"\\other").c_str(), nullptr) && RemoveDirectoryW(target.c_str()) &&
      MoveFileW((parent + L"\\other").c_str(), target.c_str()), "replace the adopted target");
  const auto before = ReadSmall(journal.value);
  const int sealed_before = sealed;
  bool replaced = false;
  try { auto chosen = destination(&published); } catch (const Failure& failure) { replaced = failure.code == ERROR_NOT_SAME_OBJECT; }
  Check(replaced && !std::strcmp(stage, "data.private-migration.target-adopted-identity") && ReadSmall(journal.value) == before &&
      sealed == sealed_before, "a replaced adopted target is refused without a journal change or a seal");
  // The adopted target is gone: the journal forgets it before the stage is created.
  Check(RemoveDirectoryW(target.c_str()), "remove the adopted target");
  {
    auto chosen = destination(&published);
    Check(!published && Zero(ReadJournal(journal.value).target) && Zero(state.target) && sealed == sealed_before,
        "a vanished adopted target leaves the journal");
    Check(Names(parent) == std::vector<std::wstring>({L"journal", L"migration-stage"}), "a stage replaces the vanished target");
  }
  // A generation renamed into place before phase three (no adopted identity) is recopied, as before.
  Check(MoveFileW((parent + L"\\migration-stage").c_str(), target.c_str()), "publish the stage");
  {
    const auto unchanged = ReadSmall(journal.value);
    auto chosen = destination(&published);
    Check(published && ReadSmall(journal.value) == unchanged && sealed == sealed_before, "a published generation without adoption is unchanged");
  }
  journal.close(); pinned.close();
  Check(RemoveDirectoryW(target.c_str()) && DeleteFileW(journal_path.c_str()), "remove publication fixture");

  primitive_phase = "kept protected target receipt";
  FILE_ID_INFO sample{}; sample.VolumeSerialNumber = 0x0123456789abcdefULL;
  for (BYTE i = 0; i < 16; ++i) sample.FileId.Identifier[i] = i;
  // The same literal is checked against gesher-resolve-data-conflict.ps1's writer.
  Check(KeptTargetText(sample) == "Gesher kept protected data v1 volume=0123456789abcdef file=000102030405060708090a0b0c0d0e0f\r\n",
      "kept-target receipt text");
  Check(CreateDirectoryW(target.c_str(), nullptr), "kept target");
  { auto directory = File(target, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS); expected = Id(directory.value); }
  pinned = File(parent, FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_READ_ATTRIBUTES | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  const auto receipt = parent + L"\\data-migration-keep-protected";
  const auto kept = [&](const FILE_ID_INFO& identity, bool* result) {
    try { *result = KeptTarget(pinned.value, identity, &stage); return DWORD(ERROR_SUCCESS); }
    catch (const Failure& failure) { return failure.code; }
  };
  bool chosen = true;
  Check(kept(expected, &chosen) == ERROR_SUCCESS && !chosen, "no receipt is no choice");
  const auto write_receipt = [&](const std::wstring& sddl, const std::string& text) {
    Local descriptor; Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
        reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr), "receipt descriptor");
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.value, FALSE};
    Handle file(CreateFileW(receipt.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &attributes, CREATE_NEW, 0, nullptr));
    if (file.value == INVALID_HANDLE_VALUE) return GetLastError();
    Write(file.value, {reinterpret_cast<const BYTE*>(text.data()), text.size()}); return DWORD(ERROR_SUCCESS);
  };
  const auto user = User(token);
  const auto self = SidText(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid);
  Check(write_receipt(L"D:P(A;;FA;;;" + self + L")", KeptTargetText(expected)) == ERROR_SUCCESS, "user receipt");
  Check(kept(expected, &chosen) == ERROR_ACCESS_DENIED && !std::strcmp(stage, "data.private-migration.kept-receipt"),
      "a receipt a desktop user could write is refused");
  Check(DeleteFileW(receipt.c_str()), "remove user receipt");
  // An elevated administrator's receipt: owner Administrators, SYSTEM and Administrators only.
  const DWORD administrator = write_receipt(L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)", KeptTargetText(expected));
  if (administrator == ERROR_SUCCESS) {
    Check(kept(expected, &chosen) == ERROR_SUCCESS && chosen, "administrator receipt keeps exactly its target");
    Check(kept(sample, &chosen) == ERROR_SUCCESS && !chosen, "a receipt for another directory is no choice");
    Check(DeleteFileW(receipt.c_str()), "remove administrator receipt");
    Check(write_receipt(L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)", "Gesher kept protected data v1\r\n") == ERROR_SUCCESS, "malformed receipt");
    Check(kept(expected, &chosen) == ERROR_SUCCESS && !chosen, "a malformed receipt is no choice");
    Check(DeleteFileW(receipt.c_str()), "remove malformed receipt");
    std::puts("kept-target receipt: absent, desktop-writable, administrator, other directory and malformed passed");
  } else {
    Check(administrator == ERROR_INVALID_OWNER, "administrator receipt creation");
    std::puts("kept-target receipt: administrator receipt skipped (not an elevated administrator)");
  }
  pinned.close();
  Check(RemoveDirectoryW(target.c_str()) && RemoveDirectoryW(parent.c_str()), "remove kept fixture");
}
// The decisions of a fresh start that finds the protected target present before
// any copy (ADR 0101): keep it (the user's receipt, or an old folder with no
// files), adopt it when empty without an old folder, or leave the choice open.
void CheckKeptOrAdopted(const std::wstring& base) {
  primitive_phase = "old folder without files";
  const auto legacy = base + L"-legacy";
  Check(CreateDirectoryW(legacy.c_str(), nullptr), "old folder");
  const auto empty_old = [&] {
    auto root = File(legacy, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    return LegacyHoldsNoFiles(root.value);
  };
  Check(empty_old(), "an empty old folder holds no files");
  for (const auto* folder : {L"\\data", L"\\data\\com.example", L"\\data\\com.example\\cache", L"\\user_de"})
    Check(CreateDirectoryW((legacy + folder).c_str(), nullptr), "empty old tree");
  Check(empty_old(), "an old tree of empty directories holds no files");
  Put(legacy + L"\\data\\com.example\\cache\\a", {});
  Check(!empty_old(), "an empty file deep in the old tree is data");
  Check(DeleteFileW((legacy + L"\\data\\com.example\\cache\\a").c_str()), "remove old file");
  Check(empty_old(), "the old tree holds no files again");
  Put(legacy + L":note", {1});
  Check(!empty_old(), "an alternate stream on the old root is data");
  Check(DeleteFileW((legacy + L":note").c_str()), "remove old root stream");
  PutEa(legacy + L"\\user_de", FILE_FLAG_BACKUP_SEMANTICS);
  Check(!empty_old(), "an extended attribute on an old directory is data");
  { auto directory = File(legacy + L"\\user_de", GENERIC_READ | GENERIC_WRITE, 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS); EraseEas(directory.value); }
  Check(empty_old(), "the old tree holds no files without the attribute");
  std::puts("old folder without files: empty, empty tree, file, root stream and directory EA passed");

  primitive_phase = "kept or adopted existing target";
  const auto parent = base + L"-kept-parent", target = parent + L"\\data", state_root = base + L"-kept-state";
  Check(CreateDirectoryW(parent.c_str(), nullptr) && CreateDirectoryW(state_root.c_str(), nullptr), "kept fixture roots");
  auto pinned = File(parent, FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  auto states = File(state_root, FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_READ_ATTRIBUTES | READ_CONTROL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  const char* stage = "";
  int verified = 0, sealed = 0;
  const std::function<void(HANDLE)> verify = [&](HANDLE) { ++verified; };
  const std::function<void(HANDLE)> seal = [&](HANDLE) { ++sealed; };
  const auto keep = [&](bool with_legacy, FILE_ID_INFO* id) {
    verified = 0;
    try {
      if (!with_legacy) { *id = KeptExistingTarget(states.value, pinned.value, L"data", nullptr, verify, &stage); return DWORD(ERROR_SUCCESS); }
      auto root = File(legacy, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA, FILE_SHARE_READ | FILE_SHARE_WRITE,
          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
      *id = KeptExistingTarget(states.value, pinned.value, L"data", root.value, verify, &stage); return DWORD(ERROR_SUCCESS);
    } catch (const Failure& failure) { return failure.code; }
  };
  bool kept_as_is = false;
  const auto adopt = [&](const std::function<void(HANDLE)>& check, FILE_ID_INFO* id) {
    verified = 0; sealed = 0; kept_as_is = true;
    try { *id = AdoptOrKeepTarget(pinned.value, L"data", check, seal, &kept_as_is, &stage); return DWORD(ERROR_SUCCESS); }
    catch (const Failure& failure) { return failure.code; }
  };
  FILE_ID_INFO id{};
  Check(keep(true, &id) == ERROR_SUCCESS && Zero(id) && verified == 0, "no target is not kept");
  Check(adopt(verify, &id) == ERROR_SUCCESS && Zero(id) && sealed == 0 && !kept_as_is, "no target is not adopted");
  // An empty target without an old folder: adopted after the checks, then sealed.
  Check(CreateDirectoryW(target.c_str(), nullptr), "empty protected target");
  FILE_ID_INFO expected{};
  { auto directory = File(target, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS); expected = Id(directory.value); }
  Check(keep(false, &id) == ERROR_SUCCESS && Zero(id) && verified == 0, "an empty target without a receipt is not kept as is");
  Check(adopt(verify, &id) == ERROR_SUCCESS && Same(id, expected) && verified == 1 && sealed == 1 && !kept_as_is &&
      !std::strcmp(stage, "data.private-migration.target-adopt-seal"), "an empty target without an old folder is adopted and sealed");
  Check(adopt([](HANDLE) { throw Failure{ERROR_ACCESS_DENIED}; }, &id) == ERROR_ACCESS_DENIED && sealed == 0 &&
      !std::strcmp(stage, "data.private-migration.target-existing-security"), "an untrusted empty target is neither adopted nor sealed");
  // A target the reader is denied is neither adopted, sealed nor kept.
  Check(Restrict(target, kSystemOnly), "deny the reader");
  const DWORD denied_adopt = adopt(verify, &id);
  const char* adopt_stage = stage; const int adopt_sealed = sealed, adopt_verified = verified;
  const DWORD denied_keep = keep(true, &id);
  Check(Restrict(target, kEveryone), "restore the reader");
  if (denied_adopt == ERROR_SUCCESS && UnderWine()) {
    std::puts("kept or adopted target: unreadable case skipped (Wine does not enforce directory permissions)");
  } else {
    Check(denied_adopt == ERROR_ACCESS_DENIED && adopt_sealed == 0 && adopt_verified == 0 &&
        !std::strcmp(adopt_stage, "data.private-migration.target-existing-unreadable"), "an unreadable target is neither adopted nor sealed");
    Check(denied_keep == ERROR_ACCESS_DENIED && verified == 0 && !std::strcmp(stage, "data.private-migration.target-existing-unreadable"),
        "an unreadable target is not kept");
  }
  // Data in the target without an old folder: there is nothing to choose, so
  // it is kept as it is, only after the security check, and never sealed.
  const std::vector<BYTE> content{4, 5, 6};
  Put(target + L"\\app.db", content);
  Check(adopt(verify, &id) == ERROR_SUCCESS && Same(id, expected) && kept_as_is && verified == 1 && sealed == 0 &&
      !std::strcmp(stage, "data.private-migration.legacy-absent"), "a target with data and no old folder is kept as it is");
  Check(adopt([](HANDLE) { throw Failure{ERROR_ACCESS_DENIED}; }, &id) == ERROR_ACCESS_DENIED && sealed == 0 &&
      !std::strcmp(stage, "data.private-migration.legacy-absent"), "an untrusted target with data and no old folder is not kept");
  {
    auto file = File(target + L"\\app.db", GENERIC_READ, FILE_SHARE_READ);
    Check(ReadSmall(file.value) == content && Names(target) == std::vector<std::wstring>{L"app.db"}, "keeping without an old folder changes nothing");
  }
  Check(keep(false, &id) == ERROR_SUCCESS && Zero(id), "without a receipt the receipt check keeps nothing");
  // The old folder holds data: the choice stays the user's.
  Put(legacy + L"\\data\\com.example\\old.db", content);
  Check(keep(true, &id) == ERROR_SUCCESS && Zero(id) && verified == 0 && !std::strcmp(stage, "data.private-migration.legacy-empty"),
      "an old folder with files leaves the choice open");
  // The old folder holds no files: the protected data is kept as it is.
  Check(DeleteFileW((legacy + L"\\data\\com.example\\old.db").c_str()), "empty the old folder");
  Check(keep(true, &id) == ERROR_SUCCESS && Same(id, expected) && verified == 1, "an old folder without files keeps the target");
  Check(keep(false, &id) == ERROR_SUCCESS && Zero(id), "without an old folder the receipt check alone keeps nothing (AdoptOrKeepTarget keeps it)");
  Check(adopt(verify, &id) == ERROR_SUCCESS && kept_as_is && sealed == 0, "the kept data was not adopted as empty");
  bool untrusted = false;
  try { auto root = File(legacy, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    (void)KeptExistingTarget(states.value, pinned.value, L"data", root.value, [](HANDLE) { throw Failure{ERROR_ACCESS_DENIED}; }, &stage); }
  catch (const Failure& failure) { untrusted = failure.code == ERROR_ACCESS_DENIED; }
  Check(untrusted && !std::strcmp(stage, "data.private-migration.legacy-empty"), "an untrusted target is not kept");
  // Keeping commits the completed journal, and the old folder stays as it is.
  const std::wstring name = L"data-migration-test.journal";
  Journal state; Handle journal;
  CommitKept(journal, states.value, name, nullptr, verify, state, expected);
  {
    const auto read = ReadJournal(journal.value);
    Check(read.magic == 0x314d4447 && read.version == 3 && read.reserved == 1 && read.phase == 4 && Same(read.target, expected) &&
        Zero(read.source) && Zero(read.recovery), "the kept target's completed journal");
  }
  journal.close();
  // An interrupted journal (created, never written) is completed in place.
  { auto truncate = File(state_root + L"\\" + name, GENERIC_READ | GENERIC_WRITE, 0, TRUNCATE_EXISTING); }
  journal.value = Open(states.value, name, GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_OPEN, false, 0);
  Journal again; CommitKept(journal, states.value, name, nullptr, verify, again, expected);
  Check(ReadJournal(journal.value).phase == 4, "an empty journal is completed in place");
  journal.close();
  Check(Names(legacy) == std::vector<std::wstring>({L"data", L"user_de"}) && Names(legacy + L"\\data") == std::vector<std::wstring>{L"com.example"} &&
      Names(target) == std::vector<std::wstring>{L"app.db"}, "keeping changes neither folder");
  Check(DeleteFileW((state_root + L"\\" + name).c_str()), "remove kept journal");

  // The user's receipt keeps exactly its target although the old folder holds
  // data again (commands Gesher runs itself recreate it after the helper).
  Put(legacy + L"\\data\\com.example\\recreated.db", content);
  const auto receipt = state_root + L"\\data-migration-keep-protected";
  Local descriptor; Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1,
      reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr), "receipt descriptor");
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.value, FALSE};
  Handle written(CreateFileW(receipt.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &attributes, CREATE_NEW, 0, nullptr));
  if (written.value != INVALID_HANDLE_VALUE) {
    const auto text = KeptTargetText(expected); Write(written.value, {reinterpret_cast<const BYTE*>(text.data()), text.size()}); written.close();
    Check(keep(true, &id) == ERROR_SUCCESS && Same(id, expected) && verified == 1 && !std::strcmp(stage, "data.private-migration.kept-target"),
        "a receipt keeps its target with the old folder present");
    Check(keep(false, &id) == ERROR_SUCCESS && Same(id, expected) && verified == 1, "a receipt keeps its target without an old folder");
    // A receipt for another directory is no choice: the old folder holds data, so the choice stays open.
    // (The replacement exists before the original is removed, so its identity differs.)
    Check(CreateDirectoryW((parent + L"\\other").c_str(), nullptr) && DeleteFileW((target + L"\\app.db").c_str()) &&
        RemoveDirectoryW(target.c_str()) && MoveFileW((parent + L"\\other").c_str(), target.c_str()), "replace the target");
    Put(target + L"\\app.db", content);
    Check(keep(true, &id) == ERROR_SUCCESS && Zero(id) && !std::strcmp(stage, "data.private-migration.legacy-empty"),
        "a receipt for another directory keeps nothing");
    Check(DeleteFileW(receipt.c_str()), "remove receipt");
    std::puts("kept target: receipt with and without the old folder, and another directory, passed");
  } else {
    Check(GetLastError() == ERROR_INVALID_OWNER, "administrator receipt creation");
    std::puts("kept target: receipt cases skipped (not an elevated administrator)");
  }
  states.close(); pinned.close();
  Check(DeleteFileW((target + L"\\app.db").c_str()) && RemoveDirectoryW(target.c_str()) && RemoveDirectoryW(parent.c_str()) &&
      RemoveDirectoryW(state_root.c_str()), "remove kept target fixture");
  Check(DeleteFileW((legacy + L"\\data\\com.example\\recreated.db").c_str()) && RemoveDirectoryW((legacy + L"\\data\\com.example\\cache").c_str()) &&
      RemoveDirectoryW((legacy + L"\\data\\com.example").c_str()) && RemoveDirectoryW((legacy + L"\\data").c_str()) &&
      RemoveDirectoryW((legacy + L"\\user_de").c_str()) && RemoveDirectoryW(legacy.c_str()), "remove old folder fixture");
  std::puts("kept or adopted target: absent, empty adopted and sealed, untrusted, data kept without old folder, old folder with and without files, completed journal passed");
}
}
int wmain() try {
  HANDLE raw_token = nullptr; Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, &raw_token), "token"); Handle token(raw_token);
  for (const char* marker : {"GKP1", "GAC2"}) {
    const char* purpose = !std::memcmp(marker, "GKP1", 4) ? "Gesher AndroidKeyStore GKP1" : "Gesher account store v1";
    std::vector<BYTE> plain{0, 1, 2, 255, 65}; DATA_BLOB input{static_cast<DWORD>(plain.size()), plain.data()};
    DATA_BLOB entropy{static_cast<DWORD>(std::strlen(purpose)), reinterpret_cast<BYTE*>(const_cast<char*>(purpose))}; Secret encrypted;
    Check(CryptProtectData(&input, L"migration test", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted.blob), "protect");
    std::vector<BYTE> record(marker, marker + 4); record.insert(record.end(), encrypted.blob.pbData, encrypted.blob.pbData + encrypted.blob.cbData);
    std::vector<BYTE> result; Check(RewrapPrivateDataBlob(token.value, token.value, record, &result) == 0, "real DPAPI rewrap");
    Secret decrypted; Unprotect(token.value, result, &decrypted); Check(decrypted.blob.cbData == plain.size() && !std::memcmp(decrypted.blob.pbData, plain.data(), plain.size()), "roundtrip");
    record.back() ^= 1; result.clear(); Check(RewrapPrivateDataBlob(token.value, token.value, record, &result) != 0 && result.empty(), "tamper rejected");
  }
  wchar_t temp[MAX_PATH]; Check(GetTempPathW(MAX_PATH, temp) != 0, "temp");
  primitive_phase = "retained-parent publication";
  const std::wstring base = std::wstring(temp) + L"gesher-migration-" + std::to_wstring(GetCurrentProcessId());
  // Publication must stay relative to the retained parent and refuse to replace
  // an existing generation. Exercise the production directory rename itself.
  const auto publish_parent = base + L"-publish";
  Check(CreateDirectoryW(publish_parent.c_str(), nullptr), "publication parent");
  {
    auto parent = File(publish_parent, FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    Handle stage(Open(parent.value, L"stage", FILE_ALL_ACCESS, FILE_CREATE, true,
                      FILE_SHARE_READ | FILE_SHARE_WRITE));
    const auto identity = Id(stage.value);
    Rename(stage.value, parent.value, L"published");
    stage.close();
    Handle published(Open(parent.value, L"published", FILE_READ_ATTRIBUTES, FILE_OPEN, true,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE));
    Check(Same(identity, Id(published.value)), "publication retains directory identity");
    Handle other(Open(parent.value, L"other", FILE_ALL_ACCESS, FILE_CREATE, true,
                      FILE_SHARE_READ | FILE_SHARE_WRITE));
    bool collision = false;
    try { Rename(other.value, parent.value, L"published"); }
    catch (const Failure& failure) { collision = failure.code == ERROR_ALREADY_EXISTS || failure.code == ERROR_FILE_EXISTS; }
    Check(collision && Same(identity, Id(published.value)), "publication refuses replacement");
  }
  Check(RemoveDirectoryW((publish_parent + L"\\published").c_str()), "remove published");
  Check(RemoveDirectoryW((publish_parent + L"\\other").c_str()), "remove other generation");
  Check(RemoveDirectoryW(publish_parent.c_str()), "remove publication parent");
  std::puts("retained-parent publication, stable FileID and nonreplacement passed");
  primitive_phase = "source inventory journal resume";
  CheckSourceResume(base, token.value);
  CheckExistingTarget(base, token.value);
  CheckKeptOrAdopted(base);
  const auto source = base + L"-source", recovery = base + L"-recovery";
  primitive_phase = "data inventory and retirement";
  Check(CreateDirectoryW(source.c_str(), nullptr), "source dir"); Check(CreateDirectoryW(recovery.c_str(), nullptr), "recovery dir");
  const std::vector<BYTE> original{1, 20, 30, 0, 255}; const auto leaf = source + L"\\secret", saved = recovery + L"\\secret";
  Put(leaf, original); Put(saved, original); PutEa(leaf); PutEa(saved); Put(leaf + L":named", original); Put(saved + L":named", original);
  Put(source + L":root-secret", original);
  auto root = File(source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  auto backup = File(recovery, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  {
    bool denied = false; try { auto nodes = Inventory(root.value); } catch (const Failure& failure) { denied = failure.code == ERROR_NOT_SUPPORTED; }
    Check(denied, "unsupported root directory ADS refuses migration before data exposure");
  }
  root.close(); Check(DeleteFileW((source + L":root-secret").c_str()), "remove unsupported root ADS control");
  root = File(source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  {
    auto reader = File(leaf, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    bool denied = false; try { auto nodes = Inventory(root.value); } catch (const Failure& failure) { denied = failure.code == ERROR_SHARING_VIOLATION; }
    Check(denied, "existing read handle refuses migration");
  }
  std::puts("DPAPI and retained-reader control passed");
  auto metadata = File(leaf, WRITE_DAC | READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
  auto nodes = Inventory(root.value, {}, true); std::puts("source inventory passed"); auto saved_nodes = Inventory(backup.value); std::puts("backup inventory passed");
  Check(InventoryDigest(nodes, false) == InventoryDigest(saved_nodes, false), "ADS and content preserved");
  {
    // Model a stale stream listing against the real retained NTFS file.
    Check(nodes.size() == 2 && nodes[1].streams.size() == 1, "named stream present");
    auto streams = std::move(nodes[1].streams);
    nodes[1].streams.clear();
    const char* stage = "";
    bool retry = false;
    try { InventoryDigest(nodes, true, &stage); }
    catch (const Failure& failure) { retry = failure.code == ERROR_RETRY; }
    Check(retry && !std::strcmp(stage, "data.private-migration.source-streams-changed"), "stream count mismatch reason");
    nodes[1].streams = std::move(streams);
  }
  std::puts("exclusive ADS snapshot passed");
  const auto identities = ReadManifest(Manifest(nodes)); Retire(&nodes, identities, saved_nodes);
  // A metadata handle can retain a visible delete-pending tombstone. It must
  // never permit a fresh read, even after the holder resets its DACL.
  Handle reopened(ReOpenFile(metadata.value, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0));
  if (reopened.value != INVALID_HANDLE_VALUE) Check(Size(reopened.value) == 0 && Eas(reopened.value).empty(), "old WRITE_DAC reopen exposes zero original primary/EA bytes");
  reopened.close();
  metadata.close(); nodes.clear(); root.close(); saved_nodes.clear(); backup.close();
  Check(DeleteFileW(saved.c_str()), "delete backup"); Check(RemoveDirectoryW(source.c_str()), "remove source"); Check(RemoveDirectoryW(recovery.c_str()), "remove recovery");

  primitive_phase = "LX FIFO inventory and retirement";
  const auto fifo_source = base + L"-fifo-source", fifo_recovery = base + L"-fifo-recovery", fifo_regular = base + L"-fifo-regular";
  Check(CreateDirectoryW(fifo_source.c_str(), nullptr), "fifo source dir");
  Check(CreateDirectoryW(fifo_recovery.c_str(), nullptr), "fifo recovery dir");
  Check(CreateDirectoryW(fifo_regular.c_str(), nullptr), "fifo regular dir");
  const auto fifo_src_leaf = fifo_source + L"\\Lokalise.note", fifo_rec_leaf = fifo_recovery + L"\\Lokalise.note", fifo_reg_leaf = fifo_regular + L"\\Lokalise.note";
  Put(fifo_src_leaf, {}); Put(fifo_rec_leaf, {}); Put(fifo_reg_leaf, {});
  {
    auto f1 = File(fifo_src_leaf, GENERIC_READ | GENERIC_WRITE, 0); SetFifo(f1.value); Check(IsFifo(f1.value), "source tagged as LX FIFO");
    auto f2 = File(fifo_rec_leaf, GENERIC_READ | GENERIC_WRITE, 0); SetFifo(f2.value); Check(IsFifo(f2.value), "recovery tagged as LX FIFO");
  }
  {
    Handle raw_fifo(CreateFileW(fifo_src_leaf.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    Check(raw_fifo.value != INVALID_HANDLE_VALUE, "open raw fifo");
    bool denied = false; try { Info(raw_fifo.value, false); } catch (const Failure& failure) { denied = failure.code == ERROR_CANT_ACCESS_FILE; }
    Check(denied, "Info rejects FIFO when allow_fifo is false");
  }
  {
    auto froot = File(fifo_source, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto fbackup = File(fifo_recovery, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto fregular = File(fifo_regular, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    auto fnodes = Inventory(froot.value, {}, true);
    auto fsaved = Inventory(fbackup.value);
    auto fplain = Inventory(fregular.value);
    Check(fnodes.size() == 2 && fnodes[1].fifo && fsaved.size() == 2 && fsaved[1].fifo, "Inventory marks LX FIFO nodes");
    Check(InventoryDigest(fnodes, false) == InventoryDigest(fsaved, false), "LX FIFO digest matches");
    Check(InventoryDigest(fnodes, false) != InventoryDigest(fplain, false), "LX FIFO digest differs from regular empty file");
    // Fixed version-2 journal digests from before FIFO support. The fixture is
    // an empty root and empty Lokalise.note, without EAs or alternate streams.
    // Use zero FileIDs only for this digest fixture so the identity-bound value
    // is independent of the volume and of the actual temporary-file allocation.
    static_assert(sizeof(FILE_ID_INFO) == 24);
    for (auto& node : fplain) node.id = {};
    const auto legacy_content = InventoryDigest(fplain, false), legacy_inventory = InventoryDigest(fplain);
    Check(Hex(legacy_content.data(), legacy_content.size()) == L"90698345ee79054318aa0d641c936bf06fc4f2b2b769e77c4a2240ca1f3028e4",
        "version-2 recovery content digest remains compatible");
    Check(Hex(legacy_inventory.data(), legacy_inventory.size()) == L"27764adc81863e114830bffa22d2b3ab9826ee68658682b2d3b6ccf60d799cc7",
        "version-2 source inventory digest remains compatible");
    {
      const auto copy_leaf = base + L"-fifo-copy";
      auto fcopy = File(copy_leaf, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
      CopyStream(fnodes[1].file.value, fcopy.value);
      SetFifo(fcopy.value);
      Check(IsFifo(fcopy.value), "CopyStream + SetFifo preserves LX FIFO");
      fcopy.close();
      Check(DeleteFileW(copy_leaf.c_str()), "delete fifo copy control");
    }
    FILE_BASIC_INFO basic{}; Check(GetFileInformationByHandleEx(fnodes[1].file.value, FileBasicInfo, &basic, sizeof(basic)) != 0, "query FIFO basic info");
    basic.FileAttributes &= ~FILE_ATTRIBUTE_REPARSE_POINT;
    Check(SetFileInformationByHandle(fsaved[1].file.value, FileBasicInfo, &basic, sizeof(basic)) != 0, "publish FIFO basic info");
    Check(IsFifo(fsaved[1].file.value), "FIFO tag preserved after basic info publish");
    const auto fids = ReadManifest(Manifest(fnodes));
    Retire(&fnodes, fids, fsaved);
  }
  Check(DeleteFileW(fifo_rec_leaf.c_str()), "delete fifo backup");
  Check(DeleteFileW(fifo_reg_leaf.c_str()), "delete regular control");
  Check(RemoveDirectoryW(fifo_source.c_str()), "remove fifo source");
  Check(RemoveDirectoryW(fifo_recovery.c_str()), "remove fifo recovery");
  Check(RemoveDirectoryW(fifo_regular.c_str()), "remove fifo regular");

  primitive_phase = "non-FIFO reparse point rejection";
  const auto junc_base = base + L"-junction", junc_target = junc_base + L"\\target", junc_scan = junc_base + L"\\scan", junc_link = junc_scan + L"\\link";
  Check(CreateDirectoryW(junc_base.c_str(), nullptr), "junction base");
  Check(CreateDirectoryW(junc_target.c_str(), nullptr), "junction target");
  Check(CreateDirectoryW(junc_scan.c_str(), nullptr), "junction scan");
  {
    std::wstring cmd = L"cmd.exe /c mklink /J \"" + junc_link + L"\" \"" + junc_target + L"\" >nul 2>&1";
    STARTUPINFOW si{}; si.cb = sizeof(si); PROCESS_INFORMATION pi{};
    Check(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0, "mklink /J launch");
    WaitForSingleObject(pi.hProcess, INFINITE); DWORD exit_code = 1; GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess); Check(exit_code == 0, "mklink /J exit");
  }
  {
    auto jroot = File(junc_scan, FILE_ALL_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    bool denied = false; try { auto jnodes = Inventory(jroot.value); } catch (const Failure& failure) { denied = failure.code == ERROR_CANT_ACCESS_FILE; }
    Check(denied, "directory junction reparse point still rejected");
  }
  Check(RemoveDirectoryW(junc_link.c_str()), "remove junction link");
  Check(RemoveDirectoryW(junc_scan.c_str()), "remove junction scan");
  Check(RemoveDirectoryW(junc_target.c_str()), "remove junction target");
  Check(RemoveDirectoryW(junc_base.c_str()), "remove junction base");

  // Desktop-to-private package migration authorizes the source as the desktop
  // user, who is deliberately not allowed into the private parent of the package
  // directory. Reproduce the two distinct identities without privileges: the
  // service is this process, the desktop user is the same account with its
  // logon-session group deny-only, and only that group may enter the realm.
  primitive_phase = "source authorization below a private parent";
  {
    DWORD size = 0; GetTokenInformation(token.value, TokenLogonSid, nullptr, 0, &size);
    Check(GetLastError() == ERROR_INSUFFICIENT_BUFFER && size != 0, "logon group size");
    std::vector<BYTE> logon(size); Check(GetTokenInformation(token.value, TokenLogonSid, logon.data(), size, &size), "logon group");
    auto* groups = reinterpret_cast<TOKEN_GROUPS*>(logon.data()); Check(groups->GroupCount == 1, "one logon group");
    const auto service = SidText(groups->Groups[0].Sid);
    const auto user_sid = User(token.value);
    const auto desktop = SidText(reinterpret_cast<const TOKEN_USER*>(user_sid.data())->User.Sid);
    HANDLE raw_full = nullptr; Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY, &raw_full), "full token"); Handle full(raw_full);
    SID_AND_ATTRIBUTES disable{groups->Groups[0].Sid, 0}; HANDLE raw_desktop = nullptr;
    Check(CreateRestrictedToken(full.value, 0, 1, &disable, 0, nullptr, 0, nullptr, &raw_desktop), "desktop-like token"); Handle desktop_token(raw_desktop);
    const auto make = [](const std::wstring& path, const std::wstring& sddl) {
      Local descriptor; Check(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
          reinterpret_cast<PSECURITY_DESCRIPTOR*>(&descriptor.value), nullptr), "protected descriptor");
      SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor.value, FALSE};
      Check(CreateDirectoryW(path.c_str(), &attributes), "protected directory");
    };
    const auto realm = base + L"-realm", readable_leaf = realm + L"\\package", denied_leaf = realm + L"\\denied", other_leaf = realm + L"\\other";
    const auto private_only = L"D:P(A;OICI;FA;;;" + service + L")";
    const auto desktop_grant = L"D:P(A;OICI;FA;;;" + service + L")(A;OICI;FR;;;" + desktop + L")";
    make(realm, private_only); make(readable_leaf, desktop_grant); make(denied_leaf, private_only); make(other_leaf, desktop_grant);
    const auto source_access = FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | DELETE;
    const auto fails = [](const auto& call, DWORD code) { try { call(); } catch (const Failure& failure) { return failure.code == code; } return false; };
    const auto reverted = [] { HANDLE impersonation = nullptr; const bool open = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &impersonation) != 0; if (open) CloseHandle(impersonation); return !open; };
    {
      Chain pinned(readable_leaf, source_access);
      // The default chain check, unchanged, cannot pass: the desktop identity may not enter the realm.
      Check(fails([&] { AuthorizeSource(pinned, readable_leaf, desktop_token.value, false); }, ERROR_ACCESS_DENIED) && reverted(), "desktop identity cannot traverse the private parent");
      // The package directory itself, relative to the pinned parent, is authorized.
      AuthorizeSource(pinned, readable_leaf, desktop_token.value, true); Check(reverted(), "impersonation reverted");
      AuthorizeSource(pinned, readable_leaf, token.value, true);
      // Wrong object: the same name under the pinned parent must be the pinned directory.
      Chain other(other_leaf, source_access); pinned.pins.back() = std::move(other.pins.back());
      Check(fails([&] { AuthorizeSource(pinned, readable_leaf, desktop_token.value, true); }, ERROR_NOT_SAME_OBJECT) && reverted(), "substituted source object refused");
    }
    {
      Chain pinned(denied_leaf, source_access);
      // Relaxing the traversal proof must not relax the read proof.
      Check(fails([&] { AuthorizeSource(pinned, denied_leaf, desktop_token.value, true); }, ERROR_ACCESS_DENIED) && reverted(), "unreadable source directory refused");
      AuthorizeSource(pinned, denied_leaf, token.value, true);
    }
    for (const auto* path : {&readable_leaf, &denied_leaf, &other_leaf}) Check(RemoveDirectoryW(path->c_str()), "remove realm leaf");
    Check(RemoveDirectoryW(realm.c_str()), "remove realm");
    std::puts("source authorization below a private parent passed: leaf read proven, traversal not required, wrong object and unreadable leaf refused");
  }

  std::puts("private data primitives passed: real DPAPI purposes/tamper, exclusive read denial, ADS snapshot, scrubbed metadata-handle retirement"); return 0;
}

catch (const Failure& failure) { std::fprintf(stderr, "production primitive failure (%s): %lu\n", primitive_phase, failure.code); return 1; }
