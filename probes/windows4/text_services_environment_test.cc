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
  Check(Described(L"CTF.TimListCache.FMPDefaultS-1-5-21-111-222-333-10011MUTEX.DefaultS-1-5-21-111-222-333-10011",
                  user, package) ==
            "CTF.TimListCache.FMPDefault<this account>1MUTEX.Default<this account>1",
        "this account's SID is named, the session digit after it kept");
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
  const std::string cut = Described(L"CTF.0123456789012345678901234567890123456789", user, package, 16);
  Check(cut.size() == 15 && cut.substr(12) == "...", "a long name is cut to the buffer and marked");
  const std::string sid_cut = Described(L"CTF.S-1-5-21-111-222-333-5001", user, package, 10);
  Check(sid_cut.size() <= 9 && sid_cut.find("S-1") == std::string::npos, "a SID cut by the buffer is still hidden");
  char tiny[1] = {'x'};
  gesher::input::DescribeTextServicesObjectName(L"CTF.X", 5, user, package, tiny, sizeof(tiny));
  Check(tiny[0] == '\0', "a one-byte buffer gets only the terminator");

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
  printf("INFO summary: %s\nINFO objects: %s\nINFO registry: %s\nINFO took %llu ms\n", environment.summary,
         environment.objects, environment.registry, took);
  Check(Terminated(environment.summary, sizeof(environment.summary)) &&
            Terminated(environment.objects, sizeof(environment.objects)) &&
            Terminated(environment.registry, sizeof(environment.registry)),
        "every part of the report is terminated");
  Check(strstr(environment.summary, "TF_CreateThreadMgr 0x") == environment.summary, "the summary starts with the direct creation");
  Check(strstr(environment.objects, "session objects: ") == environment.objects, "the objects part starts with the session's");
  Check(strstr(environment.registry, "HKCU\\Software\\Microsoft\\CTF ") == environment.registry,
        "the registry part starts with this account's CTF key");
  Check(strstr(environment.registry, "HKLM Disable Thread Input Manager") != nullptr, "the machine's TIM switch is read");
  for (const char* part : {environment.summary, environment.objects, environment.registry}) {
    Check(strstr(part, "S-1-") == nullptr, "no SID is written");
  }
  Check(took < 5000, "the report takes less than 5 seconds");
  if (require_tsf) {
    Check(check.step == nullptr, "TSF starts for the desktop user outside a container");
    Check(strstr(environment.summary, "TF_CreateThreadMgr 0x00000000") == environment.summary,
          "the direct thread manager is made too");
    Check(strstr(environment.summary, "multithreaded CoCreateInstance 0x00000000") != nullptr,
          "and the one in a multithreaded apartment");
    Check(strstr(environment.summary, "not contained") != nullptr, "the token is reported as not contained");
    Check(strstr(environment.objects, "session objects: open error") == nullptr, "the session's objects are listed");
  }
  if (SUCCEEDED(apartment)) CoUninitialize();
  printf("%d windows4 text services environment check(s) failed\n", failures);
  return failures == 0 ? 0 : 1;
}
