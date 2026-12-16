// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include <windows.h>
#include <winternl.h>
#include <sddl.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <string_view>
#include <vector>

// Test-only API failure/identity boundaries. Successful observations and both
// compared file identities come from real, separately opened Windows files.
namespace {
bool deny_reopen = false;
bool deny_identity = false;
HANDLE substitute = INVALID_HANDLE_VALUE;
int nt_name_fault = 0;
HANDLE OpenCandidate(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security,
                     DWORD disposition, DWORD flags, HANDLE model) {
  if (deny_reopen) { SetLastError(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
  if (substitute != INVALID_HANDLE_VALUE) {
    HANDLE duplicate = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), substitute, GetCurrentProcess(), &duplicate,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) return INVALID_HANDLE_VALUE;
    return duplicate;
  }
  return CreateFileW(name, access, share, security, disposition, flags, model);
}
BOOL QueryInformation(HANDLE file, FILE_INFO_BY_HANDLE_CLASS type, LPVOID result, DWORD size) {
  if (deny_identity && type == FileIdInfo) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
  return GetFileInformationByHandleEx(file, type, result, size);
}
DWORD QueryFinalName(HANDLE file, LPWSTR result, DWORD size, DWORD flags) {
  const DWORD length = GetFinalPathNameByHandleW(file, result, size, flags);
  if ((flags & 7) != VOLUME_NAME_NT || !nt_name_fault || !length || length >= size) return length;
  if (nt_name_fault == 3) return size;
  std::wstring altered(result, length);
  if (nt_name_fault == 1) altered += L".different";
  else altered.insert(8, L"nested\\");
  if (altered.size() >= size) return static_cast<DWORD>(altered.size() + 1);
  std::memcpy(result, altered.c_str(), (altered.size() + 1) * sizeof(wchar_t));
  return static_cast<DWORD>(altered.size());
}
// Actual native alternate-name queries, with failure/malformed-answer controls
// only. A successful alias always comes from the actual filesystem.
int alternate_fault = 0;
bool alternate_missing = false;
unsigned alternate_queries = 0;
NTSTATUS last_alternate_status = 0;
NTSTATUS NTAPI QueryAlternate(HANDLE file, PIO_STATUS_BLOCK io, void* output, ULONG size,
                              FILE_INFORMATION_CLASS type) {
  ++alternate_queries;
  if (alternate_fault == 1) return last_alternate_status = static_cast<NTSTATUS>(0xC0000022L);
  using Query = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, FILE_INFORMATION_CLASS);
  const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile")));
  if (!query) return last_alternate_status = static_cast<NTSTATUS>(0xC0000002L);
  const NTSTATUS status = query(file, io, output, size, type);
  last_alternate_status = status;
  if (status == 0 && alternate_fault != 0) {
    auto* length = static_cast<ULONG*>(output);
    if (alternate_fault == 2) *length = 1; // not a whole WCHAR
    if (alternate_fault == 3) *length = 100; // exceeds actual buffer
    if (alternate_fault == 4) io->Information = sizeof(ULONG); // truncated bytes
    if (alternate_fault == 5) io->Status = static_cast<NTSTATUS>(0xC0000022L);
    if (alternate_fault == 6) { *length = sizeof(wchar_t); static_cast<wchar_t*>(output)[2] = L'\\'; }
  }
  return status;
}
FARPROC ResolveNative(HMODULE module, LPCSTR name) {
  if (std::strcmp(name, "NtQueryInformationFile") == 0) {
    return alternate_missing ? nullptr : reinterpret_cast<FARPROC>(reinterpret_cast<void*>(&QueryAlternate));
  }
  return GetProcAddress(module, name);
}

// GetShortPathNameW boundary. 0 is the real lookup; 1 refuses (as access
// denied) a lookup of a name with more components than short_component_limit,
// as a private parent that cannot be listed would; 2 answers short_replacement;
// 3 reports an oversized result; 4 reports that the result grew between the
// two calls. Every lookup is counted and its name recorded.
int short_fault = 0;
size_t short_component_limit = 0;
std::wstring short_replacement;
std::wstring last_short_query;
unsigned short_queries = 0;
size_t Components(std::wstring_view name) {
  if (name.starts_with(L"\\\\?\\")) name.remove_prefix(4);
  return static_cast<size_t>(std::count(name.begin(), name.end(), L'\\'));
}
DWORD QueryShortPath(LPCWSTR name, LPWSTR result, DWORD size) {
  ++short_queries;
  last_short_query = name;
  if (short_fault == 5 || (short_fault == 1 && Components(name) > short_component_limit)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return 0;
  }
  if (short_fault == 2) {
    const DWORD length = static_cast<DWORD>(short_replacement.size());
    if (result == nullptr || size <= length) return length + 1;
    std::memcpy(result, short_replacement.c_str(), (length + 1) * sizeof(wchar_t));
    return length;
  }
  if (short_fault == 3) return 40000;
  const DWORD length = GetShortPathNameW(name, result, size);
  if (short_fault == 4 && result != nullptr && length != 0) return size + 5;
  return length;
}
}  // namespace

