// What a thread's process environment gives Windows' text services (TSF),
// when CheckTextServices (text_services_check.h) has failed (issue #915).
//
// In an isolated app, TSF failed at CoCreateInstance(CLSID_TF_ThreadMgr) with
// E_FAIL even after the window hook was allowed. CLSID_TF_InputProcessorProfiles,
// served by the same msctf.dll, was created just before, so COM found msctf;
// the thread manager's own setup failed. What it needs beyond a thread hook is
// shared state with the session's other TSF processes and ctfmon: named
// objects in the session's BaseNamedObjects (CTF.* and MSCTF.* mutexes,
// sections and events, and ctfmon's msctf.server* ALPC port), and the
// account's own settings (HKCU\Software\Microsoft\CTF, the keyboard layouts
// and language list). An isolated app runs as the private runtime account, not
// as the desktop user, in an AppContainer (docs/webview.md).
//
// ExamineTextServicesEnvironment records, changing no setting or object of
// the session (it does load msctf.dll into the process if it is not loaded,
// and leaves it loaded):
// - the token's logon groups: the private runtime account's token comes from
//   a service's logon, so it carries SERVICE and not INTERACTIVE (IMM32's TSF
//   start-up checks for an interactive logon, as ReactOS's reimplementation
//   reads; whether msctf's thread manager does is not known);
// - the thread manager made without COM (TF_CreateThreadMgr) and in a
//   multithreaded apartment, with the Win32 error and NTSTATUS the direct
//   call leaves;
// - the TSF entries of the session's BaseNamedObjects and, in its own field,
//   of the app's AppContainer directory: those named for this account or
//   package one by one, each opened with MAXIMUM_ALLOWED (what this token is
//   granted, or the error), then the others counted by type and prefix with
//   how their opens ended;
// - whether the CTF, keyboard layout and language keys of this account exist
//   and open, how many keys and values they hold, and the "Disable Thread
//   Input Manager" switches.
// Only technical facts are written: object types, names with every SID in them
// replaced by "<this account>", "<this package>" or "<another SID>", error
// codes, access masks and counts. No value data, layout or language is read
// out. It usually takes milliseconds, but waits up to 2 seconds for the
// multithreaded creation; a thread stuck in it is left running (with its
// COM apartment) for the rest of the process. It is meant to run once, after
// a failed check, on a thread in a single-threaded COM apartment (the check's
// own), whose messages it keeps dispatching while it waits.
// Header-only, like text_services_check.h.
#pragma once
#include <windows.h>
#include <winternl.h>
#include <objbase.h>
#include <msctf.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

