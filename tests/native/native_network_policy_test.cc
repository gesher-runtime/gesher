// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "../../compat/framework/app_container.h"
#include "../../compat/usb_storage/native_network_policy.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <fwpmu.h>
namespace storage = gesher::usb_storage;
namespace container = gesher::appcontainer;
namespace {
HANDLE foreign_engine = nullptr;
UINT64 foreign_filter = 0;
std::wstring other_profile, other_image;
void CleanupOtherProfile() {
  if (other_profile.empty()) return;
  container::Sid sid;
  if (container::ContainerSid(other_profile, &sid) == ERROR_SUCCESS) {
    storage::NativeNetworkPolicy::Retire(sid.value);
    container::Revoke(other_image, sid.value);
  }
  container::DeleteContainerProfile(other_profile);
  other_profile.clear();
  other_image.clear();
}
void CleanupForeignFilter() {
  if (foreign_filter && foreign_engine)
    FwpmFilterDeleteById0(foreign_engine, foreign_filter);
  if (foreign_engine) FwpmEngineClose0(foreign_engine);
  foreign_filter = 0;
  foreign_engine = nullptr;
}
}
void Check(bool result, const char *label) {
  if (!result) {
    std::fprintf(stderr, "FAIL %s win32=%lu winsock=%d\n", label,
                 GetLastError(), WSAGetLastError());
    std::exit(1);
  }
}
int wmain(int argc, wchar_t **argv) {
  WSADATA data{};
  Check(!WSAStartup(MAKEWORD(2, 2), &data), "winsock");
  if (argc == 4 && std::wstring_view(argv[1]) == L"--probe") {
    SOCKET socket =
        WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, 0);
    Check(socket != INVALID_SOCKET, "actual-native-child-socket");
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    remote.sin_port =
        htons(static_cast<u_short>(wcstoul(argv[2], nullptr, 10)));
    const bool allowed = connect(socket, reinterpret_cast<sockaddr *>(&remote),
                                 sizeof(remote)) == 0;
    const int status = WSAGetLastError();
    const bool expected = std::wstring_view(argv[3]) == L"1";
    Check(allowed == expected && (allowed || status == WSAEACCES),
          "kernel-native-connect-policy");
    if (allowed)
      Check(send(socket, "N", 1, 0) == 1, "native-payload");
    closesocket(socket);
    WSACleanup();
    return 0;
  }
  Check(argc == 1, "arguments");
  {
    HANDLE engine = nullptr, enumeration = nullptr;
    const DWORD opened = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, nullptr, &engine);
    SetLastError(opened);
    Check(opened == ERROR_SUCCESS, "real-enumeration-engine");
    FWPM_FILTER_ENUM_TEMPLATE0 invalid{};
    invalid.enumType = FWP_FILTER_ENUM_FULLY_CONTAINED;
    invalid.actionMask = ~UINT32{0};
    const DWORD old_status = FwpmFilterCreateEnumHandle0(engine, &invalid, &enumeration);
    if (enumeration) FwpmFilterDestroyEnumHandle0(engine, enumeration);
    enumeration = nullptr;
    const DWORD corrected = FwpmFilterCreateEnumHandle0(engine, nullptr, &enumeration);
    if (enumeration) FwpmFilterDestroyEnumHandle0(engine, enumeration);
    FwpmEngineClose0(engine);
    SetLastError(old_status);
    Check(old_status == static_cast<DWORD>(FWP_E_LAYER_NOT_FOUND), "old-null-layer-template-rejected");
    SetLastError(corrected);
    Check(corrected == ERROR_SUCCESS, "actual-all-layer-enumeration");
    std::printf("WFP actual enumeration: old-null-layer=0x%08lx corrected-null-template=0x%08lx\n",
                old_status, corrected);
  }
  wchar_t image[32768]{};
  Check(GetModuleFileNameW(nullptr, image, 32768), "image");
  const auto name =
      L"Gesher.NetworkPolicy.CI." + std::to_wstring(GetCurrentProcessId());
  container::Sid package, internet, lan;
  Check(container::EnsureProfile(name, name, &package) == ERROR_SUCCESS,
        "profile");
  Check(container::CapabilitySid(L"internetClient", &internet) == ERROR_SUCCESS,
        "internet-capability");
  Check(container::CapabilitySid(L"privateNetworkClientServer", &lan) ==
            ERROR_SUCCESS,
        "lan-capability");
  Check(container::Grant(image, package.value,
                         FILE_GENERIC_READ | FILE_GENERIC_EXECUTE,
                         false) == ERROR_SUCCESS,
        "image-acl");
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  Check(job, "job");
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  Check(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                sizeof(limits)),
        "job-lifetime");
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Check(listener != INVALID_SOCKET, "native-listener");
  BOOL exclusive = TRUE;
  Check(!setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                    reinterpret_cast<char *>(&exclusive), sizeof(exclusive)),
        "exclusive-port");
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Check(!bind(listener, reinterpret_cast<sockaddr *>(&local), sizeof(local)) &&
            !listen(listener, 8),
        "listen");
  int size = sizeof(local);
  Check(!getsockname(listener, reinterpret_cast<sockaddr *>(&local), &size),
        "port");
  HANDLE token = nullptr;
  Check(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), "user-token");
  std::vector<BYTE> user(65536); DWORD user_bytes = 0;
  Check(GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &user_bytes), "actual-user");
  CloseHandle(token);
  const auto private_user = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
  std::unique_ptr<storage::NativeNetworkPolicy> policy;
  const auto configure = [&](bool host, bool private_network) {
    const DWORD status = storage::NativeNetworkPolicy::Create(
        package.value, private_user, image, {true, private_network, host}, job, &policy);
    SetLastError(status);
    Check(status == ERROR_SUCCESS, "actual-WFP-configure");
    if (foreign_filter) {
      FWPM_FILTER0* retained = nullptr;
      const DWORD found = FwpmFilterGetById0(foreign_engine, foreign_filter, &retained);
      if (retained) FwpmFreeMemory0(reinterpret_cast<void**>(&retained));
      SetLastError(found);
      Check(found == ERROR_SUCCESS, "refresh-preserves-foreign-package-filter");
    }
  };
  const auto probe = [&](bool allowed, PSID client_package = nullptr, bool native = false,
                         SOCKET destination = INVALID_SOCKET) {
    const SOCKET selected_listener = destination == INVALID_SOCKET ? listener : destination;
    sockaddr_in selected_address{};
    int selected_size = sizeof(selected_address);
    Check(!getsockname(selected_listener, reinterpret_cast<sockaddr*>(&selected_address), &selected_size),
          "actual-selected-listener");
    SID_AND_ATTRIBUTES caps[] = {{internet.value, SE_GROUP_ENABLED},
                                 {lan.value, SE_GROUP_ENABLED}};
    const PSID selected_package = client_package ? client_package : package.value;
    SECURITY_CAPABILITIES capabilities{selected_package, caps, 2, 0};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> attributes(bytes);
    auto *list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    Check(InitializeProcThreadAttributeList(list, 1, 0, &bytes), "attributes");
    Check(UpdateProcThreadAttribute(
              list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
              &capabilities, sizeof(capabilities), nullptr, nullptr),
          "lowbox-attributes");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = native ? sizeof(STARTUPINFOW) : sizeof(startup);
    startup.lpAttributeList = native ? nullptr : list;
    auto command = L"\"" + std::wstring(image) + L"\" --probe " +
                   std::to_wstring(ntohs(selected_address.sin_port)) +
                   (allowed ? L" 1" : L" 0");
    PROCESS_INFORMATION process{};
    Check(CreateProcessW(image, command.data(), nullptr, nullptr, FALSE,
                         (native ? 0 : EXTENDED_STARTUPINFO_PRESENT) | CREATE_SUSPENDED,
                         nullptr, nullptr, &startup.StartupInfo, &process),
          native ? "actual-native-broker-process" : "actual-AppContainer-process");
    DeleteProcThreadAttributeList(list);
    Check(AssignProcessToJobObject(job, process.hProcess), "child-job");
    HANDLE child_token = nullptr;
    Check(OpenProcessToken(process.hProcess, TOKEN_QUERY, &child_token), "retained-child-token");
    DWORD contained = 0, token_bytes = 0;
    Check(GetTokenInformation(child_token, TokenIsAppContainer, &contained, sizeof(contained), &token_bytes)
              && bool(contained) == !native, "actual-child-container-kind");
    std::vector<BYTE> child_user(65536), child_package(65536);
    Check(GetTokenInformation(child_token, TokenUser, child_user.data(), static_cast<DWORD>(child_user.size()), &token_bytes)
              && EqualSid(reinterpret_cast<TOKEN_USER*>(child_user.data())->User.Sid, private_user),
          "actual-child-private-user");
    if (!native)
      Check(GetTokenInformation(child_token, TokenAppContainerSid, child_package.data(), static_cast<DWORD>(child_package.size()), &token_bytes)
                && EqualSid(reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(child_package.data())->TokenAppContainer, selected_package),
            "actual-selected-child-package");
    Check(CloseHandle(child_token), "child-token-close");
    Check(ResumeThread(process.hThread) != DWORD(-1), "resume");
    CloseHandle(process.hThread);
    Check(WaitForSingleObject(process.hProcess, 15000) == WAIT_OBJECT_0,
          "native-child-exit");
    DWORD exit = 1;
    Check(GetExitCodeProcess(process.hProcess, &exit) && exit == 0,
          "native-child-result");
    CloseHandle(process.hProcess);
    if (allowed) {
      SOCKET peer = accept(selected_listener, nullptr, nullptr);
      Check(peer != INVALID_SOCKET, "real-native-accept");
      char value = 0;
      Check(recv(peer, &value, 1, 0) == 1 && value == 'N',
            "real-native-payload");
      closesocket(peer);
    }
  };
  configure(false, false);
  // A persistent rule in Gesher's sublayer for a different package must
  // survive every refresh and retirement. It targets an unused derived SID.
  Check(std::atexit(CleanupForeignFilter) == 0, "foreign-filter-cleanup-registration");
  const DWORD foreign_opened = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, nullptr, &foreign_engine);
  SetLastError(foreign_opened);
  Check(foreign_opened == ERROR_SUCCESS, "foreign-filter-engine");
  container::Sid foreign_package;
  Check(container::ContainerSid(name + L".Foreign", &foreign_package) == ERROR_SUCCESS, "foreign-package-sid");
  const GUID connect4{0xc38d57d1,0x05a7,0x4c33,{0x90,0x4f,0x7f,0xbc,0xee,0xe6,0x0e,0x82}};
  const GUID sublayer{0x930bc2d6,0x906a,0x46ad,{0x98,0xf4,0xb8,0x8e,0xf2,0x2a,0x17,0x67}};
  FWPM_FILTER_CONDITION0 foreign_condition{};
  foreign_condition.fieldKey = GUID{0x71bc78fa,0xf17c,0x4997,{0xa6,0x02,0x6a,0xbb,0x26,0x1f,0x35,0x1c}};
  foreign_condition.matchType = FWP_MATCH_EQUAL;
  foreign_condition.conditionValue.type = FWP_SID;
  foreign_condition.conditionValue.sid = reinterpret_cast<SID*>(foreign_package.value);
  FWPM_FILTER0 sentinel{};
  sentinel.displayData.name = const_cast<wchar_t*>(L"Gesher isolated foreign package preservation control");
  sentinel.flags = 1; // FWPM_FILTER_FLAG_PERSISTENT
  sentinel.layerKey = connect4;
  sentinel.subLayerKey = sublayer;
  sentinel.action.type = FWP_ACTION_BLOCK;
  sentinel.numFilterConditions = 1;
  sentinel.filterCondition = &foreign_condition;
  const DWORD added = FwpmFilterAdd0(foreign_engine, &sentinel, nullptr, &foreign_filter);
  SetLastError(added);
  Check(added == ERROR_SUCCESS, "foreign-persistent-filter");
  {
    // Compare the old invalid package field and the typed native null SID
    // inside an aborted transaction. Port zero prevents a probe rule from
    // matching an actual connection even if a platform accepted the old type.
    FWPM_FILTER_CONDITION0 conditions[2]{};
    conditions[0] = foreign_condition;
    conditions[0].conditionValue = {};
    conditions[0].conditionValue.type = FWP_EMPTY;
    conditions[1].fieldKey = GUID{0xc35a604d,0xd22b,0x4e1a,{0x91,0xb4,0x68,0xf6,0x74,0xee,0x67,0x4b}};
    conditions[1].matchType = FWP_MATCH_EQUAL;
    conditions[1].conditionValue.type = FWP_UINT16;
    conditions[1].conditionValue.uint16 = 0;
    FWPM_FILTER0 probe_filter = sentinel;
    probe_filter.numFilterConditions = 2;
    probe_filter.filterCondition = conditions;
    alignas(SID) BYTE native_sid[SECURITY_MAX_SID_SIZE]{};
    DWORD native_bytes = sizeof(native_sid);
    Check(CreateWellKnownSid(WinNullSid, nullptr, native_sid, &native_bytes), "actual-native-null-sid");
    DWORD transaction = FwpmTransactionBegin0(foreign_engine, 0);
    SetLastError(transaction);
    Check(transaction == ERROR_SUCCESS, "package-type-control-transaction");
    UINT64 probe_id = 0;
    const DWORD empty_status = FwpmFilterAdd0(foreign_engine, &probe_filter, nullptr, &probe_id);
    conditions[0].conditionValue.type = FWP_SID;
    conditions[0].conditionValue.sid = reinterpret_cast<SID*>(native_sid);
    probe_id = 0;
    const DWORD typed_status = FwpmFilterAdd0(foreign_engine, &probe_filter, nullptr, &probe_id);
    const DWORD aborted = FwpmTransactionAbort0(foreign_engine);
    std::printf("WFP actual package type: old-empty=0x%08lx typed-null-sid=0x%08lx abort=0x%08lx\n",
                empty_status, typed_status, aborted);
    SetLastError(empty_status);
    Check(empty_status == static_cast<DWORD>(FWP_E_TYPE_MISMATCH), "old-empty-package-type-rejected");
    SetLastError(typed_status);
    Check(typed_status == ERROR_SUCCESS, "typed-native-package-condition");
    SetLastError(aborted);
    Check(aborted == ERROR_SUCCESS, "package-type-controls-rolled-back");
  }
  probe(false);
  configure(false, true);
  probe(false); // Even a Windows LAN cap cannot bypass the host boundary.
  gesher::loopback_relay::Endpoint own{};
  own.family = 4;
  own.port = ntohs(local.sin_port);
  own.address[0] = 127;
  own.address[3] = 1;
  const DWORD published = storage::NativeNetworkPolicy::OwnEndpoint(package.value, own, true, true);
  std::printf("WFP actual owned endpoint: publish=0x%08lx family=%lu port=%u\n",
              published, static_cast<unsigned long>(own.family), static_cast<unsigned>(own.port));
  std::fflush(stdout);
  SetLastError(published);
  Check(published == ERROR_SUCCESS, "owned-endpoint-publish");
  probe(true);
  probe(true, nullptr, true);
  Check(std::atexit(CleanupOtherProfile) == 0, "other-package-cleanup-registration");
  const auto other_name = name + L".OtherClient";
  container::Sid other_package;
  Check(container::EnsureProfile(other_name, other_name, &other_package) == ERROR_SUCCESS,
        "other-AppContainer-profile");
  other_profile = other_name;
  other_image = image;
  Check(!EqualSid(other_package.value, package.value) && !EqualSid(other_package.value, foreign_package.value),
        "other-package-has-distinct-actual-sid");
  Check(container::Grant(image, other_package.value, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, false) == ERROR_SUCCESS,
        "same-image-other-package-acl");
  std::unique_ptr<storage::NativeNetworkPolicy> other_policy;
  const DWORD other_configured = storage::NativeNetworkPolicy::Create(
      other_package.value, private_user, image, {true, true, true}, job, &other_policy);
  SetLastError(other_configured);
  Check(other_configured == ERROR_SUCCESS, "other-package-real-host-loopback-grant");
  SOCKET ordinary_listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Check(ordinary_listener != INVALID_SOCKET, "ordinary-positive-control-listener");
  sockaddr_in ordinary_address = local;
  ordinary_address.sin_port = 0;
  Check(!setsockopt(ordinary_listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<char*>(&exclusive), sizeof(exclusive)) &&
            !bind(ordinary_listener, reinterpret_cast<sockaddr*>(&ordinary_address), sizeof(ordinary_address)) &&
            !listen(ordinary_listener, 1), "ordinary-positive-control-bind");
  probe(true, other_package.value, false, ordinary_listener);
  Check(!closesocket(ordinary_listener), "ordinary-listener-cleanup");
  probe(false, other_package.value);
  const DWORD other_retired = storage::NativeNetworkPolicy::Retire(other_package.value);
  SetLastError(other_retired);
  Check(other_retired == ERROR_SUCCESS, "other-package-policy-and-exemption-cleanup");
  other_policy.reset();
  Check(container::Revoke(image, other_package.value) == ERROR_SUCCESS, "other-package-image-acl-cleanup");
  Check(container::DeleteContainerProfile(other_name) == ERROR_SUCCESS, "other-package-profile-cleanup");
  other_profile.clear();
  other_image.clear();
  std::puts("WFP native package identity: same-image native broker allowed; different AppContainer ordinary-loopback allowed and owned-endpoint denied");
  // A normal Windows process, even under this same Windows user, cannot send
  // to the protected receiver. Its different executable is not the closed
  // broker, and it has no package SID. This is a real Winsock/WFP negative.
  const auto foreign_image = std::wstring(image) + L".foreign.exe";
  Check(CopyFileW(image, foreign_image.c_str(), FALSE), "foreign-native-image");
  std::wstring foreign_command = L"\"" + foreign_image + L"\" --probe " +
      std::to_wstring(ntohs(local.sin_port)) + L" 0";
  STARTUPINFOW foreign_start{}; foreign_start.cb = sizeof(foreign_start);
  PROCESS_INFORMATION foreign_process{};
  Check(CreateProcessW(foreign_image.c_str(), foreign_command.data(), nullptr, nullptr, FALSE,
      CREATE_NO_WINDOW, nullptr, nullptr, &foreign_start, &foreign_process), "foreign-native-client");
  CloseHandle(foreign_process.hThread);
  Check(WaitForSingleObject(foreign_process.hProcess, 15000) == WAIT_OBJECT_0, "foreign-client-exit");
  DWORD foreign_exit = 1;
  Check(GetExitCodeProcess(foreign_process.hProcess, &foreign_exit) && foreign_exit == 0, "foreign-client-denied");
  CloseHandle(foreign_process.hProcess);
  Check(DeleteFileW(foreign_image.c_str()), "foreign-image-cleanup");
  const DWORD revoked = storage::NativeNetworkPolicy::OwnEndpoint(package.value, own, true, false);
  std::printf("WFP actual owned endpoint: revoke=0x%08lx\n", revoked);
  SetLastError(revoked);
  Check(revoked == ERROR_SUCCESS, "owned-endpoint-revoke");
  probe(false);
  configure(true, false);
  probe(true);
  configure(false, false);
  probe(false);
  Check(storage::NativeNetworkPolicy::Retire(package.value) == ERROR_SUCCESS,
        "WFP-and-exemption-retirement");
  FWPM_FILTER0* retained = nullptr;
  const DWORD retained_status = FwpmFilterGetById0(foreign_engine, foreign_filter, &retained);
  if (retained) FwpmFreeMemory0(reinterpret_cast<void**>(&retained));
  SetLastError(retained_status);
  Check(retained_status == ERROR_SUCCESS, "retirement-preserves-foreign-package-filter");
  const DWORD removed = FwpmFilterDeleteById0(foreign_engine, foreign_filter);
  SetLastError(removed);
  Check(removed == ERROR_SUCCESS, "foreign-persistent-filter-cleanup");
  foreign_filter = 0;
  CleanupForeignFilter();
  std::puts("WFP ownership: unrelated persistent package filter survived refresh and retirement");
  policy.reset();
  closesocket(listener);
  CloseHandle(job);
  Check(container::Revoke(image, package.value) == ERROR_SUCCESS,
        "image-acl-retire");
  Check(container::DeleteContainerProfile(name) == ERROR_SUCCESS,
        "profile-retire");
  WSACleanup();
  std::puts("PASS: actual native AppContainer TCP, persistent WFP host denial, "
            "exact owned endpoint and permission revocation");
}