#define GetProcAddress ResolveNative
#define GetShortPathNameW QueryShortPath
#define GetFinalPathNameByHandleW QueryFinalName
#define CreateFileW OpenCandidate
#define GetFileInformationByHandleEx QueryInformation
#include <gesher/canonical_file_name.h>
#undef GetFinalPathNameByHandleW
#undef GetFileInformationByHandleEx
#undef CreateFileW
#undef GetShortPathNameW
#undef GetProcAddress

namespace {
namespace cfn = gesher::canonical_file_name;

// Independent identity witness: ordinary opens (following links) and the
// classic volume serial and file index.
bool SameFileOracle(const std::wstring& a, const std::wstring& b) {
  const auto open = [](const std::wstring& name) {
    return CreateFileW((L"\\\\?\\" + name).c_str(), FILE_READ_ATTRIBUTES, 7, nullptr,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  };
  HANDLE first = open(a), second = open(b);
  BY_HANDLE_FILE_INFORMATION x{}, y{};
  const bool same = first != INVALID_HANDLE_VALUE && second != INVALID_HANDLE_VALUE &&
      GetFileInformationByHandle(first, &x) && GetFileInformationByHandle(second, &y) &&
      x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
      x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
  if (first != INVALID_HANDLE_VALUE) CloseHandle(first);
  if (second != INVALID_HANDLE_VALUE) CloseHandle(second);
  return same;
}

// The real Windows 8.3 spelling of an existing name, when it has one without
// whitespace (the oracle the production result is compared with).
bool RealShortName(const std::wstring& name, std::wstring* result) {
  const bool extended = name.size() >= MAX_PATH;
  const std::wstring query = extended ? L"\\\\?\\" + name : name;
  std::wstring buffer(32768, L'\0');
  const DWORD length = GetShortPathNameW(query.c_str(), buffer.data(), 32768);
  if (length == 0 || length >= 32768) return false;
  buffer.resize(length);
  if (extended && buffer.starts_with(L"\\\\?\\")) buffer.erase(0, 4);
  if (buffer == name || buffer.find_first_of(L" \t\r\n\v\f") != std::wstring::npos) return false;
  *result = std::move(buffer);
  return true;
}

// What GetShortPathNameW returns for a name under the current token, for
// test-only diagnostics: 0 for a whitespace-free result, 2
// (ERROR_FILE_NOT_FOUND) when the result keeps whitespace, otherwise the
// Win32 error of the failed lookup.
DWORD ShortStatus(const std::wstring& name) {
  std::wstring result(32768, L'\0');
  SetLastError(ERROR_SUCCESS);
  const DWORD length = GetShortPathNameW(name.c_str(), result.data(), 32768);
  if (length == 0 || length >= 32768) return GetLastError() ? GetLastError() : ERROR_GEN_FAILURE;
  result.resize(length);
  return result.find_first_of(L" \t\r\n\v\f") == std::wstring::npos ? ERROR_SUCCESS
                                                                      : ERROR_FILE_NOT_FOUND;
}

bool MakeFile(const std::wstring& name) {
  HANDLE file = CreateFileW((L"\\\\?\\" + name).c_str(), GENERIC_WRITE, 7, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  CloseHandle(file);
  return true;
}

// Owned directories and files, removed in reverse order of creation.
struct Tree {
  std::vector<std::wstring> directories, files;
  bool Directory(const std::wstring& name, SECURITY_ATTRIBUTES* security = nullptr) {
    if (!CreateDirectoryW((L"\\\\?\\" + name).c_str(), security)) return false;
    directories.push_back(name);
    return true;
  }
  bool File(const std::wstring& name) {
    if (!MakeFile(name)) return false;
    files.push_back(name);
    return true;
  }
  bool Remove() {
    bool removed = true;
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
      removed = DeleteFileW((L"\\\\?\\" + *it).c_str()) && removed;
    }
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) {
      removed = RemoveDirectoryW((L"\\\\?\\" + *it).c_str()) && removed;
    }
    files.clear();
    directories.clear();
    return removed;
  }
};

// WhitespaceFreeShortName on real files: the published name is compared with
// the real 8.3 spelling and reopened independently. Failure boundaries only
// change what GetShortPathNameW answers; identities are those of real files.
template <typename Check>
void ShortNameChecks(const std::wstring& parent, const Check& check) {
  const std::wstring spaced = parent + L"\\Spaced Dir";
  const std::wstring tail = L"\\private\\code_cache\\libart.so";
  const std::wstring file = spaced + tail;
  const std::wstring decoy = parent + L"\\Decoy";
  const std::wstring mirror = parent + L"\\Mirror";
  const std::wstring long_a(120, L'a'), long_b(120, L'b');
  const std::wstring early = parent + L"\\Long Space";
  const std::wstring early_file = early + L"\\" + long_a + L"\\" + long_b + L"\\libart.so";
  const std::wstring late = parent + L"\\" + long_a + L"\\" + long_b + L"\\Late Space";
  const std::wstring late_file = late + L"\\libart.so";
  const std::wstring spaced_leaf = spaced + L"\\leaf name.so";
  Tree tree;
  bool ready = true;
  for (const std::wstring& directory :
       {spaced, spaced + L"\\private", spaced + L"\\private\\code_cache", decoy,
        decoy + L"\\private", decoy + L"\\private\\code_cache", mirror, mirror + L"\\private",
        mirror + L"\\private\\code_cache", early, early + L"\\" + long_a,
        early + L"\\" + long_a + L"\\" + long_b, parent + L"\\" + long_a,
        parent + L"\\" + long_a + L"\\" + long_b, late}) {
    ready = tree.Directory(directory) && ready;
  }
  for (const std::wstring& name : {file, decoy + tail, early_file, late_file, spaced_leaf}) {
    ready = tree.File(name) && ready;
  }
  check(ready, "short-name fixture: spaced, decoy, mirror and long-path trees created");
  const std::wstring link = mirror + tail;
  const bool linked = CreateSymbolicLinkW(link.c_str(), file.c_str(),
                                          SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != FALSE;

  const std::wstring unchanged = L"unchanged";
  std::wstring out;
  bool ok = false;
  const auto run = [&](const std::wstring& name) {
    out = unchanged;
    ok = cfn::WhitespaceFreeShortName(name, &out);
  };
  const auto kept = [&] { return !ok && out == unchanged; };

  std::wstring prefix_alias;
  const bool aliases = RealShortName(spaced, &prefix_alias);
  short_queries = 0;
  run(file);
  if (aliases) {
    check(ok && out == prefix_alias + tail && last_short_query == spaced && short_queries == 2 &&
          SameFileOracle(out, file),
          "real 8.3 alias of the spaced prefix published with the unchanged suffix and basename");
  } else {
    check(kept(), "without an 8.3 alias the long name is kept and none is constructed");
    std::puts("UNAVAILABLE 8.3 aliases are not enabled for the spaced short-name fixture");
  }

  // Deny the complete prefix lookup too: only an actual held-directory
  // alternate-name query can recover, and final file identity is still proven.
  std::wstring component;
  const bool held_alias = cfn::DirectoryShortComponent(spaced, &component);
  short_fault = 5;
  alternate_queries = 0;
  run(file);
  check(held_alias ? ok && SameFileOracle(out, file) && out.ends_with(tail) &&
                    out.find_first_of(cfn::kTokenWhitespace) == std::wstring::npos && alternate_queries != 0
                  : kept(),
        "prefix access denied: only an existing held-directory alias can publish the same file");
  DWORD retry_before = 0, retry_after = 0;
  const bool retry_measured = GetProcessHandleCount(GetCurrentProcess(), &retry_before) != FALSE;
  unsigned retry_mismatches = 0;
  for (int i = 0; i != 64; ++i) {
    run(file);
    if (ok != held_alias) ++retry_mismatches;
  }
  check(retry_measured && GetProcessHandleCount(GetCurrentProcess(), &retry_after) &&
        retry_before == retry_after && retry_mismatches == 0,
        "64 real held-directory fallback attempts leak no handles");
  for (int fault : {1, 2, 3, 4, 5, 6}) {
    alternate_fault = fault;
    run(file);
    check(kept(), "refused or malformed native alternate-name information publishes nothing");
  }
  alternate_fault = 0;
  alternate_missing = true;
  run(file);
  check(kept(), "an unavailable native alternate-name entry point publishes nothing");
  alternate_missing = false;
  deny_identity = true;
  run(file);
  check(kept(), "held-directory alias cannot bypass final full file identity proof");
  deny_identity = false;
  short_fault = 0;

  // A protected app cannot list the private directories below the spaced
  // root: refuse every lookup deeper than the spaced component.
  short_fault = 1;
  short_component_limit = Components(spaced);
  wchar_t buffer[MAX_PATH];
  SetLastError(ERROR_SUCCESS);
  const bool whole_denied =
      QueryShortPath((spaced + L"\\private\\code_cache").c_str(), buffer, MAX_PATH) == 0 &&
      GetLastError() == ERROR_ACCESS_DENIED;
  run(file);
  check(whole_denied && (aliases ? ok && out == prefix_alias + tail : kept()),
        "whole-directory lookup denied below the spaced component: the prefix lookup alone decides");
  short_fault = 0;

  short_fault = 2;
  short_replacement = spaced;
  run(file);
  check(kept(), "a lookup answering the long name (no 8.3 names) keeps the original");
  short_replacement = decoy;
  run(file);
  check(kept() && !SameFileOracle(decoy + tail, file),
        "a real whitespace-free name of a different file is rejected");
  if (linked) {
    short_replacement = mirror;
    run(file);
    check(kept() && SameFileOracle(link, file),
          "a final symbolic link is rejected although it resolves to the same file");
  } else {
    std::puts("UNAVAILABLE unprivileged symbolic-link creation is not enabled (short names)");
  }
  std::wstring other_drive = decoy;
  other_drive[0] = other_drive[0] == L'Z' || other_drive[0] == L'z' ? L'Y' : L'Z';
  for (const std::wstring& malformed :
       {std::wstring(), std::wstring(L"relative\\dir"), std::wstring(L"\\\\server\\share"),
        L"\\\\?\\" + decoy, decoy + L"\\extra", parent + L"\\Other Dir", other_drive,
        decoy + L"\\.", std::wstring(L"C:")}) {
    short_replacement = malformed;
    run(file);
    check(kept(), "a malformed, relative, extended, deeper, spaced or other-drive answer is rejected");
  }
  short_fault = 3;
  run(file);
  check(kept(), "an oversized short-name result keeps the original");
  short_fault = 4;
  run(file);
  check(kept(), "a short-name result that grew between the two calls keeps the original");
  short_fault = 0;
  short_replacement.clear();

  for (const std::wstring& refused :
       {spaced_leaf, std::wstring(L"C:\\NoWhitespace\\libart.so"), std::wstring(L"relative dir\\x.so"),
        L"\\\\?\\" + file, std::wstring(L"\\\\server\\share dir\\x.so"),
        parent.substr(0, 2) + L"relative dir\\x.so", spaced + L"\\.\\private\\libart.so",
        spaced + L"\\..\\Spaced Dir" + tail, spaced + L"\\a*" + tail, spaced + L"\\trail." + tail,
        spaced + L"\\trail " + tail, file + L":stream", spaced + L"\\\\private\\libart.so",
        spaced + L"\\"}) {
    short_queries = 0;
    run(refused);
    check(kept() && short_queries == 0,
          "a whitespace basename, whitespace-free or unsupported name is refused before any lookup");
  }

  deny_reopen = true;
  run(file);
  check(kept(), "a refused metadata reopen keeps the original");
  deny_reopen = false;
  deny_identity = true;
  run(file);
  check(kept(), "an unavailable full file identity keeps the original");
  deny_identity = false;

  std::wstring early_alias;
  run(early_file);
  if (RealShortName(early, &early_alias)) {
    check(ok && out == early_alias + early_file.substr(early.size()) && out.size() >= MAX_PATH &&
          SameFileOracle(out, early_file),
          "beyond MAX_PATH: the long whitespace-free suffix follows the shortened prefix");
  } else {
    check(kept(), "beyond MAX_PATH without an 8.3 alias the long name is kept");
    std::puts("UNAVAILABLE 8.3 aliases are not enabled for the long-path fixture");
  }
  std::wstring late_alias;
  run(late_file);
  if (RealShortName(late, &late_alias)) {
    check(ok && out == late_alias + L"\\libart.so" && last_short_query.starts_with(L"\\\\?\\") &&
          SameFileOracle(out, late_file),
          "a spaced prefix beyond MAX_PATH is looked up in extended syntax and verified");
  } else {
    check(kept(), "a spaced prefix beyond MAX_PATH without an 8.3 alias keeps the long name");
    std::puts("UNAVAILABLE 8.3 aliases are not enabled for the extended-prefix fixture");
  }

  DWORD before = 0, after = 0;
  const bool measured = GetProcessHandleCount(GetCurrentProcess(), &before) != FALSE;
  std::wstring scratch;
  unsigned mismatched = 0;
  for (int index = 0; index != 64; ++index) {
    if (cfn::WhitespaceFreeShortName(file, &scratch) != aliases) ++mismatched;
  }
  short_fault = 2;
  short_replacement = decoy;
  for (int index = 0; index != 64; ++index) {
    if (cfn::WhitespaceFreeShortName(file, &scratch)) ++mismatched;
  }
  short_fault = 0;
  short_replacement.clear();
  check(measured && GetProcessHandleCount(GetCurrentProcess(), &after) && before == after &&
        mismatched == 0, "64 verified and 64 rejected short names leak no kernel handles");

  const bool link_removed = !linked || DeleteFileW(link.c_str());
  const bool tree_removed = tree.Remove();
  check(link_removed && tree_removed, "short-name fixture files and directories removed");
}

// Gesher's protected data root under a real AppContainer token on the real
// %ProgramData%: a spaced root and a private parent the container may only
// traverse, below them a directory granted to the container. Prints what
// GetShortPathNameW and the parent lookups return inside the container
// (test-only diagnostics), proves the private listing denial, and requires
// the production result whenever this volume gives the root an 8.3 alias, even
// when the root's parent cannot be enumerated.
template <typename Check>
void LowboxProgramDataChecks(const Check& check) {
  wchar_t program_data[MAX_PATH];
  const DWORD program_data_length = GetEnvironmentVariableW(L"ProgramData", program_data, MAX_PATH);
  if (program_data_length == 0 || program_data_length >= MAX_PATH) {
    std::puts("UNAVAILABLE lowbox probe: ProgramData is not set");
    return;
  }
  HANDLE process_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &process_token)) {
    std::printf("UNAVAILABLE lowbox probe: process token (error %lu)\n", GetLastError());
    return;
  }
  alignas(TOKEN_USER) BYTE user_buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  DWORD bytes = 0;
  PWSTR user_text = nullptr;
  if (!GetTokenInformation(process_token, TokenUser, user_buffer, sizeof(user_buffer), &bytes) ||
      !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user_buffer)->User.Sid, &user_text)) {
    std::printf("UNAVAILABLE lowbox probe: token user (error %lu)\n", GetLastError());
    CloseHandle(process_token);
    return;
  }
  const DWORD nonce = GetTickCount() ^ (GetCurrentProcessId() << 16);
  wchar_t package_text[96];
  std::swprintf(package_text, 96, L"S-1-15-2-%lu-%lu-1717171717-2828282828-3939393939-1212121212-2323232323",
                GetCurrentProcessId(), nonce);
  PSID package = nullptr;
  if (!ConvertStringSidToSidW(package_text, &package)) {
    std::printf("UNAVAILABLE lowbox probe: package SID (error %lu)\n", GetLastError());
    LocalFree(user_text);
    CloseHandle(process_token);
    return;
  }
  const std::wstring owner = std::wstring(L"(A;OICI;FA;;;") + user_text + L")(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  const std::wstring root_sddl = L"D:P" + owner;
  const std::wstring app_sddl = L"D:P" + owner + L"(A;OICI;FRFX;;;" + package_text + L")";
  PSECURITY_DESCRIPTOR root_sd = nullptr, app_sd = nullptr;
  const bool descriptors =
      ConvertStringSecurityDescriptorToSecurityDescriptorW(root_sddl.c_str(), SDDL_REVISION_1, &root_sd, nullptr) &&
      ConvertStringSecurityDescriptorToSecurityDescriptorW(app_sddl.c_str(), SDDL_REVISION_1, &app_sd, nullptr);
  SECURITY_ATTRIBUTES root_security{sizeof(root_security), root_sd, FALSE};
  SECURITY_ATTRIBUTES app_security{sizeof(app_security), app_sd, FALSE};
  const std::wstring root = std::wstring(program_data, program_data_length) +
      L"\\Gesher Canonical Probe " + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(nonce);
  const std::wstring hidden = root + L"\\S-1-5-21-private-parent";
  const std::wstring app = hidden + L"\\data\\com.gesher.probe";
  const std::wstring cache = app + L"\\code_cache\\gesher-art";
  const std::wstring library = cache + L"\\libart.so";
  Tree tree;
  const bool ready = descriptors && tree.Directory(root, &root_security) && tree.Directory(hidden) &&
      tree.Directory(hidden + L"\\data") && tree.Directory(app, &app_security) &&
      tree.Directory(app + L"\\code_cache") && tree.Directory(cache) && tree.File(library);
  if (!ready) {
    std::printf("UNAVAILABLE lowbox probe: cannot create the ProgramData fixture (error %lu)\n", GetLastError());
  } else {
    std::wstring desktop_alias;
    const bool aliases = RealShortName(root, &desktop_alias);
    std::printf("DIAGNOSTIC desktop GetShortPathNameW (0 = whitespace-free result, 2 = result "
                "kept whitespace): spaced ProgramData root %lu\n", ShortStatus(root));
    using CreateLowBoxToken = LONG(NTAPI*)(PHANDLE, HANDLE, ACCESS_MASK, void*, PSID, ULONG,
                                           PSID_AND_ATTRIBUTES, ULONG, HANDLE*);
    struct ObjectAttributes {
      ULONG Length; HANDLE RootDirectory; void* ObjectName; ULONG Attributes;
      void* SecurityDescriptor; void* SecurityQualityOfService;
    } attributes{sizeof(ObjectAttributes), nullptr, nullptr, 0, nullptr, nullptr};
    const auto create_lowbox = reinterpret_cast<CreateLowBoxToken>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateLowBoxToken")));
    HANDLE lowbox = nullptr, impersonation = nullptr;
    const LONG status = create_lowbox ? create_lowbox(&lowbox, process_token, TOKEN_ALL_ACCESS,
        &attributes, package, 0, nullptr, 0, nullptr) : -1;
    if (status < 0 || lowbox == nullptr || !DuplicateTokenEx(lowbox, TOKEN_IMPERSONATE | TOKEN_QUERY, nullptr,
                                        SecurityImpersonation, TokenImpersonation, &impersonation)) {
      std::printf("UNAVAILABLE lowbox probe: lowbox token (status 0x%08lx, error %lu)\n",
                  static_cast<unsigned long>(status), GetLastError());
    } else if (!SetThreadToken(nullptr, impersonation)) {
      std::printf("UNAVAILABLE lowbox probe: impersonation (error %lu)\n", GetLastError());
    } else {
      DWORD container = 0;
      const bool is_container = GetTokenInformation(impersonation, TokenIsAppContainer, &container,
                                                    sizeof(container), &bytes) && container != 0;
      const auto lookup = [](const std::wstring& pattern) -> DWORD {
        WIN32_FIND_DATAW data;
        HANDLE find = FindFirstFileW(pattern.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) return GetLastError();
        FindClose(find);
        return ERROR_SUCCESS;
      };
      const DWORD hidden_listing = lookup(hidden + L"\\*");
      const DWORD root_listing = lookup(root + L"\\*");
      const DWORD root_entry = lookup(root);  // looks the spaced root up in ProgramData
      const DWORD program_data_entry = lookup(std::wstring(program_data, program_data_length));
      HANDLE own = CreateFileW((L"\\\\?\\" + library).c_str(), 0, 7, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, nullptr);
      const DWORD own_error = own == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
      if (own != INVALID_HANDLE_VALUE) CloseHandle(own);
      const DWORD whole_short = ShortStatus(cache);
      const DWORD prefix_short = ShortStatus(root);
      alternate_queries = 0;
      last_alternate_status = 0;
      std::wstring held_component;
      const bool held_alias = cfn::DirectoryShortComponent(root, &held_component);
      const DWORD held_error = GetLastError();
      const NTSTATUS held_status = last_alternate_status;
      const unsigned held_queries = alternate_queries;
      std::wstring out = L"unchanged";
      const bool published = cfn::WhitespaceFreeShortName(library, &out);
      if (!RevertToSelf()) std::abort();
      std::printf("DIAGNOSTIC lowbox: app container %d; list private parent %lu; list spaced root %lu; "
                  "look up spaced root in ProgramData %lu; look up ProgramData in drive root %lu; "
                  "open own file %lu\n", is_container ? 1 : 0, hidden_listing, root_listing, root_entry,
                  program_data_entry, own_error);
      std::printf("DIAGNOSTIC lowbox GetShortPathNameW (0 = whitespace-free result, 2 = result "
                  "kept whitespace): whole directory %lu; spaced prefix %lu; production %s\n",
                  whole_short, prefix_short, published ? "published" : "kept the long name");
      std::printf("DIAGNOSTIC lowbox held-directory alias: found %d; native queries %u; "
                  "native status 0x%08lx; last Win32 error %lu\n", held_alias ? 1 : 0,
                  held_queries, static_cast<unsigned long>(held_status), held_error);
      check(is_container, "the probe thread runs with a real AppContainer token");
      check(own_error == ERROR_SUCCESS, "the lowbox fixture must open its own file");
      check(hidden_listing == ERROR_ACCESS_DENIED && root_listing == ERROR_ACCESS_DENIED,
            "the container cannot list the spaced root or the private parent below it");
      if (own_error != ERROR_SUCCESS) {
        check(!published && out == L"unchanged", "an unopenable file keeps its long name");
        std::puts("UNAVAILABLE lowbox probe: the container cannot open its own file");
      } else if (!aliases) {
        check(!published && out == L"unchanged",
              "inside the container without an 8.3 alias the long name is kept");
        std::puts("UNAVAILABLE 8.3 aliases are not enabled for a new ProgramData directory");
      } else {
        check(published && out.ends_with(library.substr(root.size())) &&
              out.find_first_of(cfn::kTokenWhitespace) == std::wstring::npos &&
              SameFileOracle(out, library),
              "inside the container an actual existing directory alias publishes the verified file");
      }
    }
    if (impersonation) CloseHandle(impersonation);
    if (lowbox) CloseHandle(lowbox);
  }
  check(tree.Remove(), "lowbox ProgramData fixture removed");
  if (root_sd) LocalFree(root_sd);
  if (app_sd) LocalFree(app_sd);
  LocalFree(package);
  LocalFree(user_text);
  CloseHandle(process_token);
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 2 && argc != 3) return 2;
  const std::wstring parent = std::wstring(argv[1]) + L"\\CanonicalParent";
  const std::wstring leaf = parent + L"\\CanonicalLeaf.txt";
  const std::wstring other = parent + L"\\Other.txt";
  if (!CreateDirectoryW(parent.c_str(), nullptr)) return 3;
  HANDLE first = CreateFileW(leaf.c_str(), GENERIC_READ | GENERIC_WRITE, 7, nullptr,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  HANDLE second = CreateFileW(other.c_str(), GENERIC_READ | GENERIC_WRITE, 7, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (first == INVALID_HANDLE_VALUE || second == INVALID_HANDLE_VALUE) return 4;
  unsigned checks = 0, failures = 0;
  auto check = [&](bool ok, const char* text) {
    ++checks; if (!ok) ++failures;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", text);
  };
  std::wstring name;
  std::wstring alias = std::wstring(argv[1]) + L"\\canonicalparent\\canonicalleaf.TXT";
  check(gesher::canonical_file_name::RevalidatedDosName(first, alias, &name) && name == leaf,
        "real parent and leaf case restored with full identity");
  check(gesher::canonical_file_name::RevalidatedDosName(first, L"\\\\?\\" + alias, &name) && name == leaf,
        "production MapPath extended DOS hint restores real casing");
  check(gesher::canonical_file_name::RevalidatedDosName(first, alias.substr(2), &name) && name == leaf,
        "production MapPath current-drive rooted hint restores real casing");
  const std::wstring long_parent = parent + L"\\" + std::wstring(120, L'a');
  const std::wstring long_child = long_parent + L"\\" + std::wstring(120, L'b');
  const std::wstring long_leaf = long_child + L"\\LongLeaf.txt";
  const std::wstring extended_parent = L"\\\\?\\" + long_parent;
  const std::wstring extended_child = L"\\\\?\\" + long_child;
  const std::wstring extended_leaf = L"\\\\?\\" + long_leaf;
  const bool parents_created = CreateDirectoryW(extended_parent.c_str(), nullptr) &&
                               CreateDirectoryW(extended_child.c_str(), nullptr);
  HANDLE long_file = parents_created ? CreateFileW(extended_leaf.c_str(), GENERIC_READ, 7, nullptr,
      CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr) : INVALID_HANDLE_VALUE;
  check(long_file != INVALID_HANDLE_VALUE && long_leaf.size() > MAX_PATH &&
        gesher::canonical_file_name::RevalidatedDosName(long_file, extended_leaf, &name) && name == long_leaf,
        "actual path longer than MAX_PATH reopens with extended DOS syntax");
  if (long_file != INVALID_HANDLE_VALUE) CloseHandle(long_file);
  check(DeleteFileW(extended_leaf.c_str()) && RemoveDirectoryW(extended_child.c_str()) &&
        RemoveDirectoryW(extended_parent.c_str()), "owned long-path file and parents removed");
  if (argc == 3) {
    const std::wstring substituted = std::wstring(argv[2]) + L"\\CanonicalParent\\CanonicalLeaf.txt";
    HANDLE via_subst = CreateFileW(substituted.c_str(), 0, 7, nullptr, OPEN_EXISTING, 0, nullptr);
    name = L"unchanged";
    check(via_subst != INVALID_HANDLE_VALUE &&
          !gesher::canonical_file_name::RevalidatedDosName(via_subst, substituted, &name) &&
          name == L"unchanged", "SUBST drive cannot publish an unverified volume projection");
    if (via_subst != INVALID_HANDLE_VALUE) CloseHandle(via_subst);
  }
  wchar_t short_name[32768];
  const DWORD short_size = GetShortPathNameW(leaf.c_str(), short_name, 32768);
  if (short_size && short_size < 32768 && leaf != short_name) {
    check(gesher::canonical_file_name::RevalidatedDosName(first, short_name, &name) && name == leaf,
          "real existing 8.3 alias expands to canonical name");
  } else std::puts("UNAVAILABLE 8.3 aliases are not enabled for this owned file");
  for (const auto* invalid : {L"relative", L"C:relative", L"\\\\server\\share\\file",
                            L"\\\\?\\UNC\\server\\share\\file", L"\\\\.\\C:\\file"}) {
    name = L"unchanged";
    check(!gesher::canonical_file_name::RevalidatedDosName(first, invalid, &name) && name == L"unchanged",
          "unsupported original hint fails without publishing a name");
  }
  deny_reopen = true;
  check(!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
        "current-token metadata reopen denial fails closed");
  deny_reopen = false;
  deny_identity = true;
  check(!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
        "unsupported full identity fails closed");
  deny_identity = false;
  substitute = second;
  check(!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
        "different real file identity is rejected");
  substitute = INVALID_HANDLE_VALUE;
  const std::wstring link = parent + L"\\Link.txt";
  if (CreateSymbolicLinkW(link.c_str(), leaf.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
    HANDLE reparse = CreateFileW(link.c_str(), 0, 7, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    substitute = reparse;
    check(reparse != INVALID_HANDLE_VALUE &&
          !gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name),
          "a real final reparse object cannot substitute for the held file");
    substitute = INVALID_HANDLE_VALUE;
    if (reparse != INVALID_HANDLE_VALUE) CloseHandle(reparse);
    check(DeleteFileW(link.c_str()) != FALSE, "owned symbolic link removed");
  } else std::puts("UNAVAILABLE unprivileged symbolic-link creation is not enabled");
  // A volume device proven from a file this process holds under a DOS name
  // (what the protected /proc/self/maps uses where QueryDosDeviceW fails).
  // Outside a lowbox the real DOS-device table is the independent witness.
  const auto same_device = [](const std::wstring& device, const std::wstring& drive) {
    wchar_t target[MAX_PATH];
    if (QueryDosDeviceW(drive.c_str(), target, MAX_PATH) == 0) return false;
    return _wcsicmp(target, device.c_str()) == 0;
  };
  std::wstring device, drive;
  check(gesher::canonical_file_name::ProvenVolumeDrive(first, leaf, &device, &drive) &&
        drive == leaf.substr(0, 2) && device.starts_with(L"\\Device\\") &&
        device.find(L'\\', 8) == std::wstring::npos && same_device(device, drive),
        "held file proves the real volume device and its drive");
  device.clear(); drive.clear();
  check(gesher::canonical_file_name::ProvenVolumeDriveForPath(parent, &device, &drive) &&
        drive == parent.substr(0, 2) && same_device(device, drive),
        "an owned directory named by its DOS path proves the same pair");
  wchar_t executable[32768];
  const DWORD executable_length = GetModuleFileNameW(nullptr, executable, 32768);
  device.clear(); drive.clear();
  check(executable_length != 0 && executable_length < 32768 &&
        gesher::canonical_file_name::ProvenVolumeDriveForPath(
            std::wstring(executable, executable_length), &device, &drive) &&
        same_device(device, drive), "the running executable proves its real volume device");
  std::wstring unchanged_device = L"unchanged device", unchanged_drive = L"unchanged drive";
  const auto unproven = [&](bool result) {
    return !result && unchanged_device == L"unchanged device" &&
           unchanged_drive == L"unchanged drive";
  };
  check(unproven(gesher::canonical_file_name::ProvenVolumeDriveForPath(
            parent + L"\\DoesNotExist", &unchanged_device, &unchanged_drive)),
        "a missing anchor proves no volume");
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, L"relative", &unchanged_device, &unchanged_drive)),
        "an unsupported anchor name proves no volume");
  deny_reopen = true;
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, leaf, &unchanged_device, &unchanged_drive)),
        "a refused metadata reopen proves no volume");
  check(unproven(gesher::canonical_file_name::ProvenVolumeDriveForPath(
            leaf, &unchanged_device, &unchanged_drive)),
        "a refused anchor open proves no volume");
  deny_reopen = false;
  deny_identity = true;
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, leaf, &unchanged_device, &unchanged_drive)),
        "an unsupported file identity proves no volume");
  deny_identity = false;
  substitute = second;
  check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
            first, leaf, &unchanged_device, &unchanged_drive)),
        "a different real file at the drive name proves no volume");
  substitute = INVALID_HANDLE_VALUE;
  for (int fault : {1, 2, 3}) {
    nt_name_fault = fault;
    check(unproven(gesher::canonical_file_name::ProvenVolumeDrive(
              first, leaf, &unchanged_device, &unchanged_drive)),
          "mismatched suffix, nested device and oversized NT name publish no pair");
  }
  nt_name_fault = 0;
  ShortNameChecks(parent, check);
  LowboxProgramDataChecks(check);
  DWORD before = 0, after = 0;
  const bool measured = GetProcessHandleCount(GetCurrentProcess(), &before) != FALSE;
  for (int index = 0; index != 256; ++index) {
    if (!gesher::canonical_file_name::RevalidatedDosName(first, leaf, &name)) ++failures;
  }
  for (int index = 0; index != 64; ++index) {
    if (!gesher::canonical_file_name::ProvenVolumeDriveForPath(parent, &device, &drive)) ++failures;
  }
  check(measured && GetProcessHandleCount(GetCurrentProcess(), &after) && before == after,
        "256 metadata reopen and 64 volume proofs leak no kernel handles");
  CloseHandle(first);
  CloseHandle(second);
  check(DeleteFileW(leaf.c_str()) && DeleteFileW(other.c_str()) && RemoveDirectoryW(parent.c_str()),
        "all owned files and directory closed and removed");
  std::printf("canonical file name: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