namespace gesher::input {

// --- Names (no Windows calls) -----------------------------------------------

inline wchar_t TextServicesLower(wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c; }

// Whether `prefix` (ASCII) starts name[0, length), ignoring ASCII case.
inline bool TextServicesStartsWith(const wchar_t* name, size_t length, const wchar_t* prefix) {
  size_t i = 0;
  for (; prefix[i] != L'\0'; ++i) {
    if (i >= length || TextServicesLower(name[i]) != TextServicesLower(prefix[i])) return false;
  }
  return true;
}

// Whether a named object belongs to Windows' text services (msctf, ctfmon).
inline bool IsTextServicesObjectName(const wchar_t* name, size_t length) {
  return name != nullptr && (TextServicesStartsWith(name, length, L"CTF.") ||
                             TextServicesStartsWith(name, length, L"MSCTF."));
}

// Appends text to out[*used] (a buffer of `size`), keeping it terminated and
// ending it with "..." when it does not fit.
inline void TextServicesAppend(char* out, size_t size, size_t* used, const char* text) {
  if (size == 0 || *used >= size) return;
  const size_t room = size - 1 - *used;
  const size_t length = strlen(text);
  if (length <= room) {
    memcpy(out + *used, text, length);
    *used += length;
  } else {
    memcpy(out + *used, text, room);
    *used += room;
    for (size_t i = 0; i < 3 && i < *used; ++i) out[*used - 1 - i] = '.';
  }
  out[*used] = '\0';
}

// Writes name[0, length) as printable ASCII into out (at most size - 1
// characters and a terminator). Each SID in it ("S-1-" and the digits and
// dashes after it) becomes "<this account>" or "<this package>" when it is
// exactly that SID, otherwise "<another SID>": a SID that only starts with
// ours (…-1001 in …-10011) is another one. Other characters outside letters,
// digits and ._-{}#@ become '?', and so does a space unless keep_spaces (type
// names such as "ALPC Port"). own_user and own_package may be null.
inline void DescribeTextServicesObjectName(const wchar_t* name, size_t length, const wchar_t* own_user,
                                           const wchar_t* own_package, char* out, size_t size,
                                           bool keep_spaces = false) {
  if (size == 0) return;
  out[0] = '\0';
  size_t used = 0;
  size_t i = 0;
  while (i < length && used + 1 < size) {
    if (TextServicesStartsWith(name + i, length - i, L"S-1-")) {
      size_t end = i + 4;
      while (end < length && ((name[end] >= L'0' && name[end] <= L'9') || name[end] == L'-')) ++end;
      const wchar_t* owners[] = {own_user, own_package};
      const char* labels[] = {"<this account>", "<this package>"};
      size_t best = 0;
      const char* label = "<another SID>";
      for (size_t k = 0; k < 2; ++k) {
        if (owners[k] == nullptr) continue;
        const size_t owner_length = wcslen(owners[k]);
        // Ours only when the SID ends with it: a longer one that merely starts
        // with ours (another RID, or more sub-authorities) is not.
        if (owner_length > best && owner_length == end - i && TextServicesStartsWith(name + i, end - i, owners[k])) {
          best = owner_length;
          label = labels[k];
        }
      }
      TextServicesAppend(out, size, &used, label);
      i = end;
      continue;
    }
    const wchar_t c = name[i];
    const bool plain = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ||
                       c == L'.' || c == L'_' || c == L'-' || c == L'{' || c == L'}' || c == L'#' || c == L'@' ||
                       (keep_spaces && c == L' ');
    const char text[2] = {plain ? static_cast<char>(c) : '?', '\0'};
    TextServicesAppend(out, size, &used, text);
    ++i;
  }
  if (i < length && size > 4) {
    // Cut: mark it.
    used = used > size - 4 ? size - 4 : used;
    out[used] = '\0';
    TextServicesAppend(out, size, &used, "...");
  }
}

// --- The environment (Windows) ------------------------------------------------

struct TextServicesEnvironment {
  // The thread manager without COM and in a multithreaded apartment, the
  // token and desktop. Each field is one log line's text.
  char summary[512] = "";
  // The TSF entries of the session's BaseNamedObjects.
  char objects[2048] = "";
  // The TSF entries of the app's AppContainer directory, in a field of its
  // own so a long session listing never cuts it.
  char container[1024] = "";
  // The CTF, keyboard layout and language keys.
  char registry[1024] = "";
};

namespace text_services_environment_detail {

struct DirectoryEntry {
  UNICODE_STRING name;
  UNICODE_STRING type;
};

struct Native {
  using OpenObject = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
  using QueryDirectory = NTSTATUS(NTAPI*)(HANDLE, PVOID, ULONG, BOOLEAN, BOOLEAN, PULONG, PULONG);
  using QueryObject = NTSTATUS(NTAPI*)(HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
  using StatusToError = ULONG(NTAPI*)(NTSTATUS);
  using LastStatus = NTSTATUS(NTAPI*)();
  using SetLast = VOID(NTAPI*)(NTSTATUS);
  OpenObject open_directory = nullptr;
  QueryDirectory query_directory = nullptr;
  OpenObject open_mutant = nullptr;
  OpenObject open_event = nullptr;
  OpenObject open_section = nullptr;
  OpenObject open_semaphore = nullptr;
  QueryObject query_object = nullptr;
  StatusToError to_error = nullptr;
  LastStatus last_status = nullptr;
  SetLast set_last = nullptr;

  template <typename F>
  static F Find(HMODULE module, const char* name) {
    return reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(module, name)));
  }
  Native() {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return;
    open_directory = Find<OpenObject>(ntdll, "NtOpenDirectoryObject");
    query_directory = Find<QueryDirectory>(ntdll, "NtQueryDirectoryObject");
    open_mutant = Find<OpenObject>(ntdll, "NtOpenMutant");
    open_event = Find<OpenObject>(ntdll, "NtOpenEvent");
    open_section = Find<OpenObject>(ntdll, "NtOpenSection");
    open_semaphore = Find<OpenObject>(ntdll, "NtOpenSemaphore");
    query_object = Find<QueryObject>(ntdll, "NtQueryObject");
    to_error = Find<StatusToError>(ntdll, "RtlNtStatusToDosError");
    last_status = Find<LastStatus>(ntdll, "RtlGetLastNtStatus");
    set_last = Find<SetLast>(ntdll, "RtlSetLastWin32ErrorAndNtStatusFromNtStatus");
  }
  unsigned long Error(NTSTATUS status) const {
    if (status >= 0) return ERROR_SUCCESS;
    const ULONG error = to_error != nullptr ? to_error(status) : 0;
    return error != 0 ? error : static_cast<unsigned long>(status);
  }
};

struct Token {
  wchar_t user[192] = L"";
  wchar_t package[192] = L"";
  DWORD session = 0;
  DWORD contained = 0;
  DWORD integrity = 0;
  bool read = false;
  // The logon groups: "interactive" (S-1-5-4), "service" (S-1-5-6), "batch"
  // (S-1-5-3), "network" (S-1-5-2), each only when present and enabled, and
  // "logon-id" when the token has a logon SID. A token from a service's logon
  // (the private runtime account) has "service", not "interactive".
  char groups[64] = "";
};

inline void SidText(PSID sid, wchar_t* out, size_t size) {
  out[0] = L'\0';
  if (sid == nullptr || !IsValidSid(sid)) return;
  // S-1-<authority>-<sub>...: built here, so no LocalFree or sddl.h is needed.
  const PSID_IDENTIFIER_AUTHORITY authority = GetSidIdentifierAuthority(sid);
  unsigned long long value = 0;
  for (int i = 0; i < 6; ++i) value = (value << 8) | authority->Value[i];
  int written = swprintf(out, size, L"S-1-%llu", value);
  if (written < 0) { out[0] = L'\0'; return; }
  size_t used = static_cast<size_t>(written);
  const DWORD count = *GetSidSubAuthorityCount(sid);
  for (DWORD i = 0; i < count && used < size; ++i) {
    written = swprintf(out + used, size - used, L"-%lu", static_cast<unsigned long>(*GetSidSubAuthority(sid, i)));
    if (written < 0 || static_cast<size_t>(written) >= size - used) { out[0] = L'\0'; return; }
    used += static_cast<size_t>(written);
  }
  out[size - 1] = L'\0';
}

inline Token ReadToken() {
  Token token;
  HANDLE handle = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &handle)) return token;
  union {
    TOKEN_USER user;
    TOKEN_APPCONTAINER_INFORMATION package;
    TOKEN_MANDATORY_LABEL label;
    BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE + 16];
  } buffer;
  DWORD size = 0;
  if (GetTokenInformation(handle, TokenUser, &buffer, sizeof(buffer), &size)) {
    SidText(buffer.user.User.Sid, token.user, sizeof(token.user) / sizeof(token.user[0]));
  }
  if (GetTokenInformation(handle, TokenIsAppContainer, &token.contained, sizeof(token.contained), &size) &&
      token.contained && GetTokenInformation(handle, TokenAppContainerSid, &buffer, sizeof(buffer), &size)) {
    SidText(buffer.package.TokenAppContainer, token.package, sizeof(token.package) / sizeof(token.package[0]));
  }
  if (GetTokenInformation(handle, TokenIntegrityLevel, &buffer, sizeof(buffer), &size) &&
      IsValidSid(buffer.label.Label.Sid) && *GetSidSubAuthorityCount(buffer.label.Label.Sid) > 0) {
    token.integrity = *GetSidSubAuthority(buffer.label.Label.Sid, *GetSidSubAuthorityCount(buffer.label.Label.Sid) - 1);
  }
  token.read = GetTokenInformation(handle, TokenSessionId, &token.session, sizeof(token.session), &size) != FALSE;
  size = 0;
  GetTokenInformation(handle, TokenGroups, nullptr, 0, &size);
  auto* groups = size != 0 && size <= 65536 ? static_cast<TOKEN_GROUPS*>(LocalAlloc(LMEM_FIXED, size)) : nullptr;
  if (groups != nullptr && GetTokenInformation(handle, TokenGroups, groups, size, &size)) {
    const struct { DWORD rid; const char* name; } logons[] = {{SECURITY_INTERACTIVE_RID, "interactive"},
        {SECURITY_SERVICE_RID, "service"}, {SECURITY_BATCH_RID, "batch"}, {SECURITY_NETWORK_RID, "network"}};
    size_t used = 0;
    bool logon_id = false;
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
      const PSID sid = groups->Groups[i].Sid;
      if ((groups->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) logon_id = true;
      if (!IsValidSid(sid) || !(groups->Groups[i].Attributes & SE_GROUP_ENABLED) ||
          *GetSidSubAuthorityCount(sid) != 1) continue;
      const SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
      if (memcmp(GetSidIdentifierAuthority(sid), &nt, sizeof(nt)) != 0) continue;
      for (const auto& logon : logons) {
        if (*GetSidSubAuthority(sid, 0) != logon.rid) continue;
        if (used != 0) TextServicesAppend(token.groups, sizeof(token.groups), &used, "+");
        TextServicesAppend(token.groups, sizeof(token.groups), &used, logon.name);
      }
    }
    if (logon_id) TextServicesAppend(token.groups, sizeof(token.groups), &used, used != 0 ? "+logon-id" : "logon-id");
    if (used == 0) TextServicesAppend(token.groups, sizeof(token.groups), &used, "none");
  } else {
    snprintf(token.groups, sizeof(token.groups), "unread (%lu)", static_cast<unsigned long>(GetLastError()));
  }
  if (groups != nullptr) LocalFree(groups);
  CloseHandle(handle);
  return token;
}

