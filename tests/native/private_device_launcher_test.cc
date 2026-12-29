// Isolated desktop routing boundary, with explicit IPC and public-shell helper
// stand-ins. Startup synchronization uses the real launcher, temporary receipt
// files and child processes. Actual SCM authentication, Java shell integration,
// private application execution and consent run in installed CI.
#include "../../compat/shell/private_device_launcher.h"
#include "../../compat/shell/account_reply.h"
#include "../../compat/usb_storage/private_device_control.h"
#include "../../compat/usb_storage/private_device_wire.h"
#include "../../compat/usb_storage/protected_process_environment.h"
#include "../../compat/usb_storage/published_device_file.h"
#include "../../compat/usb_storage/confirmed_install_inputs.h"
#include "../../compat/framework/held_installation_code.h"
#include <aclapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <fcntl.h>
#include <io.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace gesher::usb_storage;
PrivateDeviceRequest captured;
DWORD transport = ERROR_SUCCESS, response = ERROR_ACCESS_DENIED;
std::string response_output;
bool echo_request = false;  // elevated test child only: answer with the request it received
bool portable_prompt = false;  // elevated test child only: the device asks for a new portable password
int calls = 0, checks = 0;
struct SyncReplies {
  bool enabled = false;
  DWORD list_transport = ERROR_SUCCESS, list_status = ERROR_SUCCESS;
  PortableUnlockPrompt list_prompt = PortableUnlockPrompt::kNone;
  std::string list_output = "package\torg.example.first\tFirst\npackage\torg.example.second\tSecond\n";
  std::u16string failed_package;            // the device refuses its receipt
  std::u16string unreachable_package;       // its receipt request fails in transport
  std::u16string busy_package;              // the device answers its receipt request with busy_status
  DWORD busy_status = ERROR_BUSY;
  DWORD status_transport = ERROR_SUCCESS;
  int ready_statuses = -1;                  // status replies "ready" this many times (-1: always), then "stopped"
  std::wstring publish_lock;                // asked for a receipt while this file did not exist:
  int unlocked_queries = 0;                 //   counted here
  bool catch_up_probe = false;              // requests come from a catch-up process: check its state
  int probes = 0;
  ULONGLONG receipt_tick = 0;               // when the last receipt was asked for
  std::vector<PrivateDeviceRequest> requests;
} sync_replies;
std::atomic<int> ensure_requests{0};  // read by fixture threads
std::atomic<int> receipt_queries{0};  // read by fixture threads
std::atomic<int> list_requests{0};    // read by fixture threads
std::atomic<bool> device_stopped{false};  // set by fixture threads: status answers "stopped"
void Check(bool value, const char* message) {
  ++checks;
  if (!value) { std::fprintf(stderr, "FAIL private desktop route: %s\n", message); std::exit(1); }
}
std::optional<int> Route(std::initializer_list<const wchar_t*> arguments) {
  std::vector<std::wstring> owned{L"isolated-routing-fixture.exe"};
  for (const auto* argument : arguments) owned.emplace_back(argument);
  std::vector<wchar_t*> argv;
  for (auto& argument : owned) argv.push_back(argument.data());
  return gesher::shell::RoutePrivateDevice(static_cast<int>(argv.size()), argv.data());
}
// The launch's hidden public-shell catch-up: its process creation is recorded,
// never performed, and the test runs the recorded command line in-process.
struct CatchUpStart {
  std::wstring executable, command;
  DWORD flags = 0;
  BOOL inherit = TRUE;
};
struct CatchUpFixture {
  std::vector<CatchUpStart> starts;
  TOKEN_ELEVATION_TYPE elevation = TokenElevationTypeDefault;  // the launching token's
  DWORD failure = ERROR_SUCCESS;  // CreateProcess fails
  std::wstring pending_lock;      // a lock file that stays pending deletion
  ULONGLONG pending_until = 0;    // until this tick
} catch_up;
std::vector<std::wstring> CommandArguments(const std::wstring& command) {
  int count = 0;
  wchar_t** split = CommandLineToArgvW(command.c_str(), &count);
  std::vector<std::wstring> result;
  for (int i = 0; split && i < count; ++i) result.emplace_back(split[i]);
  if (split) LocalFree(split);
  return result;
}
}
namespace gesher::shell {
BOOL StartCatchUpFixture(const std::wstring& executable, const std::wstring& command,
                         DWORD flags, BOOL inherit_handles);
TOKEN_ELEVATION_TYPE ElevationTypeFixture();
BOOL StartCatchUpFixture(const std::wstring& executable, const std::wstring& command,
                         DWORD flags, BOOL inherit_handles) {
  wchar_t module[32768]{};
  const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
  const auto argv = CommandArguments(command);
  Check(length && length < std::size(module) && executable == module && argv.size() >= 4 &&
      argv[0] == executable && argv[1] == L"--private-profile" && argv[3] == L"public-shell-catch-up",
      "the catch-up runs this same image with an explicit profile");
  // An empty profile is the real %LOCALAPPDATA%\Gesher, which no check selects.
  Check(argv.size() >= 4 && !argv[2].empty(), "the catch-up never names the real profile in this test");
  Check(!inherit_handles && (flags & DETACHED_PROCESS) && (flags & CREATE_BREAKAWAY_FROM_JOB) &&
      !(flags & (CREATE_NEW_CONSOLE | CREATE_NO_WINDOW)),
      "the catch-up shares no handle or console and leaves the launch's job");
  catch_up.starts.push_back({executable, command, flags, inherit_handles});
  if (catch_up.failure != ERROR_SUCCESS) { SetLastError(catch_up.failure); return FALSE; }
  return TRUE;
}
TOKEN_ELEVATION_TYPE ElevationTypeFixture() { return catch_up.elevation; }
bool LockPendingDeletionFixture(const std::wstring& path);
DWORD CyclePublishLockFixture(const std::wstring& cache, DWORD hold_ms, volatile LONG* stop);
bool LockPendingDeletionFixture(const std::wstring& path) {
  return CompareStringOrdinal(path.c_str(), -1, catch_up.pending_lock.c_str(), -1, TRUE) == CSTR_EQUAL &&
      GetTickCount64() < catch_up.pending_until;
}
}
namespace {
// Runs a catch-up command line in this process, as its own process would
// start: with standard handle values that name nothing here (its creator's),
// in another current directory and with the launch's error file. This
// process's own are restored afterwards.
std::optional<int> CatchUpRoute(std::vector<std::wstring> owned) {
  constexpr DWORD kStandard[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
  HANDLE saved[3]{}, stale[3]{};
  for (int i = 0; i < 3; ++i) {
    saved[i] = GetStdHandle(kStandard[i]);
    stale[i] = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x7ff0 + 4 * i));
    SetStdHandle(kStandard[i], stale[i]);
  }
  wchar_t directory[32768]{}, temp[32768]{}, error_file[32768]{};
  Check(GetCurrentDirectoryW(static_cast<DWORD>(std::size(directory)), directory) &&
      GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) && SetCurrentDirectoryW(temp),
      "the catch-up starts in its launch's current directory");
  const DWORD error_length = GetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", error_file,
      static_cast<DWORD>(std::size(error_file)));
  Check(error_length < std::size(error_file) &&
      SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", (std::wstring(temp) + L"gesher-no-launch-error").c_str()),
      "the catch-up inherits its launch's error file");
  sync_replies.catch_up_probe = true;
  std::vector<wchar_t*> argv;
  for (auto& argument : owned) argv.push_back(argument.data());
  const auto result = gesher::shell::RoutePrivateDevice(static_cast<int>(argv.size()), argv.data());
  sync_replies.catch_up_probe = false;
  for (int i = 0; i < 3; ++i) {
    const HANDLE replaced = GetStdHandle(kStandard[i]);
    if (replaced && replaced != INVALID_HANDLE_VALUE && replaced != stale[i]) CloseHandle(replaced);
    SetStdHandle(kStandard[i], saved[i]);
  }
  Check(SetCurrentDirectoryW(directory) &&
      SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", error_length ? error_file : nullptr),
      "restore this process's directory and environment");
  return result;
}
std::optional<int> RunCatchUp(const CatchUpStart& start) { return CatchUpRoute(CommandArguments(start.command)); }
std::optional<int> CatchUp(const std::wstring& profile) {
  return CatchUpRoute({L"isolated-routing-fixture.exe", L"--private-profile", profile, L"public-shell-catch-up"});
}
// What a catch-up process prepares before its first request: inheritable NUL
// standard handles for its helpers, its executable's folder as the current
// directory, and no launch error file.
void CatchUpProcessProbe() {
  ++sync_replies.probes;
  for (const DWORD standard : {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE}) {
    const HANDLE handle = GetStdHandle(standard);
    DWORD flags = 0;
    Check(handle && handle != INVALID_HANDLE_VALUE && GetFileType(handle) == FILE_TYPE_CHAR &&
        GetHandleInformation(handle, &flags) && (flags & HANDLE_FLAG_INHERIT),
        "the catch-up process's standard handles are inheritable NUL handles");
  }
  wchar_t module[32768]{}, current[32768]{};
  const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
  std::wstring folder(module, length);
  folder.resize(folder.find_last_of(L'\\'));
  Check(GetCurrentDirectoryW(static_cast<DWORD>(std::size(current)), current) &&
      CompareStringOrdinal(current, -1, folder.c_str(), -1, TRUE) == CSTR_EQUAL,
      "the catch-up process runs in its executable's folder");
  SetLastError(ERROR_SUCCESS);
  Check(!GetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", nullptr, 0) && GetLastError() == ERROR_ENVVAR_NOT_FOUND,
      "the catch-up process passes no launch error file on");
}
// Holds a public shell lock as another process would: no sharing, deleted on close.
HANDLE HoldLock(const std::wstring& path) {
  return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
      FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
}
DWORD WINAPI ReleaseLockLater(void* lock) {
  Sleep(400);
  CloseHandle(static_cast<HANDLE>(lock));
  return 0;
}
bool SetAge(const std::wstring& path, ULONGLONG hundred_nanoseconds) {
  HANDLE file = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  FILETIME now{}; GetSystemTimeAsFileTime(&now);
  const ULONGLONG then = ((static_cast<ULONGLONG>(now.dwHighDateTime) << 32) | now.dwLowDateTime) -
      hundred_nanoseconds;
  FILETIME stamp{static_cast<DWORD>(then), static_cast<DWORD>(then >> 32)};
  const bool ok = SetFileTime(file, nullptr, nullptr, &stamp);
  CloseHandle(file);
  return ok;
}
constexpr ULONGLONG kHour = 60ULL * 60 * 10000000;
std::string PublicReceipt(const std::string& package) {
  return "format=Gesher public shell v1\npackage=" + package +
      "\nowner=00000000-0000-0000-0000-000000000001\nlabel=Startup fixture\n"
      "version_code=1\nversion_name=1.0\nlauncher=" +
      (package == "org.example.first" ? "true" : "false") + "\nschemes=\nicon=\n";
}
bool IsFile(const std::wstring& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}
bool ReadText(const std::wstring& path, std::string* text) {
  // The launcher still owns the receipt with write access while its helper reads it.
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  bool ok = GetFileSizeEx(file, &size) && size.QuadPart >= 0 && size.QuadPart <= 65536;
  if (ok) {
    text->resize(static_cast<size_t>(size.QuadPart));
    DWORD count = 0;
    ok = ReadFile(file, text->data(), static_cast<DWORD>(text->size()), &count, nullptr) &&
        count == text->size();
  }
  CloseHandle(file);
  return ok;
}
bool WriteText(const std::wstring& path, const std::string& text) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD count = 0;
  const bool ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &count, nullptr) &&
      count == text.size();
  CloseHandle(file);
  return ok;
}
bool MakeDirectory(const std::wstring& path) {
  if (CreateDirectoryW(path.c_str(), nullptr)) return true;
  if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}
