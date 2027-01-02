// compat/input/text_services_environment.h (issue #915): the names it writes
// never carry a SID, and on a real desktop it reads the session's TSF objects
// and this account's CTF keys without changing them.
//
//   windows4_text_services_environment_test.exe [--require-tsf]
//
// --require-tsf (the windows4-probes runners): TSF must start here, outside an
// AppContainer, as the desktop user, so the report's baseline is a working one.
#include "text_services_environment.h"
#include "text_services_check.h"

#include <stdio.h>
#include <string.h>

#include <string>
#include <utility>

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
  printf("%s %s\n", condition ? "PASS" : "FAIL", what);
  if (!condition) ++failures;
}

std::string Described(const wchar_t* name, const wchar_t* user, const wchar_t* package, size_t size = 128) {
  char out[256] = "";
  gesher::input::DescribeTextServicesObjectName(name, wcslen(name), user, package, out, size);
  return out;
}

bool Terminated(const char* text, size_t size) { return memchr(text, '\0', size) != nullptr; }

// A stand-in object directory for DescribeDirectory: many other accounts'
// entries ahead of this account's, as a busy session lists them.
namespace fake {
namespace detail = gesher::input::text_services_environment_detail;
constexpr int kOthers = 300;
std::wstring names[kOthers + 4];
std::wstring types[kOthers + 4];
int count = 0;
NTSTATUS NTAPI OpenDirectory(PHANDLE handle, ACCESS_MASK, POBJECT_ATTRIBUTES) {
  *handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  return 0;
}
// Returns every entry in rounds of at most 40, with STATUS_MORE_ENTRIES.
NTSTATUS NTAPI QueryDirectory(HANDLE, PVOID buffer, ULONG size, BOOLEAN, BOOLEAN restart, PULONG context, PULONG) {
  if (restart) *context = 0;
  if (static_cast<int>(*context) >= count) return static_cast<NTSTATUS>(0x8000001AL);
  auto* entries = static_cast<detail::DirectoryEntry*>(buffer);
  const int round = count - static_cast<int>(*context) < 40 ? count - static_cast<int>(*context) : 40;
  if (sizeof(detail::DirectoryEntry) * (round + 1) > size) return static_cast<NTSTATUS>(0xC0000023L);
  for (int i = 0; i < round; ++i) {
    const int index = static_cast<int>(*context) + i;
    for (auto [field, text] : {std::pair{&entries[i].name, &names[index]}, std::pair{&entries[i].type, &types[index]}}) {
      field->Buffer = const_cast<wchar_t*>(text->c_str());
      field->Length = static_cast<USHORT>(text->size() * sizeof(wchar_t));
      field->MaximumLength = field->Length;
    }
  }
  entries[round] = {};
  *context += round;
  return *context < static_cast<ULONG>(count) ? 0x00000105L : 0;
}
// Only objects named for this account open; the others are denied.
NTSTATUS NTAPI OpenObject(PHANDLE handle, ACCESS_MASK, POBJECT_ATTRIBUTES attributes) {
  const std::wstring name(attributes->ObjectName->Buffer, attributes->ObjectName->Length / sizeof(wchar_t));
  if (name.find(L"-1001") == std::wstring::npos || name.find(L"-10011") != std::wstring::npos) {
    return static_cast<NTSTATUS>(0xC0000022L);
  }
  *handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  return 0;
}
ULONG NTAPI ToError(NTSTATUS status) { return status == static_cast<NTSTATUS>(0xC0000022L) ? 5 : 317; }
}  // namespace fake

}  // namespace