inline void ObjectName(HANDLE object, char* out, size_t size) {
  out[0] = '\0';
  wchar_t name[64] = L"";
  DWORD required = 0;
  if (object != nullptr && GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &required)) {
    DescribeTextServicesObjectName(name, wcslen(name), nullptr, nullptr, out, size);
  } else {
    snprintf(out, size, "(error %lu)", static_cast<unsigned long>(GetLastError()));
  }
}

struct MultithreadedCreation {
  HRESULT result = E_PENDING;
};

inline DWORD WINAPI CreateInMultithreadedApartment(void* parameter) {
  auto* creation = static_cast<MultithreadedCreation*>(parameter);
  HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (SUCCEEDED(result)) {
    ITfThreadMgr* manager = nullptr;
    result = CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_ITfThreadMgr,
                              reinterpret_cast<void**>(&manager));
    if (manager != nullptr) manager->Release();
    CoUninitialize();
  }
  creation->result = result;
  return 0;
}

// Opens a directory by its NT path, with DIRECTORY_QUERY | DIRECTORY_TRAVERSE.
inline unsigned long OpenDirectory(const Native& native, const wchar_t* path, HANDLE* directory) {
  *directory = nullptr;
  if (native.open_directory == nullptr) return ERROR_PROC_NOT_FOUND;
  UNICODE_STRING name;
  name.Buffer = const_cast<wchar_t*>(path);
  name.Length = static_cast<USHORT>(wcslen(path) * sizeof(wchar_t));
  name.MaximumLength = static_cast<USHORT>(name.Length + sizeof(wchar_t));
  OBJECT_ATTRIBUTES attributes;
  InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
  const NTSTATUS status = native.open_directory(directory, 0x0001 | 0x0002, &attributes);
  if (status < 0) {
    *directory = nullptr;
    return native.Error(status);
  }
  return ERROR_SUCCESS;
}