int PublicShellHelper(int argc, wchar_t** argv) {
  // Reject an unexpected --desktop-shortcut as well as any other operation.
  if (argc != 5 || std::wstring(argv[2]) != L"sync") return ERROR_INVALID_PARAMETER;
  wchar_t expected[32768]{};
  const DWORD length = GetEnvironmentVariableW(L"GESHER_TEST_PUBLIC_SHELL_CACHE", expected, std::size(expected));
  if (!length || length >= std::size(expected) ||
      CompareStringOrdinal(expected, -1, argv[4], -1, TRUE) != CSTR_EQUAL)
    return ERROR_INVALID_PARAMETER;
  std::string receipt;
  if (!ReadText(argv[3], &receipt)) return ERROR_READ_FAULT;
  std::wstring package;
  if (receipt == PublicReceipt("org.example.first")) package = L"org.example.first";
  else if (receipt == PublicReceipt("org.example.second")) package = L"org.example.second";
  else return ERROR_INVALID_DATA;
  const std::wstring cache(argv[4]);
  if (package == L"org.example.second" && IsFile(cache + L"\\.fail-helper-second"))
    return ERROR_WRITE_FAULT;
  if (!MakeDirectory(cache) || !MakeDirectory(cache + L"\\" + package)) return ERROR_CANNOT_MAKE;
  return WriteText(cache + L"\\" + package + L"\\metadata.properties", receipt)
      ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
}
struct SyncFixture {
  std::wstring profile, cache, marker, attempt, bootstrap_lock, publish_lock;
  explicit SyncFixture(const wchar_t* name) {
    wchar_t temp[32768]{};
    Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "startup fixture temporary root");
    profile = std::wstring(temp) + L"gesher start sync " + std::to_wstring(GetCurrentProcessId()) + L" " + name;
    cache = profile + L"\\public-shell";
    marker = cache + L"\\.packages-synced-v1";
    attempt = cache + L"\\.packages-sync-attempt";
    bootstrap_lock = cache + L"\\.bootstrap.lock";
    publish_lock = cache + L"\\.publish.lock";
    Check(CreateDirectoryW(profile.c_str(), nullptr), "create fresh owned startup profile");
    Check(SetEnvironmentVariableW(L"GESHER_PROFILE", profile.c_str()) &&
        SetEnvironmentVariableW(L"GESHER_TEST_PUBLIC_SHELL_CACHE", cache.c_str()), "select isolated startup profile");
    sync_replies = {}; sync_replies.enabled = true; sync_replies.publish_lock = publish_lock;
    receipt_queries = 0; list_requests = 0; device_stopped = false;
    transport = response = ERROR_SUCCESS;
    catch_up = {};
  }
  ~SyncFixture() {
    for (const auto* package : {L"org.example.first", L"org.example.second"}) {
      const auto directory = cache + L"\\" + package;
      const auto metadata = directory + L"\\metadata.properties";
      if (IsFile(metadata)) Check(DeleteFileW(metadata.c_str()), "remove owned helper metadata");
      if (GetFileAttributesW(directory.c_str()) != INVALID_FILE_ATTRIBUTES)
        Check(RemoveDirectoryW(directory.c_str()), "remove owned package directory");
    }
    for (const auto& path : {marker, attempt, cache + L"\\.fail-helper-second"})
      if (IsFile(path)) Check(DeleteFileW(path.c_str()), "remove owned startup fixture state");
    Check(!IsFile(bootstrap_lock) && !IsFile(publish_lock), "no public shell lock outlives its holder");
    Check(sync_replies.unlocked_queries == 0, "every package's receipt is asked for under the publish lock");
    if (GetFileAttributesW(cache.c_str()) != INVALID_FILE_ATTRIBUTES)
      Check(RemoveDirectoryW(cache.c_str()), "remove empty public cache");
    Check(RemoveDirectoryW(profile.c_str()), "remove owned startup profile");
    SetEnvironmentVariableW(L"GESHER_PROFILE", nullptr);
    SetEnvironmentVariableW(L"GESHER_TEST_PUBLIC_SHELL_CACHE", nullptr);
    sync_replies.enabled = false;
  }
  void Requests(std::initializer_list<PrivateDeviceOperation> expected) const {
    Check(sync_replies.requests.size() == expected.size() &&
        std::equal(expected.begin(), expected.end(), sync_replies.requests.begin(),
            [](auto operation, const auto& request) { return operation == request.operation; }),
        "startup makes exactly the expected IPC calls");
    for (const auto& request : sync_replies.requests) {
      const std::wstring selected(request.profile.begin(), request.profile.end());
      Check(CompareStringOrdinal(selected.c_str(), -1, profile.c_str(), -1, TRUE) == CSTR_EQUAL,
          "all startup requests keep the selected profile");
    }
    sync_replies.requests.clear();
  }
  bool Metadata(const wchar_t* package) const {
    std::string text;
    const std::wstring name(package);
    return ReadText(cache + L"\\" + name + L"\\metadata.properties", &text) &&
        text == PublicReceipt(std::string(name.begin(), name.end()));
  }
};
void StartSynchronization() {
  using Op = PrivateDeviceOperation;
  {
    SyncFixture fixture(L"partial");
    Check(MakeDirectory(fixture.cache) && MakeDirectory(fixture.cache + L"\\org.example.first") &&
        WriteText(fixture.cache + L"\\org.example.first\\metadata.properties", ""),
        "seed one incomplete package entry from an earlier launch");
    sync_replies.failed_package = u"org.example.second";
    Check(Route({L"start"}) == ERROR_SUCCESS, "package sync failure does not undo a successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && !fixture.Metadata(L"org.example.second") &&
        !IsFile(fixture.marker), "partial cache is repaired but incomplete synchronization is not committed");
    sync_replies.failed_package.clear();
    Check(Route({L"start"}) == ERROR_SUCCESS, "next start retries incomplete package synchronization");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second") &&
        IsFile(fixture.marker), "both launchable and non-launchable packages are published before completion");
    Check(Route({L"start"}) == ERROR_SUCCESS, "completed synchronization keeps the fast startup path");
    fixture.Requests({Op::kEnsureDevice});
    Check(WriteText(fixture.marker, ""), "simulate a truncated completion record");
    Check(Route({L"start"}) == ERROR_SUCCESS, "a truncated completion record does not suppress recovery");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(Route({L"start"}) == ERROR_SUCCESS, "recovery writes a usable completion record");
    fixture.Requests({Op::kEnsureDevice});
  }
  {
    SyncFixture fixture(L"list errors");
    sync_replies.list_transport = ERROR_TIMEOUT;
    Check(Route({L"start"}) == ERROR_SUCCESS, "list transport failure preserves the successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList});
    Check(!IsFile(fixture.marker), "transport failure cannot mark synchronization complete");
    sync_replies.list_transport = ERROR_SUCCESS; sync_replies.list_status = ERROR_ACCESS_DENIED;
    Check(Route({L"start"}) == ERROR_SUCCESS, "list service failure preserves the successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList});
    Check(!IsFile(fixture.marker), "service failure cannot mark synchronization complete");
    sync_replies.list_status = ERROR_SUCCESS;
    Check(Route({L"start"}) == ERROR_SUCCESS, "list failure is retried on the following start");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second") &&
        IsFile(fixture.marker), "list recovery publishes every package");
  }
  {
    SyncFixture fixture(L"helper failure");
    const auto blocker = fixture.cache + L"\\.fail-helper-second";
    Check(MakeDirectory(fixture.cache) && WriteText(blocker, ""), "arrange an isolated helper write failure");
    Check(Route({L"start"}) == ERROR_SUCCESS, "helper failure does not undo a successful start");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && !fixture.Metadata(L"org.example.second") &&
        !IsFile(fixture.marker), "a failed child helper cannot complete synchronization");
    Check(DeleteFileW(blocker.c_str()), "remove the isolated helper failure");
    Check(Route({L"start"}) == ERROR_SUCCESS, "next start retries after a child helper failure");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.second") && IsFile(fixture.marker), "helper recovery commits the complete cache");
  }
  {
    SyncFixture fixture(L"empty");
    sync_replies.list_output.clear();
    Check(Route({L"start"}) == ERROR_SUCCESS, "start with no installed packages succeeds");
    fixture.Requests({Op::kEnsureDevice, Op::kList});
    Check(IsFile(fixture.marker) && !fixture.Metadata(L"org.example.first"),
        "a successfully enumerated empty device completes without a package helper");
    Check(Route({L"start"}) == ERROR_SUCCESS, "an empty device does not repeat enumeration on every start");
    fixture.Requests({Op::kEnsureDevice});
  }
  {
    SyncFixture fixture(L"profile selection");
    response = ERROR_ACCESS_DENIED;
    Check(Route({L"start"}) == ERROR_ACCESS_DENIED, "a refused start does not attempt public synchronization");
    fixture.Requests({Op::kEnsureDevice});
    response = ERROR_SUCCESS;
    Check(Route({L"--private-elevated", L"--private-profile", fixture.profile.c_str(), L"start"}) == ERROR_SUCCESS,
        "the elevated preparation child does not integrate the desktop");
    fixture.Requests({Op::kEnsureDevice});
    Check(!IsFile(fixture.marker), "refused and elevated-only starts do not create completion records");
    const auto unselected = fixture.profile + L"\\unselected";
    Check(CreateDirectoryW(unselected.c_str(), nullptr) &&
        SetEnvironmentVariableW(L"GESHER_PROFILE", unselected.c_str()), "select a different environment profile");
    Check(Route({L"--private-profile", fixture.profile.c_str(), L"start"}) == ERROR_SUCCESS,
        "an explicit profile overrides the environment for public synchronization");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second") &&
        IsFile(fixture.marker) &&
        GetFileAttributesW((unselected + L"\\public-shell").c_str()) == INVALID_FILE_ATTRIBUTES,
        "metadata and completion record belong to the requested profile only");
    Check(RemoveDirectoryW(unselected.c_str()), "remove unused environment profile");
  }
  {
    // Issue 902: an upgraded device first started by an app's shortcut, never
    // by "start". The launch publishes its app and returns; a hidden process of
    // its own publishes the rest of the device.
    SyncFixture fixture(L"launch");
    response_output = "launched\torg.example.first\t1\n";
    response = 1;
    Check(Route({L"launch", L"org.example.first"}) == 1, "a failed launch keeps its status");
    fixture.Requests({Op::kLaunch});
    Check(catch_up.starts.empty() && !IsFile(fixture.marker), "a failed launch does not synchronize the desktop");
    response = ERROR_SUCCESS;
    sync_replies.failed_package = u"org.example.second";
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS,
        "the catch-up does not change a successful launch");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    Check(catch_up.starts.size() == 1 && fixture.Metadata(L"org.example.first") &&
        !fixture.Metadata(L"org.example.second"),
        "the launch publishes its own app and leaves the rest to the catch-up process");
    const auto arguments = CommandArguments(catch_up.starts[0].command);
    Check(arguments.size() == 6 && arguments[4] == L"--published" && arguments[5] == L"org.example.first" &&
        CompareStringOrdinal(arguments[2].c_str(), -1, fixture.profile.c_str(), -1, TRUE) == CSTR_EQUAL,
        "the catch-up keeps the launch's profile and skips the app the launch published");
    Check(RunCatchUp(catch_up.starts[0]) == ERROR_READ_FAULT, "the catch-up process reports its package failure");
    // It confirms that the device still runs before each request that would
    // start it, and before it records a package's own failure.
    fixture.Requests({Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell, Op::kStatus});
    Check(sync_replies.probes == 5, "the catch-up prepared its process before its first request");
    Check(fixture.Metadata(L"org.example.first") && !fixture.Metadata(L"org.example.second") &&
        !IsFile(fixture.marker) && IsFile(fixture.attempt),
        "an incomplete catch-up is not committed and records its attempt");
    sync_replies.failed_package.clear();
    catch_up.starts.clear();
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS, "a launch within the back-off succeeds");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    Check(catch_up.starts.empty() && !IsFile(fixture.marker),
        "a recent attempt holds later launches' catch-up off");
    Check(CatchUp(fixture.profile) == ERROR_SUCCESS,
        "a catch-up process started within the back-off ends");
    fixture.Requests({});
    Check(SetAge(fixture.attempt, 5 * kHour), "let the back-off pass");
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS, "the next launch after the back-off");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    Check(catch_up.starts.size() == 1 && RunCatchUp(catch_up.starts[0]) == ERROR_SUCCESS,
        "the catch-up is retried once the back-off passed");
    fixture.Requests({Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second") &&
        IsFile(fixture.marker) && !IsFile(fixture.attempt),
        "a launch's catch-up publishes the apps that were not launched and clears its attempt");
    catch_up.starts.clear();
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS, "completed synchronization keeps launches fast");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    Check(catch_up.starts.empty(), "a completed synchronization starts no catch-up");
    Check(Route({L"start"}) == ERROR_SUCCESS, "a later start sees the catch-up's completion record");
    fixture.Requests({Op::kEnsureDevice});
    response_output.clear();
  }
  {
    // "start" retries a failure the launches are holding off.
    SyncFixture fixture(L"start retry");
    sync_replies.failed_package = u"org.example.second";
    response_output = "launched\torg.example.first\t1\n";
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1 &&
        RunCatchUp(catch_up.starts[0]) == ERROR_READ_FAULT, "a failed catch-up");
    fixture.Requests({Op::kLaunch, Op::kPublicShell, Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell,
        Op::kStatus});
    response_output.clear();
    sync_replies.failed_package.clear();
    Check(IsFile(fixture.attempt) && Route({L"start"}) == ERROR_SUCCESS,
        "start ignores the launches' back-off");
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(IsFile(fixture.marker) && !IsFile(fixture.attempt), "start completes synchronization");
  }
  {
    // Concurrent catch-ups: a second one leaves the work to the one running,
    // "start" waits for it, and package registrations never overlap.
    SyncFixture fixture(L"locks");
    response_output = "launched\torg.example.first\t1\n";
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1,
        "a launch starts its catch-up");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    response_output.clear();
    HANDLE running = HoldLock(fixture.bootstrap_lock);
    Check(running != INVALID_HANDLE_VALUE, "another catch-up is running");
    const ULONGLONG skipped = GetTickCount64();
    Check(RunCatchUp(catch_up.starts[0]) == ERROR_SUCCESS, "a second catch-up ends without error");
    Check(GetTickCount64() - skipped < 1000, "a second catch-up does not wait for the running one");
    fixture.Requests({});
    Check(!IsFile(fixture.marker) && !IsFile(fixture.attempt),
        "a skipped catch-up neither synchronizes nor uses the back-off");
    HANDLE releaser = CreateThread(nullptr, 0, ReleaseLockLater, running, 0, nullptr);
    Check(releaser != nullptr, "the running catch-up ends shortly");
    const ULONGLONG waited = GetTickCount64();
    Check(Route({L"start"}) == ERROR_SUCCESS, "start during a running catch-up");
    Check(GetTickCount64() - waited >= 300, "start waits for the running catch-up");
    WaitForSingleObject(releaser, INFINITE); CloseHandle(releaser);
    fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(IsFile(fixture.marker), "start then finishes what the catch-up left");
    HANDLE publishing = HoldLock(fixture.publish_lock);
    Check(publishing != INVALID_HANDLE_VALUE, "another process is registering a package");
    releaser = CreateThread(nullptr, 0, ReleaseLockLater, publishing, 0, nullptr);
    Check(releaser != nullptr, "that registration ends shortly");
    response_output = "launched\torg.example.second\t1\n";
    const ULONGLONG registered = GetTickCount64();
    Check(Route({L"launch", L"org.example.second"}) == ERROR_SUCCESS && fixture.Metadata(L"org.example.second"),
        "a launch publishes its app after the other registration");
    Check(GetTickCount64() - registered >= 300, "a launch waits for another package registration");
    WaitForSingleObject(releaser, INFINITE); CloseHandle(releaser);
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    response_output.clear();
  }
  {
    SyncFixture fixture(L"catch-up guards");
    response_output = "launched\torg.example.first\t1\n";
    catch_up.elevation = TokenElevationTypeFull;
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.empty(),
        "an elevated launch leaves the catch-up to an ordinary launch or start");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    Check(CatchUp(fixture.profile) == ERROR_SUCCESS,
        "a catch-up process in the elevated half of a split token ends");
    fixture.Requests({});
    // An administrator without a split token (UAC off, the built-in
    // Administrator) is elevated in every launch, and a limited token is the
    // ordinary one: both run the catch-up.
    for (const auto type : {TokenElevationTypeDefault, TokenElevationTypeLimited}) {
      catch_up.elevation = type;
      Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1,
          "a launch without the elevated half of a split token starts the catch-up");
      fixture.Requests({Op::kLaunch, Op::kPublicShell});
      sync_replies.list_output.clear();  // the catch-up then completes with nothing to publish
      Check(!catch_up.starts.empty() && RunCatchUp(catch_up.starts[0]) == ERROR_SUCCESS && IsFile(fixture.marker),
          "the catch-up process runs for that token too");
      fixture.Requests({Op::kStatus, Op::kList});
      Check(DeleteFileW(fixture.marker.c_str()), "forget the completed synchronization");
      catch_up.starts.clear();
    }
    catch_up.failure = ERROR_ACCESS_DENIED;
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1,
        "a catch-up that cannot start does not change the launch's status");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    response_output.clear();
    for (const auto& arguments : std::vector<std::vector<const wchar_t*>>{
             {L"--private-elevated", L"--private-profile", fixture.profile.c_str(), L"public-shell-catch-up"},
             {L"--private-profile", fixture.profile.c_str(), L"public-shell-catch-up", L"--published"},
             {L"--private-profile", fixture.profile.c_str(), L"public-shell-catch-up", L"--published", L"a b"},
             {L"--private-profile", fixture.profile.c_str(), L"public-shell-catch-up", L"extra", L"a"}}) {
      std::vector<std::wstring> owned{L"isolated-routing-fixture.exe"};
      for (const auto* argument : arguments) owned.emplace_back(argument);
      std::vector<wchar_t*> argv;
      for (auto& argument : owned) argv.push_back(argument.data());
      Check(gesher::shell::RoutePrivateDevice(static_cast<int>(argv.size()), argv.data()) == ERROR_INVALID_PARAMETER,
          "the catch-up accepts only its own arguments, never elevated");
    }
    fixture.Requests({});
    Check(!IsFile(fixture.marker) && !IsFile(fixture.attempt), "rejected catch-ups change nothing");
  }
  {
    // The user stops the device after the launch: the catch-up never starts it
    // again, and the next launch retries.
    SyncFixture fixture(L"stopped device");
    Check(MakeDirectory(fixture.cache) && WriteText(fixture.attempt, "") && SetAge(fixture.attempt, 5 * kHour),
        "an expired attempt record");
    sync_replies.ready_statuses = 0;
    Check(CatchUp(fixture.profile) == ERROR_SUCCESS,
        "a catch-up for a stopped device ends without error");
    fixture.Requests({Op::kStatus});
    Check(!IsFile(fixture.marker) && !IsFile(fixture.attempt),
        "a stopped device is neither listed nor holds the next launch off");
    sync_replies.ready_statuses = 2;
    Check(CatchUp(fixture.profile) == ERROR_SUCCESS,
        "a catch-up whose device stops midway ends without error");
    fixture.Requests({Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell, Op::kStatus});
    Check(fixture.Metadata(L"org.example.first") && !fixture.Metadata(L"org.example.second") &&
        !IsFile(fixture.marker) && !IsFile(fixture.attempt),
        "the catch-up stops at the first package after the device stopped");
    sync_replies.ready_statuses = -1; sync_replies.status_transport = ERROR_PIPE_BUSY;
    Check(CatchUp(fixture.profile) == ERROR_PIPE_BUSY,
        "a catch-up that cannot ask for the device's state reports it");
    fixture.Requests({Op::kStatus});
    Check(!IsFile(fixture.attempt), "an unanswered state request does not hold the next launch off");
    sync_replies.status_transport = ERROR_SUCCESS;
    Check(CatchUp(fixture.profile) == ERROR_SUCCESS &&
        IsFile(fixture.marker), "a later catch-up completes");
    fixture.Requests({Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell, Op::kStatus, Op::kPublicShell});
  }
  {
    // Failing to reach the device is retried by the next launch; only a
    // package's own failure holds launches off.
    SyncFixture fixture(L"transient");
    response_output = "launched\torg.example.first\t1\n";
    for (const DWORD failure : {DWORD{ERROR_BUSY}, DWORD{ERROR_SERVICE_NOT_ACTIVE}}) {
      sync_replies.list_transport = failure;
      Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1 &&
          RunCatchUp(catch_up.starts[0]) == static_cast<int>(failure), "the catch-up cannot reach the device");
      fixture.Requests({Op::kLaunch, Op::kPublicShell, Op::kStatus, Op::kList});
      Check(!IsFile(fixture.attempt) && !IsFile(fixture.marker), "a transport failure does not hold launches off");
      catch_up.starts.clear();
    }
    sync_replies.list_transport = ERROR_SUCCESS; sync_replies.list_status = ERROR_ACCESS_DENIED;
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1 &&
        RunCatchUp(catch_up.starts[0]) == ERROR_ACCESS_DENIED, "the device refuses the list");
    fixture.Requests({Op::kLaunch, Op::kPublicShell, Op::kStatus, Op::kList});
    Check(!IsFile(fixture.attempt), "a refused list does not hold launches off");
    catch_up.starts.clear();
    sync_replies.list_status = ERROR_SUCCESS; sync_replies.unreachable_package = u"org.example.second";
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1 &&
        RunCatchUp(catch_up.starts[0]) == ERROR_BUSY, "a package's request cannot reach the device");
    fixture.Requests({Op::kLaunch, Op::kPublicShell, Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell});
    Check(!IsFile(fixture.attempt) && !fixture.Metadata(L"org.example.second"),
        "a package that could not be asked for does not hold launches off");
    catch_up.starts.clear();
    sync_replies.unreachable_package.clear();
    // The device's own answer that it is busy, aborted the request or is
    // stopping or starting (the authority's reply status, not a transport
    // failure) on the last package: retried by the next launch.
    sync_replies.busy_package = u"org.example.second";
    for (const DWORD busy : {DWORD{ERROR_BUSY}, DWORD{ERROR_OPERATION_ABORTED}, DWORD{ERROR_NOT_READY},
                             DWORD{ERROR_SERVICE_NOT_ACTIVE}}) {
      sync_replies.busy_status = busy;
      Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1 &&
          RunCatchUp(catch_up.starts[0]) == static_cast<int>(busy), "the device answers a package's request busy");
      fixture.Requests({Op::kLaunch, Op::kPublicShell, Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell});
      Check(!IsFile(fixture.attempt) && !IsFile(fixture.marker) && !fixture.Metadata(L"org.example.second"),
          "a busy, aborted or not-ready answer does not hold launches off");
      catch_up.starts.clear();
    }
    sync_replies.busy_package.clear();
    // A package's own failure while the device stops: the failure may be the
    // stop's, so the next launch retries.
    sync_replies.failed_package = u"org.example.second";
    sync_replies.ready_statuses = 2;  // before the list and before the package
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1 &&
        RunCatchUp(catch_up.starts[0]) == ERROR_READ_FAULT, "a package fails as the device stops");
    fixture.Requests({Op::kLaunch, Op::kPublicShell, Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell,
        Op::kStatus});
    Check(!IsFile(fixture.attempt) && !IsFile(fixture.marker),
        "a failure followed by a stopped device does not hold launches off");
    sync_replies.failed_package.clear(); sync_replies.ready_statuses = -1;
    catch_up.starts.clear();
    // Locked portable data: the hidden process never shows the password prompt.
    sync_replies.unreachable_package.clear();
    sync_replies.list_prompt = PortableUnlockPrompt::kUnlock; sync_replies.list_status = ERROR_INVALID_PASSWORD;
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1,
        "a launch starts the catch-up");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    struct PromptWatch {
      DWORD thread = GetCurrentThreadId();
      volatile LONG stop = 0, prompts = 0;
    } watch;
    HANDLE watcher = CreateThread(nullptr, 0, [](void* context) -> DWORD {
      auto* watched = static_cast<PromptWatch*>(context);
      while (!InterlockedCompareExchange(&watched->stop, 0, 0)) {
        EnumThreadWindows(watched->thread, [](HWND window, LPARAM state) -> BOOL {
          wchar_t name[16]{};
          if (GetClassNameW(window, name, static_cast<int>(std::size(name))) && std::wstring(name) == L"#32770") {
            InterlockedIncrement(&reinterpret_cast<PromptWatch*>(state)->prompts);
            PostMessageW(window, WM_CLOSE, 0, 0);
          }
          return TRUE;
        }, reinterpret_cast<LPARAM>(watched));
        Sleep(20);
      }
      return 0;
    }, &watch, 0, nullptr);
    Check(watcher != nullptr, "watch for a password prompt");
    Check(RunCatchUp(catch_up.starts[0]) == ERROR_CANCELLED, "locked portable data cancels the catch-up");
    InterlockedExchange(&watch.stop, 1);
    WaitForSingleObject(watcher, INFINITE); CloseHandle(watcher);
    Check(watch.prompts == 0 && !captured.portable_unlock, "the catch-up never prompts for the portable password");
    fixture.Requests({Op::kStatus, Op::kList});
    Check(!IsFile(fixture.attempt) && !IsFile(fixture.marker), "locked portable data does not hold launches off");
    sync_replies.list_prompt = PortableUnlockPrompt::kNone; sync_replies.list_status = ERROR_SUCCESS;
    catch_up.starts.clear();
    response_output.clear();
  }
  {
    // A launch whose own app could not be published leaves it to the catch-up.
    SyncFixture fixture(L"launch publish failure");
    response_output = "launched\torg.example.first\t1\n";
    sync_replies.failed_package = u"org.example.first";
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && catch_up.starts.size() == 1,
        "a launch whose app was not published");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    Check(CommandArguments(catch_up.starts[0].command).size() == 4,
        "the catch-up does not skip an app that the launch failed to publish");
    sync_replies.failed_package.clear();
    Check(RunCatchUp(catch_up.starts[0]) == ERROR_SUCCESS && fixture.Metadata(L"org.example.first") &&
        IsFile(fixture.marker), "the catch-up publishes it");
    fixture.Requests({Op::kStatus, Op::kList, Op::kStatus, Op::kPublicShell, Op::kStatus, Op::kPublicShell});
    response_output.clear();
  }
  {
    // "start" waits for a running catch-up and reads its completion record
    // again once it holds the lock: nothing is published twice.
    SyncFixture fixture(L"completed while waiting");
    Check(MakeDirectory(fixture.cache), "public shell cache");
    struct Completion { HANDLE lock; std::wstring marker; int started; } completion{
        HoldLock(fixture.bootstrap_lock), fixture.marker, ensure_requests.load()};
    Check(completion.lock != INVALID_HANDLE_VALUE, "another catch-up is running");
    HANDLE finisher = CreateThread(nullptr, 0, [](void* context) -> DWORD {
      auto* running = static_cast<Completion*>(context);
      // Completes once "start" has started the device and is waiting for it.
      for (int i = 0; i < 1000 && ensure_requests.load() == running->started; ++i) Sleep(10);
      Sleep(400);
      const bool written = WriteText(running->marker, "Gesher public shell bootstrap v1\n");
      CloseHandle(running->lock);
      return written ? 0 : 1;
    }, &completion, 0, nullptr);
    Check(finisher != nullptr, "the running catch-up completes shortly");
    Check(Route({L"start"}) == ERROR_SUCCESS, "start during a catch-up that completes");
    DWORD finished = 1;
    WaitForSingleObject(finisher, INFINITE);
    Check(GetExitCodeThread(finisher, &finished) && finished == 0, "the running catch-up wrote its record");
    CloseHandle(finisher);
    fixture.Requests({Op::kEnsureDevice});
  }
  {
    // A lock whose holder just closed it is pending deletion (access denied)
    // for a moment: retried, but not for the whole wait.
    SyncFixture fixture(L"pending deletion");
    Check(MakeDirectory(fixture.cache), "public shell cache");
    struct Pending { HANDLE lingering; DWORD ms; };
    // Windows refuses to open a file pending deletion until its last handle
    // closes. Wine does not, and the launcher's open is refused for as long.
    const auto pending = [&](Pending* state) -> HANDLE {
      HANDLE closing = CreateFileW(fixture.publish_lock.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE |
          FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
      state->lingering = CreateFileW(fixture.publish_lock.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ |
          FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
      FILE_DISPOSITION_INFO disposition{TRUE};
      Check(closing != INVALID_HANDLE_VALUE && state->lingering != INVALID_HANDLE_VALUE &&
          SetFileInformationByHandle(closing, FileDispositionInfo, &disposition, sizeof(disposition)),
          "delete the publish lock while a handle to it stays open");
      if (closing != INVALID_HANDLE_VALUE) CloseHandle(closing);
      HANDLE probe = CreateFileW(fixture.publish_lock.c_str(), GENERIC_READ, 0, nullptr, OPEN_ALWAYS,
          FILE_FLAG_DELETE_ON_CLOSE, nullptr);
      if (probe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_ACCESS_DENIED) {
        if (probe != INVALID_HANDLE_VALUE) CloseHandle(probe);
        CloseHandle(state->lingering); state->lingering = INVALID_HANDLE_VALUE;
        catch_up.pending_lock = fixture.publish_lock;
        catch_up.pending_until = GetTickCount64() + state->ms;
      }
      return CreateThread(nullptr, 0, [](void* context) -> DWORD {
        auto* deleting = static_cast<Pending*>(context);
        Sleep(deleting->ms);
        if (deleting->lingering != INVALID_HANDLE_VALUE) CloseHandle(deleting->lingering);
        return 0;
      }, state, 0, nullptr);
    };
    response_output = "launched\torg.example.first\t1\n";
    Pending brief{INVALID_HANDLE_VALUE, 400};
    HANDLE releaser = pending(&brief);
    Check(releaser != nullptr, "the pending deletion ends shortly");
    ULONGLONG waited = GetTickCount64();
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && fixture.Metadata(L"org.example.first"),
        "a launch publishes its app once the pending deletion ends");
    Check(GetTickCount64() - waited >= 300, "the launch waited for the pending deletion");
    WaitForSingleObject(releaser, INFINITE); CloseHandle(releaser);
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    Check(DeleteFileW((fixture.cache + L"\\org.example.first\\metadata.properties").c_str()) &&
        RemoveDirectoryW((fixture.cache + L"\\org.example.first").c_str()), "forget the published app");
    Pending stuck{INVALID_HANDLE_VALUE, 5000};
    releaser = pending(&stuck);
    Check(releaser != nullptr, "a deletion that stays pending");
    waited = GetTickCount64();
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && !fixture.Metadata(L"org.example.first"),
        "a lock that stays denied fails the app's publication, not the launch");
    const ULONGLONG denied = GetTickCount64() - waited;
    Check(denied >= 1500 && denied < 4000, "a lock that stays denied is given up after about two seconds");
    fixture.Requests({Op::kLaunch});
    WaitForSingleObject(releaser, INFINITE); CloseHandle(releaser);
    catch_up.pending_lock.clear();
    response_output.clear();
  }
  {
    // A profile folder that does not exist yet (the public-shell helper used
    // to make it): the lock makes it.
    SyncFixture fixture(L"absent profile");
    Check(RemoveDirectoryW(fixture.profile.c_str()), "the profile folder does not exist yet");
    response_output = "launched\torg.example.first\t1\n";
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && fixture.Metadata(L"org.example.first"),
        "a launch publishes its app into a profile folder that did not exist");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    response_output.clear();
  }
  {
    // A launch's catch-up reads the device's state once it holds the publish
    // lock: a wait for another registration, during which the user stopped
    // the device, does not end in a receipt request (which would start it).
    SyncFixture fixture(L"stopped while waiting");
    Check(MakeDirectory(fixture.cache), "public shell cache");
    HANDLE registering = HoldLock(fixture.publish_lock);
    Check(registering != INVALID_HANDLE_VALUE, "another process is registering a package");
    HANDLE stopper = CreateThread(nullptr, 0, [](void* lock) -> DWORD {
      // Once the catch-up has listed the packages and waits for the lock.
      for (int i = 0; i < 2000 && list_requests.load() == 0; ++i) Sleep(10);
      Sleep(300);
      device_stopped = true;
      CloseHandle(static_cast<HANDLE>(lock));
      return 0;
    }, registering, 0, nullptr);
    Check(stopper != nullptr, "the user stops the device during the wait");
    Check(CatchUpRoute({L"isolated-routing-fixture.exe", L"--private-profile", fixture.profile,
        L"public-shell-catch-up", L"--published", L"org.example.first"}) == ERROR_SUCCESS,
        "a catch-up whose device stopped while it waited ends without error");
    WaitForSingleObject(stopper, INFINITE); CloseHandle(stopper);
    fixture.Requests({Op::kStatus, Op::kList, Op::kStatus});
    Check(!fixture.Metadata(L"org.example.second") && !IsFile(fixture.attempt) && !IsFile(fixture.marker),
        "the device's state is read after the wait for the publish lock");
  }
  {
    // Fairness: a bulk loop that takes the publish lock again right after each
    // package (here for a second each) still lets a single launch's
    // registration in at its next release, or one of the next few on a slow
    // machine, not after many of them or its whole 30-second wait.
    SyncFixture fixture(L"bulk fairness");
    Check(MakeDirectory(fixture.cache), "public shell cache");
    struct Cycle { std::wstring cache; volatile LONG stop; DWORD result; } cycle{fixture.cache, 0, ERROR_SUCCESS};
    HANDLE bulk = CreateThread(nullptr, 0, [](void* context) -> DWORD {
      auto* state = static_cast<Cycle*>(context);
      state->result = gesher::shell::CyclePublishLockFixture(state->cache, 1000, &state->stop);
      return 0;
    }, &cycle, 0, nullptr);
    Check(bulk != nullptr, "a bulk loop runs");
    for (int i = 0; i < 1000 && !IsFile(fixture.publish_lock); ++i) Sleep(5);
    Check(IsFile(fixture.publish_lock), "the bulk loop holds the publish lock");
    response_output = "launched\torg.example.first\t1\n";
    const ULONGLONG started = GetTickCount64();
    Check(Route({L"launch", L"org.example.first"}) == ERROR_SUCCESS && fixture.Metadata(L"org.example.first"),
        "a launch during a bulk loop publishes its app");
    const ULONGLONG waited = sync_replies.receipt_tick - started;
    InterlockedExchange(&cycle.stop, 1);
    WaitForSingleObject(bulk, INFINITE); CloseHandle(bulk);
    Check(cycle.result == ERROR_SUCCESS, "the bulk loop kept taking the lock");
    Check(sync_replies.receipt_tick >= started && waited < 3500,
        "the launch took the lock within the bulk loop's next few releases");
    fixture.Requests({Op::kLaunch, Op::kPublicShell});
    response_output.clear();
  }
  for (const bool shortcuts : {false, true}) {
    // The bulk loops themselves ("start"'s bootstrap, sync-shortcuts) leave the
    // publish lock to a waiter between two packages.
    SyncFixture fixture(shortcuts ? L"bulk yield sync-shortcuts" : L"bulk yield start");
    struct Poll { std::wstring lock; volatile LONG stop, entered; } poll{fixture.publish_lock, 0, 0};
    HANDLE poller = CreateThread(nullptr, 0, [](void* context) -> DWORD {
      auto* state = static_cast<Poll*>(context);
      // Only after the first package's receipt request and before the second's.
      while (!InterlockedCompareExchange(&state->stop, 0, 0) && receipt_queries.load() < 2) {
        if (receipt_queries.load() == 1) {
          HANDLE lock = HoldLock(state->lock);
          if (lock != INVALID_HANDLE_VALUE) {
            if (receipt_queries.load() == 1) InterlockedExchange(&state->entered, 1);
            CloseHandle(lock);
            return 0;
          }
        }
        Sleep(5);
      }
      return 0;
    }, &poll, 0, nullptr);
    Check(poller != nullptr, "a registration waits for the publish lock");
    Check(Route({shortcuts ? L"sync-shortcuts" : L"start"}) == ERROR_SUCCESS, "a bulk loop publishes two packages");
    InterlockedExchange(&poll.stop, 1);
    WaitForSingleObject(poller, INFINITE); CloseHandle(poller);
    Check(poll.entered == 1, "a bulk loop leaves the publish lock free between two packages");
    if (shortcuts) fixture.Requests({Op::kList, Op::kPublicShell, Op::kPublicShell});
    else fixture.Requests({Op::kEnsureDevice, Op::kList, Op::kPublicShell, Op::kPublicShell});
    Check(fixture.Metadata(L"org.example.first") && fixture.Metadata(L"org.example.second"),
        "the bulk loop published both packages");
  }
  std::puts("PASS startup synchronization: real routing, receipt files and child processes; IPC and helper stand-ins");
}
void ConfirmedInputs() {
  wchar_t temp[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "snapshot fixture root");
  const auto root = std::wstring(temp) + L"gesher-confirmed-inputs-" + std::to_wstring(GetCurrentProcessId());
  Check(CreateDirectoryW(root.c_str(), nullptr), "fresh owned input directory");
  const std::vector<std::wstring> names{L"base.apk", L"base.dm", L"split_feature.core.apk",
      L"split_feature.core.dm", L"config.en.apk", L"unrelated.apk", L"unrelated.dm", L"split_foreign.apk"};
  for (const auto& name : names) {
    HANDLE file = CreateFileW((root + L"\\" + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "create actual disposable input");
    CloseHandle(file);
  }
  Check(CreateDirectoryW((root + L"\\split_foreign.dm").c_str(), nullptr), "foreign invalid metadata");
  std::vector<std::wstring> paths;
  Check(ConfirmedInstallCompanions(root + L"\\base.apk", &paths) == ERROR_SUCCESS, "enumerate full selected snapshot");
  std::sort(paths.begin(), paths.end());
  std::vector<std::wstring> expected;
  for (const auto* name : {L"base.dm", L"split_feature.core.apk", L"split_feature.core.dm", L"config.en.apk", L"split_foreign.apk"})
    expected.push_back(root + L"\\" + name);
  std::sort(expected.begin(), expected.end());
  Check(paths == expected, "preserve split APKs and matching dex metadata without unrelated inputs");
  Check(ConfirmedInstallCompanions(root + L"\\bundle.apks", &paths) == ERROR_SUCCESS && paths.empty(),
      "an archive keeps its own input set");
  Check(CreateDirectoryW((root + L"\\split_invalid.apk").c_str(), nullptr), "invalid APK directory");
  Check(ConfirmedInstallCompanions(root + L"\\base.apk", &paths) == ERROR_ACCESS_DENIED,
      "a directory cannot become an APK companion");
  Check(RemoveDirectoryW((root + L"\\split_invalid.apk").c_str()), "remove owned invalid APK");
  Check(RemoveDirectoryW((root + L"\\split_foreign.dm").c_str()), "remove owned metadata directory");
  for (const auto& name : names) Check(DeleteFileW((root + L"\\" + name).c_str()), "remove owned input");
  Check(RemoveDirectoryW(root.c_str()), "remove empty owned input root");
  std::puts("PASS actual NTFS confirmed input set: split APKs, dex metadata and bounded selection");
}
void PublishedFiles() {
  wchar_t temp[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "owned fixture temporary root");
  const auto root = std::wstring(temp) + L"gesher-device-receipt-" + std::to_wstring(GetCurrentProcessId());
  Check(CreateDirectoryW(root.c_str(), nullptr), "fresh owned receipt directory");
  const auto state = root + L"\\state", old = root + L"\\old";
  const auto create = [&] {
    HANDLE file = CreateFileW(state.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "create actual disposable state object");
    CloseHandle(file);
  };
  for (int mode = 0; mode < 3; ++mode) {
    create();
    PublishedDeviceFile receipt;
    Check(receipt.Remember(state) == ERROR_SUCCESS, "retain actual published FileID");
    if (mode == 1) Check(DeleteFileW(state.c_str()), "guest performs orderly exact-object deletion");
    if (mode == 2) {
      Check(MoveFileW(state.c_str(), old.c_str()), "retain displaced original at owned name");
      create();
    }
    Check(receipt.Retire() == (mode == 2 ? ERROR_FILE_INVALID : ERROR_SUCCESS),
        "retire own publication but reject a different FileID at its name");
    if (mode == 2) {
      Check(GetFileAttributesW(state.c_str()) != INVALID_FILE_ATTRIBUTES, "replacement was not deleted");
      Check(DeleteFileW(state.c_str()) && DeleteFileW(old.c_str()), "clean only the owned replacement fixtures");
    } else Check(GetFileAttributesW(state.c_str()) == INVALID_FILE_ATTRIBUTES, "own stopped-device receipt is gone");
  }
  Check(RemoveDirectoryW(root.c_str()), "remove empty owned receipt directory");
  std::puts("PASS actual NTFS device receipts: exact identity, guest deletion and replacement refusal");
}
// A hidden gesher-launch shows only what a failed protected launch wrote to
// GESHER_LAUNCH_ERROR_FILE. Real files, IPC stand-in.
void LaunchFailureFile() {
  wchar_t temp[32768]{}, path[32768]{};
  Check(GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) != 0, "launch error fixture root");
  Check(GetTempFileNameW(temp, L"gle", 0, path) != 0, "launch error fixture file");
  const auto contents = [&] {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "open launch error fixture");
    char bytes[4096]{};
    DWORD count = 0;
    Check(ReadFile(file, bytes, sizeof(bytes) - 1, &count, nullptr), "read launch error fixture");
    CloseHandle(file);
    return std::string(bytes, count);
  };
  const auto fill = [&](const char* text) {
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, 0, nullptr);
    Check(file != INVALID_HANDLE_VALUE, "reset launch error fixture");
    DWORD count = 0;
    Check(WriteFile(file, text, static_cast<DWORD>(std::strlen(text)), &count, nullptr) &&
        count == std::strlen(text), "seed complete launch error fixture");
    CloseHandle(file);
  };
  wchar_t previous_locales[32768]{};
  const DWORD previous_length = GetEnvironmentVariableW(L"GESHER_LOCALES", previous_locales,
      static_cast<DWORD>(std::size(previous_locales)));
  Check(previous_length < std::size(previous_locales), "bounded original UI language");
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", L"en-US"), "select English launch failure text");
  // A successful launch also synchronizes the selected profile's public shell:
  // select one that does not exist, never the real %LOCALAPPDATA%\Gesher.
  const auto absent_profile = std::wstring(temp) + L"gesher-launch-failure-" +
      std::to_wstring(GetCurrentProcessId()) + L"-absent\\profile";
  Check(GetFileAttributesW(absent_profile.c_str()) == INVALID_FILE_ATTRIBUTES &&
      SetEnvironmentVariableW(L"GESHER_PROFILE", absent_profile.c_str()), "select an absent isolated profile");
  transport = ERROR_SUCCESS; response = 1;
  response_output.clear();
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", path), "select owned launch error file");
  Check(Route({L"launch", L"com.google.android.gms"}) == 1, "failed protected launch keeps its status");
  const auto reason = contents();
  Check(reason.find("status 1") != std::string::npos && reason.find("protected") != std::string::npos,
      "failed protected launch tells the hidden launcher why");
  fill("");
  response_output = "launch-failed\tmissing-package\r\n";
  Check(Route({L"launch", L"com.google.android.gms"}) == 1 &&
      contents().find("not installed") != std::string::npos, "specific missing package receipt");
  fill("");
  response_output = "installed\torg.example.app\nlaunch-failed\tnot-ready\n";
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      contents().find("did not finish starting") != std::string::npos, "startup failure after installation");
  fill("");
  response_output = "launch-failed\tmissing-package-extra\n";
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents() == reason,
        "an unknown receipt gives only the numeric status");
  response_output.clear();
  fill("Detailed reason already supplied by this launch");
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      contents() == "Detailed reason already supplied by this launch",
      "a generic protected failure preserves an existing detailed reason");

  fill("");
  transport = ERROR_BROKEN_PIPE;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_BROKEN_PIPE &&
      contents().find("status " + std::to_string(ERROR_BROKEN_PIPE)) != std::string::npos,
      "a transport failure reports its actual error without changing the exit code");
  transport = ERROR_SUCCESS;

  fill("");
  transport = ERROR_SERVICE_DOES_NOT_EXIST;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_SERVICE_DOES_NOT_EXIST,
      "a missing machine runtime keeps its status");
  {
    const auto text = contents();
    Check(text.find("protected-runtime-setup.exe") != std::string::npos &&
        text.find("status " + std::to_string(ERROR_SERVICE_DOES_NOT_EXIST)) != std::string::npos,
        "a missing machine runtime names its setup step and the actual status");
  }
  transport = ERROR_SUCCESS;
  {
    const DWORD saved_response = response;
    fill("");
    response = ERROR_SERVICE_DOES_NOT_EXIST;
    response_output = "exited\torg.example.app\t1060\n";
    Check(Route({L"launch", L"org.example.app", L"--wait"}) == ERROR_SERVICE_DOES_NOT_EXIST && contents().empty(),
        "an application that exits with 1060 is not reported as a missing runtime");
    response = saved_response;
    response_output.clear();
  }

  fill("");
  response = 42; response_output = "launched\torg.example.app\t1\nexited\torg.example.app\t42\n";
  Check(Route({L"launch", L"org.example.app", L"--wait"}) == 42 && contents().empty(),
      "an observed nonzero application exit is not a failure to launch");
  response = static_cast<DWORD>(-7); response_output = "exited\torg.example.app\t-7\n";
  Check(Route({L"launch", L"org.example.app", L"--wait"}) == -7 && contents().empty(),
      "a signed application exit retains its identity and does not create a false launch error");
  response = 42;
  for (const auto* output : {"exited\torg.example.app\t41\n", "exited\torg.example.app\t42extra\n",
      "exited\torg.example.app\n", "exited\t\t42\n", "exited\torg example.app\t42\n",
      "exited\torg.example.app\t999999999999\n"}) {
    fill(""); response_output = output;
    Check(Route({L"launch", L"org.example.app", L"--wait"}) == 42 &&
        contents().find("status 42") != std::string::npos,
        "a malformed or mismatched exit record cannot hide a real launch failure");
  }
  response_output.clear(); response = 1;

  // These calls must leave even an empty error file empty. A nonempty seed by
  // itself would only prove the writer's preserve-existing-message guard.
  fill("");
  Check(Route({L"list"}) == 1 && contents().empty(), "a failed non-launch command writes no launch reason");
  Check(Route({L"--private-elevated", L"launch", L"org.example.app"}) == 1 && contents().empty(),
      "the elevated retry does not fill an empty environment-selected file");
  response = ERROR_CANCELLED;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_CANCELLED && contents().empty(),
      "a cancelled launch creates no failure reason");
  response = ERROR_SUCCESS;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_SUCCESS && contents().empty(),
      "a successful launch creates no failure reason");

  response = 1;
  fill("");
  Check(SetFileAttributesW(path, FILE_ATTRIBUTE_READONLY), "make owned error file read-only");
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents().empty() &&
      (GetFileAttributesW(path) & FILE_ATTRIBUTE_READONLY),
      "a read-only error destination is neither changed nor made writable");
  Check(SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL), "restore owned error file for cleanup");
  HANDLE locked = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  Check(locked != INVALID_HANDLE_VALUE, "hold owned error file without write sharing");
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents().empty(),
      "a sharing refusal preserves the launch status and empty destination");
  Check(CloseHandle(locked), "release owned error file lock");

  const auto alias = std::wstring(path) + L".owned-link";
  Check(CreateHardLinkW(alias.c_str(), path, nullptr), "create second name for owned disposable error file");
  Check(Route({L"launch", L"org.example.app"}) == 1 && contents().empty(),
      "an error destination with another file name is not modified");
  std::string alias_contents;
  Check(ReadText(alias, &alias_contents) && alias_contents.empty(), "the second owned name stays unchanged");
  Check(DeleteFileW(alias.c_str()), "remove only the owned extra name");
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      contents().find("status 1") != std::string::npos,
      "the existing single-link empty destination remains usable after the extra name is removed");

  fill("");
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", L"he-IL"), "select Hebrew launch failure text");
  Check(Route({L"launch", L"org.example.app"}) == 1, "Hebrew reporting retains the failure status");
  const auto hebrew = contents();
  const int wide_size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, hebrew.data(),
      static_cast<int>(hebrew.size()), nullptr, 0);
  Check(wide_size > 0, "Hebrew launch failure is valid nonempty UTF-8");
  std::wstring decoded(static_cast<size_t>(wide_size), L'\0');
  Check(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, hebrew.data(),
      static_cast<int>(hebrew.size()), decoded.data(), wide_size) == wide_size &&
      decoded.find(L"\u05d2\u05e9\u05e8") != std::wstring::npos &&
      decoded.find(L"1") != std::wstring::npos && decoded.find(L"{0}") == std::wstring::npos,
      "the localized native catalog supplies a complete Hebrew reason with its actual error number");
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", L"en-US"), "restore English for numeric error assertions");

  for (const auto* display : {L"bad-display", L"800x400@160-value-too-long-for-the-wire"}) {
    fill("");
    Check(SetEnvironmentVariableW(L"GESHER_DISPLAY", display), "select malformed isolated presentation");
    const int before = calls;
    Check(Route({L"launch", L"org.example.app"}) == ERROR_INVALID_PARAMETER && calls == before &&
        contents().find("status " + std::to_string(ERROR_INVALID_PARAMETER)) != std::string::npos,
        "early display validation reports a launch failure before making any IPC call");
    fill("");
    Check(Route({L"owned-input.apk"}) == ERROR_INVALID_PARAMETER && calls == before && !contents().empty(),
        "early display validation reports a bare APK launch failure too");
    fill("");
    Check(Route({L"list"}) == ERROR_INVALID_PARAMETER && calls == before && contents().empty(),
        "early validation of a non-launch command leaves the error file empty");
    Check(Route({L"--private-elevated", L"launch", L"org.example.app"}) == ERROR_INVALID_PARAMETER &&
        calls == before && contents().empty(), "early elevated validation cannot write the caller's file");
  }
  Check(SetEnvironmentVariableW(L"GESHER_DISPLAY", nullptr), "clear isolated invalid presentation");

  fill("seed");
  response = 1;
  Check(Route({L"list"}) == 1 && contents() == "seed", "only a launch writes the launcher's error file");
  Check(Route({L"--private-elevated", L"launch", L"org.example.app"}) == 1 && contents() == "seed",
      "the elevated retry never writes to an environment-chosen path");
  response = ERROR_CANCELLED;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_CANCELLED && contents() == "seed",
      "a cancelled launch has nothing to report");
  response = ERROR_SUCCESS;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_SUCCESS && contents() == "seed",
      "a successful launch leaves the file alone");
  const auto directory = std::wstring(path) + L".owned-directory";
  Check(CreateDirectoryW(directory.c_str(), nullptr), "create owned directory destination");
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", directory.c_str()), "select directory destination");
  response = 1;
  Check(Route({L"launch", L"org.example.app"}) == 1 &&
      (GetFileAttributesW(directory.c_str()) & FILE_ATTRIBUTE_DIRECTORY),
      "a directory destination remains a directory and does not replace the failure status");
  Check(RemoveDirectoryW(directory.c_str()), "directory destination stayed empty and can be removed");
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", path), "restore owned file destination");
  Check(DeleteFileW(path), "remove launch error fixture");
  response = 1;
  Check(Route({L"launch", L"org.example.app"}) == 1 && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES,
      "a launch error file that is not there is not created");
  Check(SetEnvironmentVariableW(L"GESHER_LAUNCH_ERROR_FILE", nullptr), "clear launch error destination");
  Check(Route({L"launch", L"org.example.app"}) == 1, "no launch error file is still a plain failure");
  response = ERROR_SUCCESS;
  response_output.clear();
  Check(SetEnvironmentVariableW(L"GESHER_LOCALES", previous_length ? previous_locales : nullptr),
      "restore original UI language after isolated error reporting checks");
  Check(GetFileAttributesW(absent_profile.c_str()) == INVALID_FILE_ATTRIBUTES &&
      SetEnvironmentVariableW(L"GESHER_PROFILE", nullptr), "launches created no isolated profile");
  std::puts("PASS protected launch failure: actual routing, localized UTF-8, preserved reasons, file guards and exit classification");
}
}
namespace gesher::usb_storage {
DWORD CallPrivateDevice(const PrivateDeviceRequest& request, PrivateDeviceReply* reply) {
  ++calls; captured = request; reply->status = response; reply->output = response_output;
  if (portable_prompt) {
    // A portable profile without a password yet, as the authority answers it.
    reply->output.clear();
    reply->status = request.portable_unlock ? ERROR_SUCCESS : ERROR_PASSWORD_RESTRICTION;
    reply->portable_prompt = request.portable_unlock ? PortableUnlockPrompt::kNone : PortableUnlockPrompt::kSetup;
    return ERROR_SUCCESS;
  }
  if (echo_request) {
    const auto* wide = reinterpret_cast<const wchar_t*>(request.profile.data());
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(request.profile.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string profile(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(request.profile.size()), profile.data(), size,
                        nullptr, nullptr);
    reply->status = ERROR_SUCCESS;
    reply->output = profile + "\n";
    for (size_t i = 0; i < request.arguments.size(); ++i)
      reply->output += (i ? "|" : "") + std::string(request.arguments[i].begin(), request.arguments[i].end());
    reply->output += "\n";
    return ERROR_SUCCESS;
  }
  if (sync_replies.enabled) {
    sync_replies.requests.push_back(request);
    if (request.operation == PrivateDeviceOperation::kEnsureDevice) ++ensure_requests;
    if (transport != ERROR_SUCCESS || response != ERROR_SUCCESS) return transport;
    if (sync_replies.catch_up_probe) CatchUpProcessProbe();
    if (request.operation == PrivateDeviceOperation::kStatus) {
      if (device_stopped.load() || sync_replies.ready_statuses == 0) { reply->output = "stopped\n"; }
      else { reply->output = "ready\n"; if (sync_replies.ready_statuses > 0) --sync_replies.ready_statuses; }
      return sync_replies.status_transport;
    }
    if (request.operation == PrivateDeviceOperation::kList) {
      ++list_requests;
      reply->status = sync_replies.list_status;
      reply->output = sync_replies.list_output;
      reply->portable_prompt = sync_replies.list_prompt;
      return sync_replies.list_transport;
    }
    if (request.operation == PrivateDeviceOperation::kPublicShell) {
      if (request.arguments.size() != 1) return ERROR_INVALID_PARAMETER;
      const auto& package = request.arguments[0];
      if (!sync_replies.publish_lock.empty() && !IsFile(sync_replies.publish_lock)) ++sync_replies.unlocked_queries;
      ++receipt_queries; sync_replies.receipt_tick = GetTickCount64();
      if (package == sync_replies.unreachable_package) return ERROR_BUSY;
      if (package == sync_replies.busy_package) reply->status = sync_replies.busy_status;
      else if (package == sync_replies.failed_package) reply->status = ERROR_READ_FAULT;
      else reply->output = PublicReceipt(std::string(package.begin(), package.end()));
    }
  }
  return transport;
}
}
void HeldCodeCheck() {
  wchar_t temp[MAX_PATH];
  Check(GetTempPathW(MAX_PATH, temp) != 0, "code fixture temporary root");
  const auto base = std::wstring(temp) + L"gesher-held-" + std::to_wstring(GetCurrentProcessId())
      + L"-" + std::to_wstring(GetTickCount64());
  using gesher::zygote::HeldInstallationCode;
  auto code = base + L"-code", trash = base + L"-trash";
  const auto apk = code + L"\\base.apk", split = code + L"\\split_config.apk";
  Check(CreateDirectoryW(code.c_str(), nullptr) && CreateDirectoryW(trash.c_str(), nullptr), "code move fixture");
  for (const auto& file : {apk, split}) {
    Check(WriteText(file, "apk"), "write fixture APK");
    Check(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY), "published code");
  }
  Check(!HeldInstallationCode(code, trash).held, "no lock without a reader");
  {
    HANDLE reader = CreateFileW(split.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(reader != INVALID_HANDLE_VALUE, "open split for reading");
    Check(HeldInstallationCode(code, trash).held, "read-only split has a real reader");
    // Keep that same reader open while denying the destination's required
    // directory-create permission. An unrelated denial must still fail.
    PSECURITY_DESCRIPTOR security = nullptr;
    PACL current = nullptr, restricted = nullptr;
    Check(GetNamedSecurityInfoW(trash.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &current, nullptr, &security) == ERROR_SUCCESS, "read fixture DACL");
    BYTE sid[SECURITY_MAX_SID_SIZE]{}; DWORD size = sizeof(sid);
    Check(CreateWellKnownSid(WinWorldSid, nullptr, sid, &size), "fixture SID");
    EXPLICIT_ACCESSW deny{};
    deny.grfAccessMode = DENY_ACCESS;
    deny.grfAccessPermissions = FILE_ADD_SUBDIRECTORY;
    BuildTrusteeWithSidW(&deny.Trustee, sid);
    Check(SetEntriesInAclW(1, &deny, current, &restricted) == ERROR_SUCCESS &&
        SetNamedSecurityInfoW(trash.data(), SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION, nullptr, nullptr, restricted, nullptr) == ERROR_SUCCESS, "deny destination create");
    LocalFree(restricted); LocalFree(security);
    const auto result = HeldInstallationCode(code, trash);
    Check(!result.held && result.error == ERROR_ACCESS_DENIED &&
          std::strcmp(result.reason, "target-create") == 0, "denied quarantine cannot be deferred even with a reader");
    CloseHandle(reader);
  }
  for (const auto& file : {apk, split})
    Check(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL) && DeleteFileW(file.c_str()), "release probe handles");
  Check(RemoveDirectoryW(code.c_str()) && RemoveDirectoryW(trash.c_str()), "remove code move fixture");
}
#ifdef GESHER_TEST_PRIVATE_ELEVATION
// ---- Account list elevation: the launcher's own elevated-retry path --------
// Only the UAC boundary is replaced, through the launcher's compile-only
// ExecuteElevationFixture hook. It receives the exact image and argument
// string the production parent prepared and starts them as an ordinary child
// of this test, returning that child's real process handle. Everything else
// is production: the Receiver the launcher creates, argument assembly and
// quoting, the child's parsing and authority call, Send, Receive, status
// handling and the process's actual stdout and stderr. Windows elevation,
// the real SCM authority and a different elevating account are not exercised.
struct ElevationFixture {
  int calls = 0;
  DWORD mask = 0;
  int show = -1;
  std::wstring verb, file, parameters;
  DWORD launch_failure = ERROR_SUCCESS;  // the user declined UAC or ShellExecute failed
  bool withhold_process = false;         // success without a process handle
  bool foreign_writer = false;           // the launching process writes first
  DWORD foreign_result = ERROR_GEN_FAILURE;
} elevation;
std::atomic<DWORD> elevated_child{0};  // the fixture's last child, read by prompt watchers