int main(int argc, char** argv) {
  using gesher::input::IsTextServicesObjectName;
  const bool require_tsf = argc == 2 && strcmp(argv[1], "--require-tsf") == 0;
  const wchar_t* user = L"S-1-5-21-111-222-333-1001";
  const wchar_t* package = L"S-1-15-2-1-2-3-4-5-6-7";

  Check(IsTextServicesObjectName(L"CTF.TMD.MutexDefault1", 21), "CTF.* is a text services name");
  Check(IsTextServicesObjectName(L"msctf.serverDefault1", 20), "msctf.* (ctfmon's port) is one, in any case");
  Check(IsTextServicesObjectName(L"MSCTF.Asm.MutexDefault1", 23), "MSCTF.* is one");
  Check(!IsTextServicesObjectName(L"CTFMON", 6), "CTFMON (no dot) is not");
  Check(!IsTextServicesObjectName(L"CTF.", 3), "a name shorter than the prefix is not");
  Check(!IsTextServicesObjectName(nullptr, 0), "no name is not");

  Check(Described(L"CTF.TMD.MutexDefault1", user, package) == "CTF.TMD.MutexDefault1", "a name without a SID is kept");
  Check(Described(L"CTF.TimListCache.FMPDefault1S-1-5-21-111-222-333-1001MUTEX.Default1S-1-5-21-111-222-333-1001",
                  user, package) ==
            "CTF.TimListCache.FMPDefault1<this account>MUTEX.Default1<this account>",
        "this account's SID is named, what follows it kept");
  Check(Described(L"CTF.Asm.MutexDefaultS-1-5-21-111-222-333-10011", user, package) ==
            "CTF.Asm.MutexDefault<another SID>",
        "a SID whose last RID only starts with this account's is another SID");
  Check(Described(L"CTF.Asm.MutexDefaultS-1-5-21-111-222-333-5001", user, package) ==
            "CTF.Asm.MutexDefault<another SID>",
        "another account's SID is hidden whole");
  Check(Described(L"CTF.Asm.MutexDefaultS-1-5-21-111-222-333-1001-7", user, package) ==
            "CTF.Asm.MutexDefault<another SID>",
        "a longer SID that starts with this account's is another SID");
  Check(Described(L"MSCTF.X.S-1-15-2-1-2-3-4-5-6-7", user, package) == "MSCTF.X.<this package>",
        "the package SID is named");
  Check(Described(L"CTF.S-1-5-21-9", nullptr, nullptr) == "CTF.<another SID>", "without own SIDs every SID is hidden");
  Check(Described(L"CTF.a b\\c" L"\x0005" L"d\x00e9", user, package) == "CTF.a?b?c?d?", "other characters become '?'");
  {
    char type[24] = "";
    gesher::input::DescribeTextServicesObjectName(L"ALPC Port", 9, nullptr, nullptr, type, sizeof(type), true);
    Check(std::string(type) == "ALPC Port", "a type name keeps its space");
  }
  const std::string cut = Described(L"CTF.0123456789012345678901234567890123456789", user, package, 16);
  Check(cut.size() == 15 && cut.substr(12) == "...", "a long name is cut to the buffer and marked");
  const std::string sid_cut = Described(L"CTF.S-1-5-21-111-222-333-5001", user, package, 10);
  Check(sid_cut.size() <= 9 && sid_cut.find("S-1") == std::string::npos, "a SID cut by the buffer is still hidden");
  char tiny[1] = {'x'};
  gesher::input::DescribeTextServicesObjectName(L"CTF.X", 5, user, package, tiny, sizeof(tiny));
  Check(tiny[0] == '\0', "a one-byte buffer gets only the terminator");

  {
    // The stand-in directory: 300 other entries, then this account's and
    // package's. Those come first in the report, one by one, and the rest are
    // counted, all within the field.
    namespace detail = gesher::input::text_services_environment_detail;
    for (int i = 0; i < fake::kOthers; ++i) {
      fake::names[i] = (i % 3 == 0 ? L"MSCTF.Other" : L"CTF.Other") + std::to_wstring(i) +
          L"S-1-5-21-111-222-333-" + (i % 2 == 0 ? L"5001" : L"10011");
      fake::types[i] = i % 3 == 0 ? L"ALPC Port" : L"Mutant";
    }
    fake::names[fake::kOthers] = L"CTF.Mine.Default1S-1-5-21-111-222-333-1001";
    fake::types[fake::kOthers] = L"Mutant";
    fake::names[fake::kOthers + 1] = L"MSCTF.Pkg.S-1-15-2-1-2-3-4-5-6-7";
    fake::types[fake::kOthers + 1] = L"Section";
    fake::names[fake::kOthers + 2] = L"Unrelated";
    fake::types[fake::kOthers + 2] = L"Event";
    fake::count = fake::kOthers + 3;
    detail::Native native;
    native.open_directory = fake::OpenDirectory;
    native.query_directory = fake::QueryDirectory;
    native.open_mutant = native.open_section = native.open_event = native.open_semaphore = fake::OpenObject;
    native.query_object = nullptr;
    native.to_error = fake::ToError;
    detail::Token token;
    wcscpy_s(token.user, user);
    wcscpy_s(token.package, package);
    gesher::input::TextServicesEnvironment report;
    size_t used = 0;
    detail::DescribeDirectory(native, "session objects", L"\\fake", token, report.objects, sizeof(report.objects),
                              &used);
    const std::string text = report.objects;
    printf("INFO stand-in directory: %s\n", report.objects);
    Check(text.rfind("session objects: 303 entries, 302 of text services; 2 named for this account or package: "
                     "Mutant CTF.Mine.Default1<this account> opened, Section MSCTF.Pkg.<this package> error 5",
                     0) == 0,
          "this account's and package's entries are listed first");
    Check(text.find("; others: ALPC Port MSCTF.* 100 (100 not opened), Mutant CTF.* 200 (error 5 x200)") !=
              std::string::npos,
          "the others are counted by type and prefix, with a space kept in a type");
    Check(text.find("...") == std::string::npos && text.find("S-1-") == std::string::npos,
          "the listing fits its field and writes no SID");
    Check(strcmp(report.container, "") == 0, "the session's listing leaves the container's field alone");
  }

  // The live report, on this thread's desktop and in its STA.
  const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  Check(SUCCEEDED(apartment), "the test thread joins a single-threaded apartment");
  const gesher::input::TextServicesCheck check = gesher::input::CheckTextServices();
  char described[256];
  gesher::input::DescribeTextServicesCheck(check, described, sizeof(described));
  printf("INFO check: %s\n", described);
  gesher::input::TextServicesEnvironment environment;
  const ULONGLONG started = GetTickCount64();
  gesher::input::ExamineTextServicesEnvironment(&environment);
  const ULONGLONG took = GetTickCount64() - started;
  printf("INFO summary: %s\nINFO objects: %s\nINFO container: %s\nINFO registry: %s\nINFO took %llu ms\n",
         environment.summary, environment.objects, environment.container, environment.registry, took);
  Check(Terminated(environment.summary, sizeof(environment.summary)) &&
            Terminated(environment.objects, sizeof(environment.objects)) &&
            Terminated(environment.registry, sizeof(environment.registry)),
        "every part of the report is terminated");
  Check(strstr(environment.summary, "TF_CreateThreadMgr 0x") == environment.summary, "the summary starts with the direct creation");
  Check(strstr(environment.objects, "session objects: ") == environment.objects, "the objects part starts with the session's");
  Check(Terminated(environment.container, sizeof(environment.container)) &&
            strstr(environment.container, "container objects: ") == environment.container,
        "the container's objects have a part of their own");
  Check(strstr(environment.registry, "HKCU\\Software\\Microsoft\\CTF ") == environment.registry,
        "the registry part starts with this account's CTF key");
  Check(strstr(environment.registry, "HKLM Disable Thread Input Manager") != nullptr, "the machine's TIM switch is read");
  for (const char* part : {environment.summary, environment.objects, environment.container, environment.registry}) {
    Check(strstr(part, "S-1-") == nullptr, "no SID is written");
  }
  Check(took < 5000, "the report takes less than 5 seconds");
  if (require_tsf) {
    Check(check.step == nullptr, "TSF starts for the desktop user outside a container");
    Check(strstr(environment.summary, "TF_CreateThreadMgr 0x00000000") == environment.summary,
          "the direct thread manager is made too");
    // Informational until a runner shows what it gives: not a gate.
    printf("INFO the thread manager in a multithreaded apartment was %s\n",
           strstr(environment.summary, "multithreaded CoCreateInstance 0x00000000") != nullptr ? "made" : "not made");
    Check(strstr(environment.summary, "not contained") != nullptr, "the token is reported as not contained");
    Check(strstr(environment.objects, "session objects: open error") == nullptr, "the session's objects are listed");
    Check(strcmp(environment.container, "container objects: none (not in an AppContainer)") == 0,
          "no container is listed outside one");
  }
  if (SUCCEEDED(apartment)) CoUninitialize();
  printf("%d windows4 text services environment check(s) failed\n", failures);
  return failures == 0 ? 0 : 1;
}