// One TSF entry, described: its type and name, and how opening it with
// MAXIMUM_ALLOWED ended (ports and other types are not opened).
struct EntryOutcome {
  char type[24] = "";
  char name[104] = "";
  // Named for this account or package.
  bool ours = false;
  bool opened = false;
  bool tried = false;
  unsigned long error = ERROR_SUCCESS;
  unsigned long granted = 0;
  bool granted_read = false;
};

inline bool ContainsText(const char* text, const char* part) { return strstr(text, part) != nullptr; }

inline EntryOutcome DescribeEntry(const Native& native, HANDLE directory, const DirectoryEntry& entry,
                                  const Token& token) {
  EntryOutcome outcome;
  const size_t type_length = entry.type.Length / sizeof(wchar_t);
  DescribeTextServicesObjectName(entry.type.Buffer, type_length, nullptr, nullptr, outcome.type,
                                 sizeof(outcome.type), true);
  DescribeTextServicesObjectName(entry.name.Buffer, entry.name.Length / sizeof(wchar_t), token.user, token.package,
                                 outcome.name, sizeof(outcome.name));
  outcome.ours = ContainsText(outcome.name, "<this account>") || ContainsText(outcome.name, "<this package>");
  Native::OpenObject open = nullptr;
  if (TextServicesStartsWith(entry.type.Buffer, type_length, L"Mutant") && type_length == 6) open = native.open_mutant;
  if (TextServicesStartsWith(entry.type.Buffer, type_length, L"Event") && type_length == 5) open = native.open_event;
  if (TextServicesStartsWith(entry.type.Buffer, type_length, L"Section") && type_length == 7) open = native.open_section;
  if (TextServicesStartsWith(entry.type.Buffer, type_length, L"Semaphore") && type_length == 9) open = native.open_semaphore;
  if (open == nullptr) return outcome;
  outcome.tried = true;
  UNICODE_STRING relative = entry.name;
  OBJECT_ATTRIBUTES attributes;
  InitializeObjectAttributes(&attributes, &relative, 0, directory, nullptr);
  HANDLE object = nullptr;
  const NTSTATUS status = open(&object, MAXIMUM_ALLOWED, &attributes);
  if (status < 0) {
    outcome.error = native.Error(status);
    return outcome;
  }
  outcome.opened = true;
  PUBLIC_OBJECT_BASIC_INFORMATION basic{};
  ULONG returned = 0;
  if (native.query_object != nullptr &&
      native.query_object(object, ObjectBasicInformation, &basic, sizeof(basic), &returned) >= 0) {
    outcome.granted = static_cast<unsigned long>(basic.GrantedAccess);
    outcome.granted_read = true;
  }
  CloseHandle(object);
  return outcome;
}