std::vector<std::wstring> SplitCommandLine(const std::wstring& parameters) {
  const std::wstring line = L"image " + parameters;
  int count = 0;
  wchar_t** split = CommandLineToArgvW(line.c_str(), &count);
  std::vector<std::wstring> result;
  for (int i = 0; split && i < count; ++i) result.emplace_back(split[i]);
  if (split) LocalFree(split);
  return result;
}

namespace gesher::shell {
BOOL ExecuteElevationFixture(SHELLEXECUTEINFOW* run) {
  Check(std::wstring_view(run->lpVerb) == L"runas" && (run->fMask & SEE_MASK_NOCLOSEPROCESS) &&
        run->nShow == SW_HIDE, "hidden runas requests a process handle");
  ++elevation.calls;
  elevation.mask = run->fMask;
  elevation.show = run->nShow;
  elevation.verb = run->lpVerb;
  elevation.file = run->lpFile;
  elevation.parameters = run->lpParameters;
  if (elevation.launch_failure != ERROR_SUCCESS) { SetLastError(elevation.launch_failure); return FALSE; }
  std::wstring command = L"\"" + std::wstring(run->lpFile) + L"\" " + run->lpParameters;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  // Like ShellExecute, the requested show state is the child's startup show
  // state (applied to its first top-level window).
  startup.dwFlags = STARTF_USESHOWWINDOW;
  startup.wShowWindow = static_cast<WORD>(run->nShow);
  PROCESS_INFORMATION child{};
  // Like ShellExecute, the child inherits no handle, including this stdout.
  if (!CreateProcessW(run->lpFile, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                      nullptr, nullptr, &startup, &child)) return FALSE;
  CloseHandle(child.hThread);
  elevated_child = child.dwProcessId;
  if (elevation.foreign_writer) {
    // Another process in the requesting user's session writes before the
    // launched child: a correct reply from the wrong writer.
    const auto argv = SplitCommandLine(elevation.parameters);
    for (size_t i = 0; i + 1 < argv.size(); ++i)
      if (argv[i] == L"--account-reply")
        elevation.foreign_result = account_reply::Send(argv[i + 1], "foreign");
  }
  if (elevation.withhold_process) {
    // The child stays unobserved by the launcher; wait so the test never leaks it.
    WaitForSingleObject(child.hProcess, 30000);
    CloseHandle(child.hProcess);
    run->hProcess = nullptr;
  } else run->hProcess = child.hProcess;
  return TRUE;
}
}