// "<type> <name> granted 0x.. | error N | opened", or "<type> <name>" when not opened.
inline void FormatEntry(const EntryOutcome& outcome, char* out, size_t size) {
  if (!outcome.tried) {
    snprintf(out, size, "%s %s", outcome.type, outcome.name);
  } else if (!outcome.opened) {
    snprintf(out, size, "%s %s error %lu", outcome.type, outcome.name, outcome.error);
  } else if (outcome.granted_read) {
    snprintf(out, size, "%s %s granted 0x%lx", outcome.type, outcome.name, outcome.granted);
  } else {
    snprintf(out, size, "%s %s opened", outcome.type, outcome.name);
  }
}

// The other entries of one type and prefix (CTF. or MSCTF., any case), and how
// their opens ended.
struct EntryGroup {
  char type[24] = "";
  const char* prefix = "";
  unsigned long count = 0, opened = 0, untried = 0;
  struct { unsigned long error, count; } errors[3] = {};
  unsigned long other_errors = 0;
};

inline void CountEntry(EntryGroup* groups, size_t capacity, size_t* used, unsigned long* ungrouped,
                       const EntryOutcome& outcome, const char* prefix) {
  EntryGroup* group = nullptr;
  for (size_t i = 0; i < *used; ++i) {
    if (strcmp(groups[i].type, outcome.type) == 0 && groups[i].prefix == prefix) group = &groups[i];
  }
  if (group == nullptr) {
    if (*used == capacity) {
      ++*ungrouped;
      return;
    }
    group = &groups[(*used)++];
    snprintf(group->type, sizeof(group->type), "%s", outcome.type);
    group->prefix = prefix;
  }
  ++group->count;
  if (!outcome.tried) {
    ++group->untried;
  } else if (outcome.opened) {
    ++group->opened;
  } else {
    for (auto& error : group->errors) {
      if (error.count != 0 && error.error != outcome.error) continue;
      error.error = outcome.error;
      ++error.count;
      return;
    }
    ++group->other_errors;
  }
}