// The elevated image launched through the fixture. Its mode and the answer of
// the authority travel in this test's own environment; production reads neither.
std::vector<BYTE> TokenPrivilegesOf(HANDLE token) {
  DWORD bytes = 0;
  GetTokenInformation(token, TokenPrivileges, nullptr, 0, &bytes);
  Check(bytes >= sizeof(TOKEN_PRIVILEGES), "size exact fixture token privileges");
  std::vector<BYTE> privileges(bytes);
  Check(GetTokenInformation(token, TokenPrivileges, privileges.data(), bytes, &bytes), "read exact fixture token privileges");
  privileges.resize(bytes);
  return privileges;
}
std::optional<DWORD> DebugAttributes(HANDLE token, const LUID& debug) {
  const auto data = TokenPrivilegesOf(token);
  const auto* privileges = reinterpret_cast<const TOKEN_PRIVILEGES*>(data.data());
  for (DWORD i = 0; i < privileges->PrivilegeCount; ++i) {
    const auto& item = privileges->Privileges[i];
    if (item.Luid.LowPart == debug.LowPart && item.Luid.HighPart == debug.HighPart) return item.Attributes;
  }
  return std::nullopt;
}
LUID TokenId(HANDLE token) {
  TOKEN_STATISTICS statistics{};
  DWORD bytes = 0;
  Check(GetTokenInformation(token, TokenStatistics, &statistics, sizeof(statistics), &bytes), "query exact fixture token ID");
  return statistics.TokenId;
}