// "<label>: <n> entries, <m> of text services; this account's: <entry>, ...;
// others: <type> <prefix>* <count> (<k> opened, error <e> x<j>, <u> not opened), ..."
inline void DescribeDirectory(const Native& native, const char* label, const wchar_t* path, const Token& token,
                              char* out, size_t size, size_t* used) {
  char text[192];
  HANDLE directory = nullptr;
  const unsigned long opened = OpenDirectory(native, path, &directory);
  if (opened != ERROR_SUCCESS || native.query_directory == nullptr) {
    snprintf(text, sizeof(text), "%s: open error %lu", label,
             opened != ERROR_SUCCESS ? opened : static_cast<unsigned long>(ERROR_PROC_NOT_FOUND));
    TextServicesAppend(out, size, used, text);
    if (directory != nullptr) CloseHandle(directory);
    return;
  }
  // Entries point into the buffer until the next query.
  alignas(8) BYTE buffer[16384];
  const BYTE* const buffer_end = buffer + sizeof(buffer);
  ULONG context = 0;
  BOOLEAN restart = TRUE;
  unsigned long total = 0, matched = 0, ours = 0, query_error = ERROR_SUCCESS, ungrouped = 0;
  constexpr unsigned long kDescribed = 16;
  char entries[kDescribed][160];
  constexpr size_t kGroups = 12;
  EntryGroup groups[kGroups];
  size_t group_count = 0;
  for (int round = 0; round < 4096; ++round) {
    ULONG returned = 0;
    const NTSTATUS status =
        native.query_directory(directory, buffer, sizeof(buffer), FALSE, restart, &context, &returned);
    restart = FALSE;
    if (status == static_cast<NTSTATUS>(0x8000001AL)) break;  // STATUS_NO_MORE_ENTRIES
    if (status < 0) {
      query_error = native.Error(status);
      break;
    }
    // The list ends with an empty entry; never read one past the buffer.
    for (const auto* entry = reinterpret_cast<const DirectoryEntry*>(buffer);
         reinterpret_cast<const BYTE*>(entry + 1) <= buffer_end && entry->name.Buffer != nullptr; ++entry) {
      ++total;
      const size_t name_length = entry->name.Length / sizeof(wchar_t);
      if (!IsTextServicesObjectName(entry->name.Buffer, name_length)) continue;
      ++matched;
      const EntryOutcome outcome = DescribeEntry(native, directory, *entry, token);
      if (outcome.ours) {
        if (ours < kDescribed) FormatEntry(outcome, entries[ours], sizeof(entries[0]));
        ++ours;
      } else {
        CountEntry(groups, kGroups, &group_count, &ungrouped, outcome,
                   TextServicesStartsWith(entry->name.Buffer, name_length, L"CTF.") ? "CTF." : "MSCTF.");
      }
    }
    if (status == 0x00000105L) continue;  // STATUS_MORE_ENTRIES
    if (status != 0) break;
  }
  CloseHandle(directory);
  snprintf(text, sizeof(text), "%s: %lu entries, %lu of text services", label, total, matched);
  TextServicesAppend(out, size, used, text);
  if (query_error != ERROR_SUCCESS) {
    snprintf(text, sizeof(text), " (listing stopped with error %lu)", query_error);
    TextServicesAppend(out, size, used, text);
  }
  if (ours != 0) {
    snprintf(text, sizeof(text), "; %lu named for this account or package", ours);
    TextServicesAppend(out, size, used, text);
  }
  for (unsigned long i = 0; i < ours && i < kDescribed; ++i) {
    TextServicesAppend(out, size, used, i == 0 ? ": " : ", ");
    TextServicesAppend(out, size, used, entries[i]);
  }
  if (ours > kDescribed) {
    snprintf(text, sizeof(text), ", %lu more", ours - kDescribed);
    TextServicesAppend(out, size, used, text);
  }
  for (size_t i = 0; i < group_count; ++i) {
    const EntryGroup& group = groups[i];
    snprintf(text, sizeof(text), "%s%s %s* %lu (", i == 0 ? "; others: " : ", ", group.type, group.prefix,
             group.count);
    TextServicesAppend(out, size, used, text);
    bool first = true;
    auto part = [&](const char* piece) {
      if (!first) TextServicesAppend(out, size, used, ", ");
      TextServicesAppend(out, size, used, piece);
      first = false;
    };
    if (group.opened != 0) {
      snprintf(text, sizeof(text), "%lu opened", group.opened);
      part(text);
    }
    for (const auto& error : group.errors) {
      if (error.count == 0) continue;
      snprintf(text, sizeof(text), "error %lu x%lu", error.error, error.count);
      part(text);
    }
    if (group.other_errors != 0) {
      snprintf(text, sizeof(text), "%lu other errors", group.other_errors);
      part(text);
    }
    if (group.untried != 0) {
      snprintf(text, sizeof(text), "%lu not opened", group.untried);
      part(text);
    }
    TextServicesAppend(out, size, used, ")");
  }
  if (ungrouped != 0) {
    snprintf(text, sizeof(text), "%s%lu of other types", group_count == 0 ? "; others: " : ", ", ungrouped);
    TextServicesAppend(out, size, used, text);
  }
}

// Waits for `handle` up to `milliseconds`. In a single-threaded apartment it
// keeps dispatching the apartment's messages and calls meanwhile.
inline bool WaitDispatching(HANDLE handle, DWORD milliseconds) {
  DWORD index = 0;
  const HRESULT waited = CoWaitForMultipleHandles(0, milliseconds, 1, &handle, &index);
  if (waited == CO_E_NOTINITIALIZED) return WaitForSingleObject(handle, milliseconds) == WAIT_OBJECT_0;
  return waited == S_OK && index == 0;
}

inline void DescribeKey(HKEY root, const char* root_name, const wchar_t* path, const char* shown, char* out,
                        size_t size, size_t* used) {
  char text[192];
  HKEY key = nullptr;
  const LSTATUS opened = RegOpenKeyExW(root, path, 0, KEY_READ, &key);
  if (opened != ERROR_SUCCESS) {
    snprintf(text, sizeof(text), "%s\\%s error %ld", root_name, shown, static_cast<long>(opened));
  } else {
    DWORD keys = 0, values = 0;
    const LSTATUS queried =
        RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &keys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr);
    if (queried == ERROR_SUCCESS) {
      snprintf(text, sizeof(text), "%s\\%s %lu keys %lu values", root_name, shown, static_cast<unsigned long>(keys),
               static_cast<unsigned long>(values));
    } else {
      snprintf(text, sizeof(text), "%s\\%s opened, query error %ld", root_name, shown, static_cast<long>(queried));
    }
    RegCloseKey(key);
  }
  if (*used != 0) TextServicesAppend(out, size, used, ", ");
  TextServicesAppend(out, size, used, text);
}

// The "Disable Thread Input Manager" switch under <root>\...\CTF: its DWORD, or
// "absent", or the error.
inline void DescribeSwitch(HKEY root, const char* root_name, const wchar_t* path, char* out, size_t size,
                           size_t* used) {
  char text[160];
  HKEY key = nullptr;
  LSTATUS status = RegOpenKeyExW(root, path, 0, KEY_QUERY_VALUE, &key);
  if (status == ERROR_SUCCESS) {
    DWORD type = 0, value = 0, bytes = sizeof(value);
    status = RegQueryValueExW(key, L"Disable Thread Input Manager", nullptr, &type, reinterpret_cast<BYTE*>(&value),
                              &bytes);
    RegCloseKey(key);
    if (status == ERROR_SUCCESS && type == REG_DWORD && bytes == sizeof(value)) {
      snprintf(text, sizeof(text), "%s Disable Thread Input Manager = %lu", root_name, static_cast<unsigned long>(value));
    } else if (status == ERROR_FILE_NOT_FOUND) {
      snprintf(text, sizeof(text), "%s Disable Thread Input Manager absent", root_name);
    } else {
      snprintf(text, sizeof(text), "%s Disable Thread Input Manager error %ld type %lu", root_name,
               static_cast<long>(status), static_cast<unsigned long>(type));
    }
  } else {
    snprintf(text, sizeof(text), "%s Disable Thread Input Manager: key error %ld", root_name, static_cast<long>(status));
  }
  if (*used != 0) TextServicesAppend(out, size, used, ", ");
  TextServicesAppend(out, size, used, text);
}

}  // namespace text_services_environment_detail