// Test-only Windows failures at the production Send's narrow API boundary.
struct RetryReaderAccess : gesher::shell::account_reply::internal::ReaderAccess {
  static inline unsigned opens = 0;
  static HANDLE Open(DWORD pid) {
    if (opens++ == 0) { SetLastError(ERROR_ACCESS_DENIED); return nullptr; }
    return ReaderAccess::Open(pid);
  }
};
struct EnableErrorAccess : gesher::shell::account_reply::internal::ReaderAccess {
  static BOOL Enable(HANDLE, TOKEN_PRIVILEGES*) { SetLastError(ERROR_PRIVILEGE_NOT_HELD); return FALSE; }
};
struct InstallErrorAccess : gesher::shell::account_reply::internal::ReaderAccess {
  static BOOL Install(HANDLE) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
};
struct RestoreErrorAccess : gesher::shell::account_reply::internal::ReaderAccess {
  static BOOL Restore(HANDLE) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
};
struct OpenErrorAccess : gesher::shell::account_reply::internal::ReaderAccess {
  static HANDLE Open(DWORD) { SetLastError(ERROR_INVALID_PARAMETER); return nullptr; }
  static BOOL Enable(HANDLE, TOKEN_PRIVILEGES*) { Check(false, "non-access-denied open must not enable Debug"); return FALSE; }
};

void ReaderRetention() {
  using namespace gesher::shell::account_reply;
  Handle primary;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &primary.value), "query primary token before reader retention");
  const auto privileges = TokenPrivilegesOf(primary.value);
  Handle before;
  Check(!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &before.value) && GetLastError() == ERROR_NO_TOKEN,
        "reader-retention fixture begins without impersonation");
  RetryReaderAccess::opens = 0;
  Handle reader;
  Check(internal::RetainReader<RetryReaderAccess>(GetCurrentProcessId(), &reader) == ERROR_SUCCESS &&
        reader.value && RetryReaderAccess::opens == 2, "retry one denied minimal reader open from primary token");
  Handle after;
  Check(!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &after.value) && GetLastError() == ERROR_NO_TOKEN &&
        TokenPrivilegesOf(primary.value) == privileges, "primary-token retry restores no impersonation and changes no privileges");
}

// A standard reader's security boundary: only SYSTEM and its own user, no BA or
// logon SID grant. The modeled other administrator makes that user SID deny-only.
// Change only this fixture's process, holding its original DACL for exact restore.
class AccountReaderDacl {
 public:
  explicit AccountReaderDacl(bool enabled) {
    if (!enabled) return;
    using gesher::shell::account_reply::Handle;
    Handle token;
    Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value), "query account reader DACL fixture token");
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    BYTE system[SECURITY_MAX_SID_SIZE]{};
    DWORD bytes = 0, system_bytes = sizeof(system);
    Check(GetTokenInformation(token.value, TokenUser, user, sizeof(user), &bytes) &&
          CreateWellKnownSid(WinLocalSystemSid, nullptr, system, &system_bytes), "account reader fixture trustees");
    Check(GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &original_, nullptr, &saved_) == ERROR_SUCCESS && original_, "retain original reader process DACL");
    alignas(ACL) BYTE storage[sizeof(ACL) + 2 * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE)]{};
    auto* acl = reinterpret_cast<ACL*>(storage);
    Check(InitializeAcl(acl, sizeof(storage), ACL_REVISION) &&
          AddAccessAllowedAce(acl, ACL_REVISION, PROCESS_ALL_ACCESS, system) &&
          AddAccessAllowedAce(acl, ACL_REVISION, PROCESS_ALL_ACCESS, reinterpret_cast<TOKEN_USER*>(user)->User.Sid),
          "build reader process DACL without BA or logon grants");
    Check(SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS, "apply isolated account reader process DACL");
    PACL actual = nullptr;
    PSECURITY_DESCRIPTOR checked = nullptr;
    Check(GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &actual, nullptr, &checked) == ERROR_SUCCESS && actual && actual->AceCount == 2,
        "read actual isolated reader process DACL");
    for (DWORD i = 0; i < actual->AceCount; ++i) {
      void* raw = nullptr;
      Check(GetAce(actual, i, &raw), "read isolated reader process ACE");
      const auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
      PSID sid = const_cast<DWORD*>(&ace->SidStart);
      Check(ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
            (EqualSid(sid, system) || EqualSid(sid, reinterpret_cast<TOKEN_USER*>(user)->User.Sid)),
            "reader process has no administrator/logon/other-account ACE");
    }
    LocalFree(checked);
  }
  ~AccountReaderDacl() {
    if (!saved_) return;
    Check(SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, original_, nullptr) == ERROR_SUCCESS, "restore original reader process DACL");
    PACL actual = nullptr;
    PSECURITY_DESCRIPTOR checked = nullptr;
    Check(GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &actual, nullptr, &checked) == ERROR_SUCCESS && actual &&
        actual->AclSize == original_->AclSize && !std::memcmp(actual, original_, actual->AclSize),
        "reader process DACL bytes restored exactly");
    LocalFree(checked);
    LocalFree(saved_);
  }
 private:
  PACL original_ = nullptr;
  PSECURITY_DESCRIPTOR saved_ = nullptr;
};

int ElevatedChild(int argc, wchar_t** argv) {
  wchar_t mode[32]{};
  GetEnvironmentVariableW(L"GESHER_TEST_ELEVATED_MODE", mode, std::size(mode));
  const std::wstring_view kind(mode);
  if (kind == L"missing" || kind == L"foreign") return ERROR_SUCCESS;  // exits without a reply
  if (kind == L"portable-prompt") {
    portable_prompt = true;
    return gesher::shell::RoutePrivateDevice(argc, argv).value_or(ERROR_INVALID_FUNCTION);
  }
  if (kind == L"late-error" || kind == L"large-late-error") {
    // Deliver a complete reply, then fail: the data must not survive the status.
    for (int i = 0; i + 1 < argc; ++i)
      if (std::wstring_view(argv[i]) == L"--account-reply") {
        const DWORD rc = gesher::shell::account_reply::Send(argv[i + 1],
            kind == L"late-error" ? std::string("discard")
                                  : std::string(kPrivateDeviceMaximumOutputBytes, 'x'));
        return rc == ERROR_SUCCESS ? ERROR_CANCELLED : rc;
      }
    return ERROR_INVALID_PARAMETER;
  }
  response = kind == L"denied" ? ERROR_ACCESS_DENIED : ERROR_SUCCESS;
  if (kind == L"echo") echo_request = true;
  else if (kind == L"large") response_output.assign(kPrivateDeviceMaximumOutputBytes, 'x');
  else if (kind == L"empty") response_output.clear();
  else if (kind == L"denied") response_output = "account64\tTEVBSw==\tTEVBSw==\n";  // never returned
  else response_output = "account64\tYQ==\tYg==\n";
  if (kind.starts_with(L"admin-")) {
    // Isolate the newly allowed BA writer throughout the production Send,
    // including its reader PID/session/creation-time check. This remains a
    // clone of our token, not another account or actual UAC consent.
    using gesher::shell::account_reply::Handle;
    Handle source, restricted, client;
    Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &source.value),
          "query modeled administrator writer token");
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD bytes = 0;
    Check(GetTokenInformation(source.value, TokenUser, user, sizeof(user), &bytes),
          "query modeled administrator writer SID");
    SID_AND_ATTRIBUTES disabled{reinterpret_cast<TOKEN_USER*>(user)->User.Sid, 0};
    Check(CreateRestrictedToken(source.value, 0, 1, &disabled, 0, nullptr,
        0, nullptr, &restricted.value) && DuplicateTokenEx(restricted.value, TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_DUPLICATE | TOKEN_IMPERSONATE,
        nullptr, SecurityImpersonation, TokenImpersonation, &client.value), "isolate administrator reply writer");
    LUID debug{};
    Check(LookupPrivilegeValueW(nullptr, L"SeDebugPrivilege", &debug), "lookup reader retention privilege");
    Check(DebugAttributes(source.value, debug).has_value(), "CI administrator has assigned Debug privilege");
    const auto primary_before = TokenPrivilegesOf(source.value);
    TOKEN_PRIVILEGES disabled_debug{};
    disabled_debug.PrivilegeCount = 1;
    disabled_debug.Privileges[0] = {debug, kind == L"admin-no-debug" ? SE_PRIVILEGE_REMOVED : 0u};
    SetLastError(ERROR_SUCCESS);
    Check(AdjustTokenPrivileges(client.value, FALSE, &disabled_debug, 0, nullptr, nullptr) &&
          GetLastError() == ERROR_SUCCESS, "disable or remove debug from modeled writer token");
    const auto debug_before = DebugAttributes(client.value, debug);
    Check(kind == L"admin-no-debug" ? !debug_before.has_value() :
          (debug_before.has_value() && !(*debug_before & SE_PRIVILEGE_ENABLED)),
          "modeled administrator starts without enabled debug privilege");
    const auto privileges_before = TokenPrivilegesOf(client.value);
    const LUID identity_before = TokenId(client.value);
    Check(ImpersonateLoggedOnUser(client.value), "impersonate modeled administrator reply writer");
    int result = ERROR_INVALID_PARAMETER;
    for (int i = 0; i + 1 < argc; ++i) if (std::wstring_view(argv[i]) == L"--account-reply") {
      const std::wstring key = argv[i + 1];
      using namespace gesher::shell::account_reply;
      const DWORD reader_pid = static_cast<DWORD>(std::stoul(key.substr(0, key.find(L'.'))));
      Handle denied(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, reader_pid));
      Check(!denied.value && GetLastError() == ERROR_ACCESS_DENIED,
            "other-account model cannot open hardened reader without enabling debug");
      if (kind == L"admin-retry") result = Send<RetryReaderAccess>(key, response_output);
      else if (kind == L"admin-enable-error") result = Send<EnableErrorAccess>(key, response_output);
      else if (kind == L"admin-install-error") result = Send<InstallErrorAccess>(key, response_output);
      else if (kind == L"admin-restore-error") result = Send<RestoreErrorAccess>(key, response_output);
      else if (kind == L"admin-open-error") result = Send<OpenErrorAccess>(key, response_output);
      else result = gesher::shell::RoutePrivateDevice(argc, argv).value_or(ERROR_INVALID_FUNCTION);
      break;
    }
    Handle restored;
    Check(OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &restored.value), "original impersonation restored");
    const auto identity_after = TokenId(restored.value);
    Check(identity_after.LowPart == identity_before.LowPart && identity_after.HighPart == identity_before.HighPart &&
          TokenPrivilegesOf(restored.value) == privileges_before && TokenPrivilegesOf(source.value) == primary_before,
          "reader retention restores exact effective token and leaves all privilege attributes unchanged");
    if (!RevertToSelf()) std::abort();
    return result;
  }
  return gesher::shell::RoutePrivateDevice(argc, argv).value_or(ERROR_INVALID_FUNCTION);
}

// Captures the process's real stdout or stderr (file descriptors 1 and 2).
// The descriptor is explicitly binary so the CRT never turns the launcher's
// LF into CRLF: the captured bytes are exactly the bytes the launcher wrote.
class Redirect {
 public:
  explicit Redirect(FILE* stream) : stream_(stream), fd_(_fileno(stream)) {
    wchar_t temp[MAX_PATH]{}, name[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, temp) != 0 && GetTempFileNameW(temp, L"gac", 0, name) != 0,
          "capture file name");
    path_ = name;
    file_ = _wfopen(name, L"w+b");
    Check(file_ != nullptr, "open capture file");
    std::fflush(stream_);
    saved_ = _dup(fd_);
    Check(saved_ >= 0 && _dup2(_fileno(file_), fd_) == 0 && _setmode(fd_, _O_BINARY) != -1,
          "redirect stream in binary mode");
  }
  std::string Finish() {
    std::fflush(stream_);
    Check(_dup2(saved_, fd_) == 0, "restore stream");
    _close(saved_);
    std::string text;
    std::fseek(file_, 0, SEEK_END);
    const long size = std::ftell(file_);
    std::rewind(file_);
    if (size > 0) {
      text.resize(static_cast<size_t>(size));
      text.resize(std::fread(text.data(), 1, text.size(), file_));
    }
    std::fclose(file_);
    DeleteFileW(path_.c_str());
    return text;
  }
 private:
  FILE* stream_; int fd_, saved_ = -1; FILE* file_ = nullptr; std::wstring path_;
};

struct RouteResult { int rc; std::string out, err; };
RouteResult CaptureRoute(const std::vector<const wchar_t*>& arguments) {
  std::vector<std::wstring> owned{L"fixture.exe"};
  for (const auto* argument : arguments) owned.emplace_back(argument);
  std::vector<wchar_t*> argv;
  for (auto& argument : owned) argv.push_back(argument.data());
  Redirect out(stdout), err(stderr);
  const auto rc = gesher::shell::RoutePrivateDevice(static_cast<int>(argv.size()), argv.data());
  RouteResult result{rc.value_or(-1), {}, {}};
  result.err = err.Finish();
  result.out = out.Finish();
  return result;
}

// The Control Center's reader of `accounts list-encoded`: a port of
// ConvertFrom-AccountsOutput in tools/package/gesher-panel-accounts.ps1.
// Lines split on CRLF or LF; an empty list needs the sentinel alone; an
// account is account64 TAB type TAB name with non-empty Base64 fields; any
// other text, or no record at all, is rejected.
struct PanelResult { bool accepted = false; size_t accounts = 0; };
PanelResult PanelParse(const std::string& text) {
  bool empty = false;
  size_t accounts = 0, start = 0;
  while (start <= text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(start, end - start);
    start = end + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    if (line == "accounts-empty" && !empty && !accounts) empty = true;
    else if (!empty && line.starts_with("account64\t")) {
      const auto first = line.find('\t'), second = line.find('\t', first + 1);
      if (second == std::string::npos || line.find('\t', second + 1) != std::string::npos ||
          second == first + 1 || second + 1 == line.size() ||
          line.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=",
                                 first + 1) < second ||
          line.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=",
                                 second + 1) != std::string::npos) return {};
      ++accounts;
    } else return {};
  }
  if (!empty && !accounts) return {};
  return {true, accounts};
}

std::string Utf8Narrow(const std::wstring& text) {
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  std::string narrow(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), narrow.data(), size,
                      nullptr, nullptr);
  return narrow;
}
void SetMode(const wchar_t* mode) { SetEnvironmentVariableW(L"GESHER_TEST_ELEVATED_MODE", mode); }

// The launcher parent for the three account list forms, after the authority
// answers that elevation is required, and the direct (already authorised) path.
void AccountElevation() {
  using namespace gesher::shell::account_reply;
  wchar_t image[32768]{};
  Check(GetModuleFileNameW(nullptr, image, std::size(image)) != 0, "resolve test image");
  const DWORD saved_response = response;
  const std::string saved_output = response_output;
  const std::wstring profile = LR"(C:\Gesher "Profile" with spaces\ending\)";
  const std::wstring own_identity = gesher::shell::account_reply::ReaderId(GetCurrentProcess());
  Check(!own_identity.empty(), "launcher process identity");
  {
    Redirect probe(stdout);
    std::fputs("a\nb\n", stdout);
    Check(probe.Finish() == "a\nb\n", "stdout capture is binary: the launcher's LF is not turned into CRLF");
  }
  const std::string rows = "account64\tYQ==\tYg==\n";
  Check(PanelParse(rows).accepted && PanelParse(rows).accounts == 1 &&
        PanelParse("account64\tYQ==\tYg==\r\n").accounts == 1 && PanelParse("accounts-empty\r\n").accepted &&
        !PanelParse("").accepted && !PanelParse("authority says no\n").accepted &&
        !PanelParse("accounts-empty\n" + rows).accepted && !PanelParse(rows + "accounts-empty\n").accepted,
        "panel reader contract: rows, explicit empty, and nothing else");

  struct Form { std::vector<const wchar_t*> arguments; const wchar_t* suffix; bool encoded; };
  const Form forms[] = {{{L"accounts"}, nullptr, false}, {{L"accounts", L"list"}, L"list", false},
                        {{L"accounts", L"list-encoded"}, L"list-encoded", true}};
  struct Case {
    const char* name; const wchar_t* mode; DWORD launch_failure; bool withhold, foreign; DWORD rc;
  };
  const Case cases[] = {
      {"rows", L"rows", ERROR_SUCCESS, false, false, ERROR_SUCCESS},
      {"administrator-only writer", L"admin-model", ERROR_SUCCESS, false, false, ERROR_SUCCESS},
      {"reader retry", L"admin-retry", ERROR_SUCCESS, false, false, ERROR_SUCCESS},
      {"debug unavailable", L"admin-no-debug", ERROR_SUCCESS, false, false, ERROR_NOT_ALL_ASSIGNED},
      {"debug enable fails", L"admin-enable-error", ERROR_SUCCESS, false, false, ERROR_PRIVILEGE_NOT_HELD},
      {"impersonation install fails", L"admin-install-error", ERROR_SUCCESS, false, false, ERROR_ACCESS_DENIED},
      {"impersonation restore fails closed", L"admin-restore-error", ERROR_SUCCESS, false, false, ERROR_ACCESS_DENIED},
      {"unrelated open failure", L"admin-open-error", ERROR_SUCCESS, false, false, ERROR_INVALID_PARAMETER},
      {"empty", L"empty", ERROR_SUCCESS, false, false, ERROR_SUCCESS},
      {"large", L"large", ERROR_SUCCESS, false, false, ERROR_SUCCESS},
      {"denied", L"denied", ERROR_SUCCESS, false, false, ERROR_ACCESS_DENIED},
      {"missing reply", L"missing", ERROR_SUCCESS, false, false, ERROR_BROKEN_PIPE},
      {"foreign writer", L"foreign", ERROR_SUCCESS, false, true, ERROR_ACCESS_DENIED},
      {"late error", L"late-error", ERROR_SUCCESS, false, false, ERROR_CANCELLED},
      {"large late error", L"large-late-error", ERROR_SUCCESS, false, false, ERROR_CANCELLED},
      {"UAC cancelled", L"rows", ERROR_CANCELLED, false, false, ERROR_CANCELLED},
      {"elevation launch failure", L"rows", ERROR_FILE_NOT_FOUND, false, false, ERROR_FILE_NOT_FOUND},
      {"missing process handle", L"rows", ERROR_SUCCESS, true, false, ERROR_INVALID_HANDLE},
  };
  for (const auto& form : forms) for (const auto& test : cases) {
    const std::string label = std::string(test.name) + (form.suffix ? " (list form " : " (implicit form ") +
        (form.suffix ? Utf8Narrow(form.suffix) : std::string("accounts")) + ")";
    const auto fail = [&](const char* what) {
      std::fprintf(stderr, "FAIL private desktop route: account elevation %s: %s\n", label.c_str(), what);
      std::exit(1);
    };
    std::vector<const wchar_t*> arguments{L"--private-profile", profile.c_str()};
    arguments.insert(arguments.end(), form.arguments.begin(), form.arguments.end());
    // The first reply carries data that must never become the list.
    response = ERROR_ELEVATION_REQUIRED;
    response_output = "FIRST-REPLY-MUST-NOT-LEAK\n";
    elevation = {};
    elevation.launch_failure = test.launch_failure;
    elevation.withhold_process = test.withhold;
    elevation.foreign_writer = test.foreign;
    SetMode(test.mode);
    const int before = calls;
    AccountReaderDacl isolated_reader(std::wstring_view(test.mode).starts_with(L"admin-"));
    const auto result = CaptureRoute(arguments);
    ++checks;
    if (static_cast<DWORD>(result.rc) != test.rc) fail("status");
    if (calls != before + 1) fail("exactly one authority call from the launcher parent");
    if (elevation.calls != 1 || elevation.verb != L"runas" || elevation.file != image ||
        !(elevation.mask & SEE_MASK_NOCLOSEPROCESS) || elevation.show != SW_HIDE) fail("elevated launch request");
    const auto split = SplitCommandLine(elevation.parameters);
    const size_t expected = form.suffix ? 8 : 7;
    if (split.size() != expected || split[1] != L"--private-elevated" || split[2] != L"--private-profile" ||
        split[3] != profile || split[4] != L"--account-reply" || !ValidKey(split[5]) ||
        split[5].rfind(own_identity + L".", 0) != 0 || split[6] != L"accounts" ||
        (form.suffix && split[7] != form.suffix))
      fail("profile, quoting and reply key bound to the launcher reach the elevated process");
    if (test.foreign && elevation.foreign_result != ERROR_SUCCESS) fail("foreign writer was not exercised");
    std::string want;
    if (test.rc == ERROR_SUCCESS) {
      if (test.mode == std::wstring_view(L"rows") || std::wstring_view(test.mode).starts_with(L"admin-")) want = rows;
      else if (test.mode == std::wstring_view(L"empty")) want = form.encoded ? "accounts-empty\n" : "";
      else want = std::string(kLimit, 'x');
      if (result.out != want) fail("stdout is exactly the elevated list, or the sentinel only for an empty list-encoded success");
      if (!result.err.empty()) fail("success writes nothing to stderr");
      if (form.encoded && test.mode != std::wstring_view(L"large")) {
        const auto panel = PanelParse(result.out);
        if (!panel.accepted || panel.accounts != (want == rows ? 1u : 0u)) fail("panel accepts the output");
      }
    } else {
      // The first reply's text, rows and the empty sentinel are all absent.
      if (!result.out.empty()) fail("a failed elevation prints no account data and no sentinel");
      if (result.err != "Gesher private device operation failed (status " + std::to_string(test.rc) + ").\n")
        fail("failure reports exactly the real status");
      if (form.encoded && PanelParse(result.out).accepted) fail("panel must reject a failed elevation");
    }
  }

  // The elevated process receives the same profile and command, byte for byte.
  for (const std::wstring& value : {profile, std::wstring(L"C:\\Gesher\\\u05e4\u05e8\u05d5\u05e4\u05d9\u05dc")}) {
    response = ERROR_ELEVATION_REQUIRED; response_output.clear();
    elevation = {};
    SetMode(L"echo");
    const auto result = CaptureRoute({L"--private-profile", value.c_str(), L"accounts", L"list-encoded"});
    Check(result.rc == 0 && result.err.empty() && result.out == Utf8Narrow(value) + "\naccounts|list-encoded\n",
          "the elevated process receives the same profile and command");
  }

  // Direct path: the authority answers without needing elevation.
  for (const auto& form : forms) {
    std::vector<const wchar_t*> arguments{L"--private-profile", profile.c_str()};
    arguments.insert(arguments.end(), form.arguments.begin(), form.arguments.end());
    const auto direct = [&](DWORD status, const std::string& output) {
      response = status; response_output = output; elevation = {};
      const int before = calls;
      auto result = CaptureRoute(arguments);
      Check(calls == before + 1 && elevation.calls == 0, "direct list makes one authority call and never elevates");
      return result;
    };
    auto result = direct(ERROR_SUCCESS, rows);
    Check(result.rc == 0 && result.out == rows && result.err.empty(), "direct success prints exactly the rows");
    result = direct(ERROR_SUCCESS, "");
    Check(result.rc == 0 && result.err.empty() && result.out == (form.encoded ? "accounts-empty\n" : ""),
          "only a successful empty list-encoded reply gets the sentinel");
    // A failure keeps the authority's own text with its status, as every
    // other command does, and is never turned into a list or an empty list.
    result = direct(ERROR_ACCESS_DENIED, "authority says no\n");
    Check(result.rc == ERROR_ACCESS_DENIED && result.out == "authority says no\n" &&
          result.err == "Gesher private device operation failed (status 5).\n" &&
          !PanelParse(result.out).accepted, "a direct failure keeps the authority's diagnostic and no sentinel");
    result = direct(ERROR_ACCESS_DENIED, "");
    Check(result.rc == ERROR_ACCESS_DENIED && result.out.empty() &&
          result.err == "Gesher private device operation failed (status 5).\n",
          "a direct failure without output prints no sentinel");
  }

  // Removal keeps its old route: no reply channel, the elevated child's status only.
  for (const wchar_t* mode : {L"rows", L"denied"}) {
    response = ERROR_ELEVATION_REQUIRED; response_output.clear();
    elevation = {};
    SetMode(mode);
    const auto result = CaptureRoute({L"--private-profile", profile.c_str(), L"accounts", L"remove-encoded",
                                      L"YQ==", L"Yg=="});
    const auto split = SplitCommandLine(elevation.parameters);
    const DWORD want = std::wstring_view(mode) == L"denied" ? ERROR_ACCESS_DENIED : ERROR_SUCCESS;
    Check(elevation.calls == 1 && split.size() == 8 && split[1] == L"--private-elevated" &&
          split[3] == profile && split[4] == L"accounts" && split[5] == L"remove-encoded" &&
          std::find(split.begin(), split.end(), L"--account-reply") == split.end() &&
          static_cast<DWORD>(result.rc) == want && result.out.empty(),
          "account removal keeps the unchanged elevated route");
  }
  SetMode(nullptr);
  response = saved_response; response_output = saved_output; elevation = {};
  std::puts("PASS account elevation: launcher parent path, real child, reply channel, stdout, stderr and status");
}

// The Control Center's own state queries (status, desktop-state and its claim)
// with the authority service stopped, or answering that elevation is required:
// one authority call, no elevated run (no UAC prompt), and the service's status
// on the exit code. A command that needs the device still starts the service.
void StateQueriesNeverElevate() {
  const DWORD saved_transport = transport, saved_response = response;
  const std::string saved_output = response_output;
  wchar_t saved_profile[32768]{};
  const DWORD saved_profile_length = GetEnvironmentVariableW(L"GESHER_PROFILE", saved_profile,
      static_cast<DWORD>(std::size(saved_profile)));
  Check(saved_profile_length < std::size(saved_profile) &&
      SetEnvironmentVariableW(L"GESHER_PROFILE", L"C:\\Isolated Route Fixture"), "select an isolated profile");
  const std::vector<std::vector<const wchar_t*>> queries = {
      {L"status"}, {L"STATUS"}, {L"desktop-state"},
      {L"desktop-state", L"claim", L"0000000000000000001-0123456789abcdef0123456789abcdef.request"}};
  response_output.clear();
  for (const auto& query : queries) {
    // The service is stopped (or between stop and start): CallPrivateDevice's answer.
    transport = ERROR_SERVICE_NOT_ACTIVE; response = ERROR_SUCCESS;
    elevation = {}; elevation.launch_failure = ERROR_CANCELLED;  // nothing runs if it were asked
    int before = calls;
    auto result = CaptureRoute(query);
    Check(static_cast<DWORD>(result.rc) == ERROR_SERVICE_NOT_ACTIVE && calls == before + 1 &&
        elevation.calls == 0 && result.out.empty(),
        "a state query with the authority service stopped does not start it");
    Check(result.err.find("(status 1062)") != std::string::npos && result.err.find("not running") != std::string::npos,
        "a state query names the stopped service on stderr");
    // The authority answers that elevation is required: no elevated start either.
    transport = ERROR_SUCCESS; response = ERROR_ELEVATION_REQUIRED;
    elevation = {}; elevation.launch_failure = ERROR_CANCELLED;
    before = calls;
    result = CaptureRoute(query);
    Check(static_cast<DWORD>(result.rc) == ERROR_ELEVATION_REQUIRED && calls == before + 1 && elevation.calls == 0,
        "a state query never retries elevated");
  }
  // Commands that need the device keep starting the service, through the
  // authority's own elevated start-service; a declined prompt is their status.
  PWSTR programs = nullptr;
  Check(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, KF_FLAG_DONT_VERIFY, nullptr, &programs)),
      "resolve the authority's folder");
  const std::wstring authority = std::wstring(programs) + L"\\Gesher Raw USB Broker\\gesher-usb-authority.exe";
  CoTaskMemFree(programs);
  for (const auto& command : std::vector<std::vector<const wchar_t*>>{{L"start"}, {L"list"}, {L"launch", L"org.example.app"}}) {
    transport = ERROR_SERVICE_NOT_ACTIVE; response = ERROR_SUCCESS;
    elevation = {}; elevation.launch_failure = ERROR_CANCELLED;
    const int before = calls;
    const auto result = CaptureRoute(command);
    Check(static_cast<DWORD>(result.rc) == ERROR_CANCELLED && calls == before + 1 && elevation.calls == 1 &&
        elevation.file == authority && elevation.parameters == L"start-service" &&
        result.err.find("not running") == std::string::npos,
        "a command that needs the device still starts the stopped authority service");
  }
  transport = saved_transport; response = saved_response; response_output = saved_output; elevation = {};
  Check(SetEnvironmentVariableW(L"GESHER_PROFILE", saved_profile_length ? saved_profile : nullptr),
      "restore the profile selection");
  std::puts("PASS state queries: a stopped authority service is not started and no elevation is asked for");
}