inline void ExamineTextServicesEnvironment(TextServicesEnvironment* out) {
  namespace detail = text_services_environment_detail;
  const detail::Native native;
  const detail::Token token = detail::ReadToken();

  // The thread manager without COM: msctf's own export. Its Win32 error and
  // NTSTATUS show what msctf's setup last failed on.
  HRESULT direct = HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
  unsigned long direct_error = 0, direct_status = 0;
  HMODULE msctf = GetModuleHandleW(L"msctf.dll");
  if (msctf == nullptr) msctf = LoadLibraryExW(L"msctf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  using CreateThreadMgr = HRESULT(WINAPI*)(ITfThreadMgr**);
  const auto create = msctf != nullptr ? detail::Native::Find<CreateThreadMgr>(msctf, "TF_CreateThreadMgr") : nullptr;
  if (create != nullptr) {
    if (native.set_last != nullptr) native.set_last(0);
    SetLastError(ERROR_SUCCESS);
    ITfThreadMgr* manager = nullptr;
    direct = create(&manager);
    direct_error = GetLastError();
    direct_status = native.last_status != nullptr ? static_cast<unsigned long>(native.last_status()) : 0;
    if (manager != nullptr) manager->Release();
  }

  // The same class through COM in a multithreaded apartment (COM then hosts
  // the apartment-threaded object in an STA of its own). Bounded: nothing here
  // may hold up the caller for more than 2 seconds; a thread still creating
  // then is left running, with its apartment, for the rest of the process.
  auto* multithreaded = new detail::MultithreadedCreation();
  HRESULT in_mta = E_PENDING;
  HANDLE thread = CreateThread(nullptr, 0, detail::CreateInMultithreadedApartment, multithreaded, 0, nullptr);
  if (thread == nullptr) {
    in_mta = HRESULT_FROM_WIN32(GetLastError());
    delete multithreaded;
  } else if (detail::WaitDispatching(thread, 2000)) {
    in_mta = multithreaded->result;
    delete multithreaded;
    CloseHandle(thread);
  } else {
    CloseHandle(thread);  // still running: it keeps its state (leaked once)
  }

  char station[48], desktop[48];
  detail::ObjectName(GetProcessWindowStation(), station, sizeof(station));
  detail::ObjectName(GetThreadDesktop(GetCurrentThreadId()), desktop, sizeof(desktop));
  const int layouts = GetKeyboardLayoutList(0, nullptr);
  snprintf(out->summary, sizeof(out->summary),
           "TF_CreateThreadMgr 0x%08lx (last error %lu, status 0x%08lx), multithreaded CoCreateInstance 0x%08lx; "
           "session %lu, %s\\%s, %s, integrity 0x%lx, logon groups %s, %d keyboard layouts",
           static_cast<unsigned long>(direct), direct_error, direct_status, static_cast<unsigned long>(in_mta),
           static_cast<unsigned long>(token.session), station, desktop,
           !token.read ? "token unread" : token.contained ? "AppContainer" : "not contained",
           static_cast<unsigned long>(token.integrity), token.groups, layouts);

  size_t used = 0;
  out->objects[0] = '\0';
  wchar_t path[320] = L"";
  if (token.session == 0) {
    swprintf(path, sizeof(path) / sizeof(path[0]), L"\\BaseNamedObjects");
  } else {
    swprintf(path, sizeof(path) / sizeof(path[0]), L"\\Sessions\\%lu\\BaseNamedObjects",
             static_cast<unsigned long>(token.session));
  }
  detail::DescribeDirectory(native, "session objects", path, token, out->objects, sizeof(out->objects), &used);
  used = 0;
  out->container[0] = '\0';
  if (token.contained && token.package[0] != L'\0' && token.session != 0) {
    swprintf(path, sizeof(path) / sizeof(path[0]), L"\\Sessions\\%lu\\AppContainerNamedObjects\\%ls",
             static_cast<unsigned long>(token.session), token.package);
    detail::DescribeDirectory(native, "container objects", path, token, out->container, sizeof(out->container),
                              &used);
  } else {
    TextServicesAppend(out->container, sizeof(out->container), &used,
                       token.contained ? "container objects: not read (no package SID or session)"
                                       : "container objects: none (not in an AppContainer)");
  }

  used = 0;
  out->registry[0] = '\0';
  struct Key { HKEY root; const char* root_name; const wchar_t* path; const char* shown; };
  wchar_t thread_manager[96] = L"SOFTWARE\\Classes\\CLSID\\";
  const size_t prefix = wcslen(thread_manager);
  if (StringFromGUID2(CLSID_TF_ThreadMgr, thread_manager + prefix,
                      static_cast<int>(sizeof(thread_manager) / sizeof(thread_manager[0]) - prefix - 16)) > 0) {
    wcscat_s(thread_manager, L"\\InprocServer32");
  }
  const Key keys[] = {
      {HKEY_CURRENT_USER, "HKCU", L"Software\\Microsoft\\CTF", "Software\\Microsoft\\CTF"},
      {HKEY_CURRENT_USER, "HKCU", L"Software\\Microsoft\\CTF\\Assemblies", "Software\\Microsoft\\CTF\\Assemblies"},
      {HKEY_CURRENT_USER, "HKCU", L"Software\\Microsoft\\CTF\\TIP", "Software\\Microsoft\\CTF\\TIP"},
      {HKEY_CURRENT_USER, "HKCU", L"Software\\Microsoft\\CTF\\SortOrder", "Software\\Microsoft\\CTF\\SortOrder"},
      {HKEY_CURRENT_USER, "HKCU", L"Keyboard Layout\\Preload", "Keyboard Layout\\Preload"},
      {HKEY_CURRENT_USER, "HKCU", L"Control Panel\\International\\User Profile",
       "Control Panel\\International\\User Profile"},
      {HKEY_CURRENT_USER, "HKCU", L"Software\\Classes", "Software\\Classes"},
      {HKEY_LOCAL_MACHINE, "HKLM", L"SOFTWARE\\Microsoft\\CTF", "SOFTWARE\\Microsoft\\CTF"},
      {HKEY_LOCAL_MACHINE, "HKLM", thread_manager, "SOFTWARE\\Classes\\CLSID\\{TF_ThreadMgr}\\InprocServer32"},
  };
  for (const Key& key : keys) {
    detail::DescribeKey(key.root, key.root_name, key.path, key.shown, out->registry, sizeof(out->registry), &used);
  }
  detail::DescribeSwitch(HKEY_CURRENT_USER, "HKCU", L"Software\\Microsoft\\CTF", out->registry, sizeof(out->registry),
                         &used);
  detail::DescribeSwitch(HKEY_LOCAL_MACHINE, "HKLM", L"SOFTWARE\\Microsoft\\CTF", out->registry,
                         sizeof(out->registry), &used);
}

}  // namespace gesher::input