// ---- Prompts of the hidden elevated retry (issue 989) ----------------------
// Waits for a top-level dialog of the process `pid` names (0 until it starts)
// to be visible and answers it with `answer`, as a user would. A prompt that
// stays hidden (or never comes) is not answerable: its process is ended then,
// so the launcher waiting for it returns.
struct PromptWatch {
  const std::atomic<DWORD>* pid;
  WORD answer;
  int password_control;  // the dialog has this ES_PASSWORD edit (0: any dialog)
  const wchar_t* title;  // the dialog has this title (nullptr: any)
  bool found = false, visible = false;
};
struct PromptSearch { DWORD pid; const PromptWatch* watch; HWND dialog; };
BOOL CALLBACK FindPrompt(HWND window, LPARAM data) {
  auto* search = reinterpret_cast<PromptSearch*>(data);
  DWORD owner = 0;
  GetWindowThreadProcessId(window, &owner);
  wchar_t kind[16]{}, title[64]{};
  if (owner != search->pid || !GetClassNameW(window, kind, std::size(kind)) ||
      std::wstring_view(kind) != L"#32770") return TRUE;
  GetWindowTextW(window, title, std::size(title));
  if (search->watch->title && std::wstring_view(title) != search->watch->title) return TRUE;
  if (search->watch->password_control) {
    const HWND edit = GetDlgItem(window, search->watch->password_control);
    if (!edit || !(GetWindowLongW(edit, GWL_STYLE) & ES_PASSWORD)) return TRUE;
  }
  search->dialog = window;
  return FALSE;
}
DWORD WINAPI WatchPrompt(void* data) {
  auto* watch = static_cast<PromptWatch*>(data);
  const ULONGLONG deadline = GetTickCount64() + 20000;
  DWORD pid = 0;
  int shown = 0;  // consecutive looks that saw it visible: it stays so
  while (GetTickCount64() < deadline) {
    pid = watch->pid->load();
    PromptSearch search{pid, watch, nullptr};
    if (pid) EnumWindows(FindPrompt, reinterpret_cast<LPARAM>(&search));
    if (search.dialog) watch->found = true;
    shown = search.dialog && IsWindowVisible(search.dialog) && !IsIconic(search.dialog) ? shown + 1 : 0;
    if (shown == 5) {
      watch->visible = true;
      PostMessageW(search.dialog, WM_COMMAND, watch->answer, 0);
      return 0;
    }
    Sleep(20);
  }
  if (pid) {
    const HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (process) { TerminateProcess(process, ERROR_TIMEOUT); CloseHandle(process); }
  }
  return 0;
}

// The elevated retry is started hidden (SW_HIDE, for its console), and the
// fixture passes that on as ShellExecute does. The portable password dialog it
// shows through the production launcher, and the isolation warning, must still
// be visible: the launcher (and the Control Center) waits for their answer.
// Wine never applies the startup show state to a window; Windows does.
void HiddenElevatedPrompts() {
  const DWORD saved_transport = transport, saved_response = response;
  const std::string saved_output = response_output;
  transport = ERROR_SUCCESS; response = ERROR_ELEVATION_REQUIRED; response_output.clear();
  elevation = {}; elevated_child = 0;
  SetMode(L"portable-prompt");
  PromptWatch password{&elevated_child, IDCANCEL, 100, nullptr};
  HANDLE watcher = CreateThread(nullptr, 0, WatchPrompt, &password, 0, nullptr);
  Check(watcher != nullptr, "watch the elevated retry's password prompt");
  const auto result = CaptureRoute({L"--private-profile", L"C:\\Hidden Prompt Fixture", L"start"});
  Check(WaitForSingleObject(watcher, 30000) == WAIT_OBJECT_0, "the password prompt watcher ends");
  CloseHandle(watcher);
  const auto split = SplitCommandLine(elevation.parameters);
  Check(elevation.calls == 1 && elevation.show == SW_HIDE && split.size() == 5 &&
        split[1] == L"--private-elevated" && split[4] == L"start",
        "a first portable start retries elevated and hidden");
  Check(password.found, "the hidden elevated retry shows the portable password dialog");
  Check(password.visible, "the portable password dialog of the hidden elevated retry is visible (issue 989)");
  Check(static_cast<DWORD>(result.rc) == ERROR_CANCELLED,
        "cancelling the elevated retry's password dialog cancels the start");

  // The isolation warning, as the elevated retry of `app-isolation PACKAGE
  // unisolated` shows it before any device call (an administrator's own
  // launcher shows it directly, so it is started here as ElevatedRun would).
  wchar_t image[32768]{};
  Check(GetModuleFileNameW(nullptr, image, std::size(image)) != 0, "resolve test image");
  std::wstring command = L"\"" + std::wstring(image) +
      L"\" --private-elevated --private-profile fixture app-isolation org.example.app unisolated";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION child{};
  std::atomic<DWORD> isolation_child{0};
  PromptWatch warning{&isolation_child, IDNO, 0, L"Gesher app isolation"};
  SetMode(L"rows");
  Check(CreateProcessW(image, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                       &startup, &child) != FALSE, "start a hidden elevated isolation change");
  CloseHandle(child.hThread);
  isolation_child = child.dwProcessId;
  watcher = CreateThread(nullptr, 0, WatchPrompt, &warning, 0, nullptr);
  Check(watcher != nullptr, "watch the isolation warning");
  Check(WaitForSingleObject(watcher, 30000) == WAIT_OBJECT_0 &&
        WaitForSingleObject(child.hProcess, 30000) == WAIT_OBJECT_0, "the isolation warning watcher ends");
  CloseHandle(watcher);
  DWORD exit_code = 0;
  Check(GetExitCodeProcess(child.hProcess, &exit_code) != FALSE, "isolation change exit code");
  CloseHandle(child.hProcess);
  Check(warning.found, "the hidden elevated retry shows the isolation warning");
  Check(warning.visible, "the isolation warning of the hidden elevated retry is visible");
  Check(exit_code == ERROR_CANCELLED, "declining the isolation warning cancels the change");

  transport = saved_transport; response = saved_response; response_output = saved_output;
  elevation = {}; SetMode(nullptr);
  std::puts("PASS hidden elevated retry: its portable password dialog and isolation warning are visible");
}
#endif

// Real Windows access checks and pipe opens against Receiver's production
// descriptor. Denying the fixture user's SID isolates the Administrators ACE;
// it models another administrator without creating an account or running UAC.
// A standard restricting SID (RESTRICTED, S-1-5-12) exercises the second,
// restricted-token access check; it is not an AppContainer (lowbox) check,
// which the exact two-ACE DACL assertion covers structurally (no package or
// capability ACE). The child/launcher fixtures below separately
// exercise Send/Receive, including their process-identity and status checks.
void AccountReplyAccess() {
  using namespace gesher::shell::account_reply;
  Handle source;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &source.value),
        "query account reply access fixture token");
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  BYTE administrators[SECURITY_MAX_SID_SIZE]{};
  DWORD bytes = 0, admin_bytes = sizeof(administrators);
  Check(GetTokenInformation(source.value, TokenUser, user, sizeof(user), &bytes) &&
        CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrators, &admin_bytes),
        "account reply fixture user and Administrators SIDs");
  const PSID user_sid = reinterpret_cast<TOKEN_USER*>(user)->User.Sid;
  BOOL enabled = FALSE;
  Check(CheckTokenMembership(nullptr, administrators, &enabled) && enabled,
        "account reply security qualification requires an enabled Administrators token");

  SID_AND_ATTRIBUTES disabled[] = {{user_sid, 0}, {administrators, 0}};
  BYTE restricted_code_sid[SECURITY_MAX_SID_SIZE]{};
  DWORD restricted_code_bytes = sizeof(restricted_code_sid);
  Check(CreateWellKnownSid(WinRestrictedCodeSid, nullptr, restricted_code_sid, &restricted_code_bytes),
        "account reply fixture RESTRICTED SID");
  SID_AND_ATTRIBUTES restriction{restricted_code_sid, 0};
  // Each model reports its own name and Win32 error, so a CI failure shows
  // which token form Windows refused and why.
  const auto model = [&](const char* label, DWORD disable_count, SID_AND_ATTRIBUTES* restrict_sid, Handle* result) {
    const auto require = [label](BOOL ok, const char* step) {
      char message[192] = "";
      if (!ok) {
        const DWORD error = GetLastError();
        std::snprintf(message, sizeof(message), "%s account reply %s subject model (Win32 error %lu)",
                      step, label, static_cast<unsigned long>(error));
      }
      Check(ok != FALSE, message);
    };
    Handle restricted;
    require(CreateRestrictedToken(source.value, DISABLE_MAX_PRIVILEGE, disable_count, disabled,
        0, nullptr, restrict_sid ? 1 : 0, restrict_sid, &restricted.value), "create");
    require(DuplicateTokenEx(restricted.value, TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_DUPLICATE | TOKEN_IMPERSONATE, nullptr,
        SecurityImpersonation, TokenImpersonation, &result->value), "retain");
  };
  Handle admin, ordinary, restricted_code;
  model("administrator", 1, nullptr, &admin);  // Current user deny-only; enabled BA must supply all writer rights.
  model("ordinary-user", 2, nullptr, &ordinary);  // Neither current user nor BA can supply rights.
  model("restricting-SID", 0, &restriction, &restricted_code);  // User and BA enabled; RESTRICTED has no ACE.
  Check(IsTokenRestricted(restricted_code.value) && !IsTokenRestricted(admin.value) &&
        !IsTokenRestricted(ordinary.value), "only the restricting-SID model carries restricting SIDs");
  enabled = TRUE;
  Check(CheckTokenMembership(admin.value, user_sid, &enabled) && !enabled &&
        CheckTokenMembership(admin.value, administrators, &enabled) && enabled,
        "administrator model cannot use the requesting user's ACE");
  Check(CheckTokenMembership(ordinary.value, administrators, &enabled) && !enabled,
        "ordinary-user model has no enabled Administrators SID");

  Receiver receiver;
  Check(receiver.Create() == ERROR_SUCCESS, "create actual account reply descriptor fixture");
  Handle descriptor_reader(CreateFileW((kPrefix + receiver.key()).c_str(), READ_CONTROL, 0, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr));
  Check(descriptor_reader.value != INVALID_HANDLE_VALUE, "open actual account pipe for its descriptor");
  // Read the self-relative descriptor straight from the pipe handle (only
  // READ_CONTROL is needed) and report Windows' error if it refuses.
  std::vector<BYTE> descriptor;
  PACL acl = nullptr;
  {
    const SECURITY_INFORMATION wanted =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DWORD needed = 0;
    BOOL ok = GetKernelObjectSecurity(descriptor_reader.value, wanted, nullptr, 0, &needed);
    DWORD error = ok ? ERROR_INSUFFICIENT_BUFFER : GetLastError();
    if (error == ERROR_INSUFFICIENT_BUFFER && needed) {
      descriptor.assign(needed, 0);
      ok = GetKernelObjectSecurity(descriptor_reader.value, wanted, descriptor.data(), needed, &needed);
      error = ok ? ERROR_SUCCESS : GetLastError();
    }
    BOOL present = FALSE, defaulted = FALSE;
    if (error == ERROR_SUCCESS &&
        !GetSecurityDescriptorDacl(descriptor.data(), &present, &acl, &defaulted)) error = GetLastError();
    char message[160] = "";
    std::snprintf(message, sizeof(message),
        "read actual production account pipe descriptor (Win32 error %lu, DACL present %d)",
        static_cast<unsigned long>(error), present ? 1 : 0);
    Check(error == ERROR_SUCCESS && present && acl && IsValidAcl(acl), message);
  }
  Check(acl->AceCount == 2, "account reply has exactly the user and administrator allow ACEs");
  bool found_user = false, found_admin = false;
  for (DWORD i = 0; i < acl->AceCount; ++i) {
    void* raw = nullptr;
    Check(GetAce(acl, i, &raw), "read account pipe ACE");
    const auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
    Check(ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && !ace->Header.AceFlags,
          "account reply grants only explicit non-inheriting allow ACEs");
    PSID sid = const_cast<DWORD*>(&ace->SidStart);
    if (EqualSid(sid, user_sid)) {
      found_user = ace->Mask == FILE_ALL_ACCESS;
    } else if (EqualSid(sid, administrators)) {
      found_admin = ace->Mask == kWriterGrant;
    } else Check(false, "account reply must not grant other users or package/capability SIDs");
  }
  Check(found_user && found_admin, "production account pipe has the exact closed writer policy");
  const auto access = [&](HANDLE token, DWORD mask) {
    GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    MapGenericMask(&mask, &mapping);
    alignas(PRIVILEGE_SET) BYTE privileges[1024]{};
    DWORD privilege_bytes = sizeof(privileges), granted = 0;
    BOOL allowed = FALSE;
    Check(AccessCheck(descriptor.data(), token, mask, &mapping,
        reinterpret_cast<PRIVILEGE_SET*>(privileges), &privilege_bytes, &granted, &allowed),
        "Windows account pipe access check");
    return allowed && (granted & mask) == mask;
  };
  Check(access(admin.value, kWriterAccess), "enabled BA alone can write the account reply");
  // CreateFileW asks for FILE_READ_ATTRIBUTES on every open; the writer must get it.
  Check(access(admin.value, kWriterGrant),
        "enabled BA alone can open the account reply as CreateFileW asks");
  for (DWORD mask : {DWORD{FILE_READ_DATA}, DWORD{FILE_CREATE_PIPE_INSTANCE}, DWORD{WRITE_OWNER}, DWORD{GENERIC_WRITE},
                     DWORD{FILE_WRITE_ATTRIBUTES}, DWORD{FILE_WRITE_EA}})
    Check(!access(admin.value, mask), "BA writer cannot read, create another server instance or acquire broad rights");
  Check(!access(ordinary.value, FILE_WRITE_DATA | SYNCHRONIZE), "an unrelated ordinary-user model cannot write");
  Check(!access(restricted_code.value, FILE_WRITE_DATA | SYNCHRONIZE),
        "restricted-token access check cannot use the user or BA ACE");

  const auto open = [&](const char* label, HANDLE token, DWORD mask, bool allowed) {
    // A fresh instance for each open: a failed/rejected connection must not
    // consume another test's sole pipe instance.
    Receiver actual;
    Check(actual.Create() == ERROR_SUCCESS, "create actual account pipe access probe");
    Check(ImpersonateLoggedOnUser(token), "impersonate account pipe subject model");
    Handle writer(CreateFileW((kPrefix + actual.key()).c_str(), mask, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr));
    const DWORD error = GetLastError();
    if (!RevertToSelf()) std::abort();
    char message[192] = "";
    std::snprintf(message, sizeof(message),
        "actual Windows pipe open agrees with the account reply writer policy (%s, Win32 error %lu)",
        label, writer.value == INVALID_HANDLE_VALUE ? static_cast<unsigned long>(error) : 0ul);
    Check(allowed ? writer.value != INVALID_HANDLE_VALUE
                  : writer.value == INVALID_HANDLE_VALUE && error == ERROR_ACCESS_DENIED,
          message);
  };
  open("administrator writer", admin.value, kWriterAccess, true);
  open("administrator GENERIC_WRITE", admin.value, GENERIC_WRITE, false);
  open("administrator read", admin.value, FILE_READ_DATA, false);
  open("ordinary-user writer", ordinary.value, kWriterAccess, false);
  open("restricting-SID writer", restricted_code.value, kWriterAccess, false);
  std::puts("PASS account reply security: actual pipe DACL, Windows AccessCheck and opens with modeled tokens; no real UAC/account switch");
}

// Real Windows processes and launcher code, with the authority replaced by
// CallPrivateDevice above. No UAC prompt or real user account is involved.
void AccountResults() {
  using namespace gesher::shell::account_reply;
  wchar_t image[32768]{};
  Check(GetModuleFileNameW(nullptr, image, std::size(image)) != 0, "resolve test image");
  for (const auto* mode : {L"rows", L"empty", L"large", L"denied", L"missing", L"foreign", L"late-error"}) {
    Receiver receiver;
    Check(receiver.Create() == ERROR_SUCCESS, "create local account response channel");
    const std::wstring_view test(mode);
    if (test == L"foreign") Check(Send(receiver.key(), "foreign") == ERROR_SUCCESS, "another process writes");
    std::wstring line = L"\"" + std::wstring(image) + L"\" account-test " + mode + L" " + receiver.key();
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    Check(CreateProcessW(image, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &process), "start account reply child");
    CloseHandle(process.hThread);
    std::string result = "old";
    const DWORD rc = receiver.Receive(process.hProcess, &result);
    CloseHandle(process.hProcess);
    if (test == L"foreign") Check(rc == ERROR_ACCESS_DENIED && result.empty(), "reject wrong writer PID");
    else if (test == L"late-error") Check(rc == ERROR_CANCELLED && result.empty(), "ignore data on failure");
    else if (test == L"missing") Check(rc == ERROR_BROKEN_PIPE && result.empty(), "missing reply fails closed");
    else if (test == L"denied") Check(rc == ERROR_ACCESS_DENIED && result.empty(), "account denial survives");
    else if (test == L"empty") Check(rc == ERROR_SUCCESS && result.empty(), "zero-record reply");
    else if (test == L"large") Check(rc == ERROR_SUCCESS && result == std::string(kLimit, 'x'), "bounded reply");
    else Check(rc == ERROR_SUCCESS && result == "account64\tYQ==\tYg==\n", "preserve exact account output");
  }
  Check(Send(L"bad", "data") == ERROR_INVALID_PARAMETER, "reject arbitrary destinations");
  Check(Send(L"bad", std::string(kLimit + 1, 'x')) == ERROR_BUFFER_OVERFLOW, "reject oversized account data");
  const int before = calls;
  Receiver valid;
  Check(!valid.Create() && ValidKey(valid.key()), "canonical account channel identity");
  auto malformed = valid.key();
  malformed[malformed.size() - 2] = L'-';
  Check(Route({L"--private-elevated", L"--account-reply", malformed.c_str(), L"accounts", L"list-encoded"})
      == ERROR_INVALID_PARAMETER && calls == before, "reject malformed GUID before service request");
  auto stale = valid.key();
  auto& digit = stale[stale.rfind(L'.') - 1];
  digit = digit == L'9' ? L'8' : L'9';
  Handle impostor(CreateNamedPipeW((kPrefix + stale).c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
      1, 0, 4096, 0, nullptr));
  Check(impostor.value != INVALID_HANDLE_VALUE && Send(stale, "discard") == ERROR_ACCESS_DENIED,
        "same reader PID with wrong creation time cannot receive rows");
  Check(Route({L"--private-elevated", L"--account-reply", valid.key().c_str(), L"accounts", L"remove", L"a", L"b"})
      == ERROR_INVALID_PARAMETER && calls == before, "reply channel cannot request removal");
  for (auto action : {L"list", L"list-encoded"}) {
    Check(Route({L"accounts", action}) == ERROR_ACCESS_DENIED && IsList(captured) &&
        private_device_wire::Sensitive(captured.operation), "account lists still require elevation");
  }
  Check(Route({L"accounts"}) == ERROR_ACCESS_DENIED && IsList(captured), "implicit account list");
  Check(Route({L"accounts", L"remove-encoded", L"YQ==", L"Yg=="}) == ERROR_ACCESS_DENIED &&
      !IsList(captured) && private_device_wire::Sensitive(captured.operation), "removal stays separate");
}

int wmain(int argc, wchar_t** argv) {
  if (argc > 1) {
#ifdef GESHER_TEST_PRIVATE_ELEVATION
    if (std::wstring_view(argv[1]) == L"--private-elevated") return ElevatedChild(argc, argv);
#endif
    if (argc == 4 && std::wstring_view(argv[1]) == L"account-test") {
      const std::wstring_view mode(argv[2]);
      if (mode == L"missing" || mode == L"foreign") return 0;
      if (mode == L"late-error") {
        const DWORD rc = gesher::shell::account_reply::Send(argv[3], "discard");
        return rc == ERROR_SUCCESS ? ERROR_CANCELLED : rc;
      }
      response = mode == L"denied" ? ERROR_ACCESS_DENIED : ERROR_SUCCESS;
      if (mode == L"large") response_output.assign(kPrivateDeviceMaximumOutputBytes, 'x');
      else if (mode != L"empty") response_output = "account64\tYQ==\tYg==\n";
      return Route({L"--private-elevated", L"--private-profile", L"fixture", L"--account-reply",
                    argv[3], L"accounts", L"list-encoded"}).value_or(ERROR_INVALID_FUNCTION);
    }
    if (std::wstring(argv[1]) == L"public-shell-helper") return PublicShellHelper(argc, argv);
    return ERROR_INVALID_PARAMETER;
  }
  AccountReplyAccess();
  AccountResults();
#ifdef GESHER_TEST_PRIVATE_ELEVATION
  ReaderRetention();
  AccountElevation();
  StateQueriesNeverElevate();
  HiddenElevatedPrompts();
#endif
  HeldCodeCheck();
  PublishedFiles();
  ConfirmedInputs();
  const auto block = [](std::initializer_list<const wchar_t*> entries) {
    std::wstring value;
    for (const auto* entry : entries) { value += entry; value.push_back(L'\0'); }
    return value;
  };
  const auto base = block({L"ANDROID_DATA=authority-private", L"GESHER_DISPLAY=800x400", L"SystemRoot=C:\\Windows"});
  Check(PrivateProcessEnvironmentBase(base, {}) == base, "server and compiler retain the initial realm display");
  Check(PrivateProcessEnvironmentBase(base, {L"GESHER_DISPLAY=800x400@160"}) ==
      block({L"ANDROID_DATA=authority-private", L"SystemRoot=C:\\Windows"}),
      "the app's actual display replaces its inherited presentation without a duplicate name");
  Check(PrivateProcessEnvironmentBase(base, {L"ANDROID_DATA=caller-selected"}) == base,
      "process additions cannot replace trusted filesystem identity");
  // Child-process-only environment; no service, real profile, VM or app is used.
  SetEnvironmentVariableW(L"GESHER_PROFILE", L"C:\\Isolated Route Fixture");
  for (const auto* key : {L"GESHER_DISPLAY", L"GESHER_SURFACE_TRACE_INVALIDATION", L"GESHER_WINDOW_DEBUG",
       L"GESHER_APP_WINDOW", L"GESHER_LAUNCH_DETACH", L"GESHER_LAUNCH_ERROR_FILE"})
    SetEnvironmentVariableW(key, nullptr);
  for (const auto* command : {L"start", L"status", L"list", L"shutdown", L"install", L"uninstall", L"clear-data",
       L"backup", L"launch", L"proxy", L"windows", L"special-access", L"device-admin", L"accounts",
       L"settings-closed", L"settings-shown", L"spell-checker", L"mobile-data", L"app-isolation", L"view",
       L"toast-activated", L"network-access", L"desktop-settings", L"sync-shortcuts", L"open-by-default"}) {
    const int before = calls;
    const auto result = Route({command});
    Check(result && *result == ERROR_ACCESS_DENIED && calls == before + 1,
        "private service refusal must not fall through to the ordinary VM");
    Check(captured.profile == u"c:\\isolated route fixture", "explicit profile identity survives routing");
  }
  transport = ERROR_INVALID_DATA;
  Check(Route({L"list"}) == ERROR_INVALID_DATA, "invalid IPC reply cannot become a legacy launch");
  transport = ERROR_SUCCESS; response = ERROR_SUCCESS;
  Check(Route({L"list"}) == ERROR_SUCCESS, "actual service success is preserved");
  for (bool explicit_status : {false, true}) {
    const auto status = explicit_status ? Route({L"app-isolation", L"org.example.app", L"status"})
                                        : Route({L"app-isolation", L"org.example.app"});
    Check(status == ERROR_SUCCESS && captured.operation == PrivateDeviceOperation::kIsolationStatus &&
        captured.arguments == std::vector<std::u16string>{u"org.example.app"},
        "read-only isolation query returns on the original console");
  }
  Check(Route({L"app-isolation", L"org.example.app", L"isolated"}) == ERROR_SUCCESS &&
      captured.operation == PrivateDeviceOperation::kCommand, "changing isolation remains sensitive");
  constexpr auto admin = PrivateDeviceOperation::kDeviceAdminStatus;
  Check(static_cast<uint32_t>(admin) == 16 && private_device_wire::Valid(admin, 1) &&
      !private_device_wire::Valid(admin, 0) && !private_device_wire::Valid(admin, 2) &&
      !private_device_wire::Sensitive(admin), "the status wire accepts exactly one package for operator case 16");
  Check(Route({L"device-admin", L"org.example.app"}) == ERROR_SUCCESS && captured.operation == admin &&
      captured.arguments == std::vector<std::u16string>{u"org.example.app"},
      "device admin status stays on the original authenticated connection");
  response = ERROR_ACCESS_DENIED;
  Check(Route({L"device-admin", L"org.example.app"}) == ERROR_ACCESS_DENIED && captured.operation == admin,
      "a denied device admin query cannot become an inactive result");
  for (const auto* action : {L"revoke", L"other"}) {
    Check(Route({L"device-admin", L"org.example.app", action}) == ERROR_ACCESS_DENIED &&
        captured.operation == PrivateDeviceOperation::kCommand && private_device_wire::Sensitive(captured.operation),
        "device admin mutations and extra arguments still require elevation");
  }
  constexpr auto links = PrivateDeviceOperation::kOpenByDefaultStatus;
  Check(static_cast<uint32_t>(links) == 17 && private_device_wire::Valid(links, 1) &&
      !private_device_wire::Valid(links, 0) && !private_device_wire::Valid(links, 2) &&
      !private_device_wire::Sensitive(links), "the Open by default wire accepts exactly one package for operator case 17");
  Check(Route({L"open-by-default", L"org.example.app"}) == ERROR_ACCESS_DENIED && captured.operation == links &&
      captured.arguments == std::vector<std::u16string>{u"org.example.app"},
      "reading Open by default stays on the original authenticated connection");
  Check(Route({L"open-by-default", L"org.example.app", L"deny"}) == ERROR_ACCESS_DENIED &&
      captured.operation == PrivateDeviceOperation::kCommand && private_device_wire::Sensitive(captured.operation),
      "turning an app's links off still requires elevation");
  Check(Route({L"open-by-default", L"org.example.app", L"select", L"example.com"}) == ERROR_ACCESS_DENIED &&
      captured.operation == PrivateDeviceOperation::kCommand && private_device_wire::Sensitive(captured.operation),
      "selecting an app's link still requires elevation");
  constexpr auto targets = PrivateDeviceOperation::kViewTargets;
  Check(static_cast<uint32_t>(targets) == 18 && private_device_wire::Valid(targets, 1) &&
      !private_device_wire::Valid(targets, 0) && !private_device_wire::Valid(targets, 2) &&
      !private_device_wire::Sensitive(targets), "the view-targets wire accepts exactly one link for operator case 18");
  Check(Route({L"view-targets", L"https://links.example/a?b=1&c=%22"}) == ERROR_ACCESS_DENIED &&
      captured.operation == targets &&
      captured.arguments == std::vector<std::u16string>{u"https://links.example/a?b=1&c=%22"},
      "listing the apps that open a link stays on the original authenticated connection");
  const int before_targets = calls;
  Check(Route({L"view-targets"}) == ERROR_INVALID_PARAMETER &&
      Route({L"view-targets", L"https://links.example/", L"extra"}) == ERROR_INVALID_PARAMETER &&
      calls == before_targets, "a view-targets query without exactly one link never reaches the service");
  Check(Route({L"view", L"org.example.app", L"https://links.example/"}) == ERROR_ACCESS_DENIED &&
      captured.operation == PrivateDeviceOperation::kCommand && private_device_wire::Sensitive(captured.operation),
      "opening the link in an app still requires elevation");
  // App info's special access switches (#992): the read returns its rows on the
  // caller's console; every change keeps the elevated command.
  constexpr auto access = PrivateDeviceOperation::kSpecialAccessStatus;
  Check(static_cast<uint32_t>(access) == 19 && private_device_wire::Valid(access, 1) &&
      !private_device_wire::Valid(access, 0) && !private_device_wire::Valid(access, 2) &&
      !private_device_wire::Sensitive(access), "the special access wire accepts exactly one package for operator case 19");
  Check(Route({L"special-access", L"com.aurora.store"}) == ERROR_ACCESS_DENIED && captured.operation == access &&
      captured.arguments == std::vector<std::u16string>{u"com.aurora.store"},
      "reading special access stays on the original authenticated connection");
  Check(Route({L"special-access", L"com.aurora.store", L"android:request_install_packages", L"allow"}) ==
      ERROR_ACCESS_DENIED && captured.operation == PrivateDeviceOperation::kCommand &&
      private_device_wire::Sensitive(captured.operation) &&
      captured.arguments == std::vector<std::u16string>{u"special-access", u"com.aurora.store",
          u"android:request_install_packages", u"allow"},
      "changing a special access switch still requires elevation");
  Check(Route({L"special-access", L"com.aurora.store", L"android:request_install_packages", L"deny",
      L"7", L"123", L"0123456789abcdef0123456789abcdef"}) == ERROR_ACCESS_DENIED &&
      captured.operation == PrivateDeviceOperation::kCommand && private_device_wire::Sensitive(captured.operation),
      "a change for a Settings visit still requires elevation");
  Check(Route({L"special-access", L"com.aurora.store", L"extra"}) == ERROR_ACCESS_DENIED &&
      captured.operation == PrivateDeviceOperation::kCommand && private_device_wire::Sensitive(captured.operation),
      "any other special access form stays the sensitive command");
  Check(Route({L"uninstall", L"org.example.app"}) == ERROR_ACCESS_DENIED &&
      captured.operation == PrivateDeviceOperation::kUninstall && private_device_wire::Sensitive(captured.operation),
      "uninstall still requires elevation");
  response = ERROR_SUCCESS;
  SetEnvironmentVariableW(L"GESHER_DISPLAY", L"800x400@160");
  SetEnvironmentVariableW(L"GESHER_SURFACE_TRACE_INVALIDATION", L"1");
  SetEnvironmentVariableW(L"GESHER_APP_WINDOW", L"hidden");
  SetEnvironmentVariableW(L"GESHER_LAUNCH_DETACH", L"1");
  // A successful launch makes no other IPC call: it starts the public-shell
  // catch-up as a process of its own (recorded here, never run).
  int before = calls;
  Check(Route({L"launch", L"org.example.app"}) == ERROR_SUCCESS && calls == before + 1,
      "installed launch reaches private transport");
  Check(catch_up.starts.size() == 1 && CommandArguments(catch_up.starts[0].command).size() == 4 &&
      CommandArguments(catch_up.starts[0].command)[2] == L"c:\\isolated route fixture",
      "a successful launch starts the catch-up for its own profile");
  Check(captured.presentation.display == u"800x400@160" && captured.presentation.surface_trace,
      "explicit desktop presentation reaches the private realm");
  Check(captured.arguments == std::vector<std::u16string>{u"org.example.app", u"--hidden-window", u"--detach"},
      "desktop window and detach choices survive private routing");
  Check(Route({L"launch", L"org.example.app", L"--window", L"--wait"}) == ERROR_SUCCESS &&
      captured.arguments == std::vector<std::u16string>{u"org.example.app", u"--window", u"--wait"},
      "explicit launch choices override environment defaults");
  catch_up = {};
  before = calls;
  SetEnvironmentVariableW(L"GESHER_DISPLAY", L"800x400;injected");
  Check(Route({L"list"}) == ERROR_INVALID_PARAMETER && calls == before,
      "malformed presentation is rejected before IPC");
  SetEnvironmentVariableW(L"GESHER_DISPLAY", nullptr);
  Check(!Route({L"apk-icon", L"input.apk"}) && calls == before, "public APK resources keep their desktop supervisor");
  Check(!Route({L"input.apk", L"--single-process"}) && calls == before, "explicit cohost mode stays separately supervised");
  Check(!Route({L"input.apk", L"--Single-Process"}) && calls == before, "existing case-insensitive cohost flag stays separately supervised");
  Check(!Route({L"input.apk", L"--system-server"}) && calls == before, "explicit scoped mode stays separately supervised");
  StartSynchronization();
  LaunchFailureFile();
  std::printf("PASS: %d private desktop routing checks (IPC and public-shell helper stand-ins)\n", checks);
  return 0;
}
