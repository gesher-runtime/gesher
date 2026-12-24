// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The broker's one abstract AF_UNIX namespace per Gesher environment (#733,
// PR #862): bind, listen, connect and release of a name, as Linux does them
// for every Android app (net/unix/af_unix.c), with the connect checked by
// Android's two SELinux rules (android_connect_policy.h).
//
//   unix_bind_abstract:   a name already bound  -> -EADDRINUSE, whoever asks
//   unix_find_abstract:   no socket has the name -> -ECONNREFUSED
//   unix_stream_connect:  not listening -> -ECONNREFUSED, then
//                         security_unix_stream_connect -> -EACCES (SELinux)
//   unix(7):              "Abstract sockets automatically disappear when all
//                          open references to the socket are closed."
//
// And how the protected session prepares the broker's transport directory
// (abstract_transport.h PrepareDirectory): a directory it cannot use is
// removed and made again, or the names are unavailable; startup goes on.
//
// Portable: no Windows headers. Built on Linux by tools/test_abstract_names.py
// and on Windows by ci.yml windows-host-contracts (cl /std:c++17 /W4 /WX).

#include "../../compat/binder/abstract_names.h"
#include "../../compat/binder/abstract_transport.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace names = gesher::abstract_names;
namespace policy = gesher::android_connect;
using policy::AppClass;
using policy::LaunchPolicy;
using policy::SecurityContext;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const std::string& what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL  %s\n", what.c_str());
  }
}

// The broker keys a binding by the bound socket's identity; any ordered
// value stands for it here.
using Endpoint = int;
using Registry = names::Registry<Endpoint>;

// An installed app of Android user 0.
SecurityContext App(uint32_t uid, uint16_t target_sdk, AppClass app_class = AppClass::kOrdinary) {
  return names::ContextOf(names::Caller::kApplication, uid, LaunchPolicy{app_class, target_sdk});
}

const SecurityContext kAppA = App(10061, 34);
const SecurityContext kAppB = App(10062, 34);
const SecurityContext kUnauthenticated = names::ContextOf(names::Caller::kUnknown, 0, std::nullopt);
SecurityContext LegacyA() { return App(10063, 25); }
SecurityContext LegacyB() { return App(10064, 25); }

std::string Bytes(const char* data, size_t size) { return std::string(data, size); }

// What connect(2) reports for `client` and `name`, as the broker decides it:
// the name first (ECONNREFUSED), then the SELinux decision (EACCES).
int ConnectStatus(const Registry& registry, const std::string& name, const SecurityContext& client) {
  const auto found = registry.Resolve(name);
  if (found.status != 0) return found.status;
  return names::Authorize(client, found.owner);
}

void BindTakesTheNameForEveryCaller() {
  Registry registry;
  Check(registry.Bind("lock", 1, kAppA) == 0, "bind: a free name is bound");
  Check(registry.NameOf(1) == std::optional<std::string>("lock"), "bind: the endpoint holds the name it bound");
  Check(registry.Bind("lock", 2, kAppB) == -EADDRINUSE,
        "bind: another app gets EADDRINUSE for a taken name, as in one Android namespace");
  Check(registry.Bind("lock", 3, kAppA) == -EADDRINUSE,
        "bind: the same app's second socket gets EADDRINUSE too");
  Check(registry.Bind("lock", 4, names::ContextOf(names::Caller::kSystemServer, 1000, std::nullopt)) ==
            -EADDRINUSE,
        "bind: system_server gets EADDRINUSE for a name an app holds");
  Check(registry.Bind("lock", 5, kUnauthenticated) == -EADDRINUSE,
        "bind: an unauthenticated caller gets EADDRINUSE for a name an app holds");
  Check(registry.NameOf(2) == std::nullopt && registry.NameOf(5) == std::nullopt,
        "bind: a refused bind leaves the caller's endpoint unnamed");
  Check(registry.NameOf(1) == std::optional<std::string>("lock"),
        "bind: a refused bind leaves the first binding in place");
  Check(registry.Bind("other", 1, kAppA) == -EINVAL, "bind: a socket that has a name cannot bind another (EINVAL)");
  Check(registry.Size() == 1, "bind: only the first bind holds a name");
}

void NamesAreBytes() {
  Registry registry;
  Check(registry.Bind(Bytes("a\0b", 3), 1, kAppA) == 0, "names: a name may hold NUL bytes");
  Check(registry.Bind(Bytes("a\0c", 3), 2, kAppA) == 0, "names: the bytes after an inner NUL tell names apart");
  Check(registry.Bind("a", 3, kAppA) == 0, "names: a name is not cut at its first NUL");
  Check(registry.Bind(Bytes("a\0", 2), 4, kAppA) == 0, "names: a trailing NUL makes another name");
  Check(registry.Bind(std::string(), 5, kAppA) == 0, "names: the empty name (sun_path holds the NUL only) is a name");
  Check(registry.Bind(std::string(names::kMaxNameBytes, 'x'), 6, kAppA) == 0,
        "names: 107 bytes, all of sun_path after the NUL, fit");
  Check(registry.Bind(std::string(names::kMaxNameBytes + 1, 'y'), 7, kAppA) == -EINVAL,
        "names: a name longer than sun_path is EINVAL");
  Check(registry.NameOf(1) == Bytes("a\0b", 3) && registry.NameOf(2) == Bytes("a\0c", 3) &&
            registry.NameOf(3) == std::string("a") && registry.NameOf(4) == Bytes("a\0", 2) &&
            registry.NameOf(5) == std::string(),
        "names: each socket holds its own binary name");
  for (int endpoint = 1; endpoint <= 5; ++endpoint) registry.Listen(endpoint);
  Check(registry.Resolve(Bytes("a\0b", 3)).endpoint == 1 && registry.Resolve(Bytes("a\0c", 3)).endpoint == 2 &&
            registry.Resolve("a").endpoint == 3 && registry.Resolve(Bytes("a\0", 2)).endpoint == 4 &&
            registry.Resolve(std::string()).endpoint == 5,
        "names: each listening binary name resolves to its own socket");
}

void ConnectFindsOnlyListeners() {
  Registry registry;
  Check(registry.Resolve("absent").status == -ECONNREFUSED, "connect: a name nobody bound is ECONNREFUSED");
  Check(registry.Bind("service", 1, kAppA) == 0, "connect: the server binds");
  Check(registry.Resolve("service").status == -ECONNREFUSED,
        "connect: a bound name whose socket does not listen is ECONNREFUSED");
  Check(!registry.Listen(2), "listen: a socket with no abstract name is not marked");
  Check(registry.Listen(1), "listen: the bound socket listens");
  const auto found = registry.Resolve("service");
  Check(found.status == 0 && found.endpoint == 1, "connect: a listening name resolves to its socket");
  Check(ConnectStatus(registry, "absent", kAppB) == -ECONNREFUSED,
        "connect: an unbound name is ECONNREFUSED before any policy check");
}

void ConnectFollowsBothSelinuxLayers() {
  Registry registry;
  registry.Bind("a", 1, kAppA);
  registry.Listen(1);
  Check(ConnectStatus(registry, "a", kAppA) == 0, "policy: the same app (same domain and level) connects");
  Check(ConnectStatus(registry, "a", kAppB) == -EACCES,
        "policy: another target-34 app is EACCES (levelFrom=all: MLS levels differ)");
  Check(registry.Resolve("a").endpoint == 1, "policy: a denied connect leaves the binding as it was");
  Check(ConnectStatus(registry, "a", kAppA) == 0, "policy: the owner still connects after a denial");

  registry.Bind("legacy", 2, App(10070, 26));
  registry.Listen(2);
  Check(ConnectStatus(registry, "legacy", App(10071, 27)) == 0,
        "policy: two apps targeting 26-27 share untrusted_app_27 at the user level, allowed");
  Check(ConnectStatus(registry, "legacy", App(10072, 25)) == -EACCES,
        "policy: a target-25 app to a target-26 app is EACCES (domains differ)");
  Check(ConnectStatus(registry, "legacy", names::ContextOf(names::Caller::kSystemServer, 1000, std::nullopt)) ==
            -EACCES,
        "policy: system_server to an app is EACCES (no type-enforcement allow)");
  Check(ConnectStatus(registry, "legacy", names::ContextOf(names::Caller::kShell, 2000, std::nullopt)) == -EACCES,
        "policy: shell to an app is EACCES");

  registry.Bind("gms", 3, App(10080, 30, AppClass::kGmsCore));
  registry.Listen(3);
  Check(ConnectStatus(registry, "gms", App(10081, 30, AppClass::kGmsCore)) == 0,
        "policy: gmscore_app to gmscore_app at the user level, allowed");
  Check(ConnectStatus(registry, "gms", App(10082, 30, AppClass::kPrivileged)) == -EACCES,
        "policy: priv_app to gmscore_app is EACCES");
}

void UnauthenticatedCallersStayApart() {
  Registry registry;
  registry.Bind("tool", 1, kUnauthenticated);
  registry.Listen(1);
  registry.Bind("app", 2, kAppA);
  registry.Listen(2);
  Check(ConnectStatus(registry, "tool", kUnauthenticated) == 0,
        "unauthenticated: callers without an identity reach each other (Gesher choice)");
  Check(ConnectStatus(registry, "tool", kAppA) == -EACCES, "unauthenticated: an app cannot reach them");
  Check(ConnectStatus(registry, "app", kUnauthenticated) == -EACCES, "unauthenticated: they cannot reach an app");
}

// Invalid authenticated metadata must not become authority to use tooling IPC.
// Exercise the registry's actual resolve/authorize sequence in both directions.
void InvalidApplicationsCannotConnect() {
  const SecurityContext invalid[] = {
      names::ContextOf(names::Caller::kApplication, 10061, std::nullopt),
      names::ContextOf(names::Caller::kApplication, 10062, std::nullopt),
      names::ContextOf(names::Caller::kApplication, 10061, LaunchPolicy{static_cast<AppClass>(0), 34}),
      names::ContextOf(names::Caller::kApplication, 1000, LaunchPolicy{AppClass::kOrdinary, 34}),
  };
  const SecurityContext peers[] = {kUnauthenticated, kAppA, kAppB,
      names::ContextOf(names::Caller::kSystemServer, 1000, std::nullopt)};
  for (const auto& app : invalid) {
    Registry registry;
    Check(registry.Bind("invalid", 1, app) == 0 && registry.Listen(1),
          "invalid identity: binding still reserves one global name");
    Check(registry.Bind("invalid", 2, kAppA) == -EADDRINUSE,
          "invalid identity: a reserved name keeps global collisions");
    for (const auto& peer : peers) {
      Check(ConnectStatus(registry, "invalid", peer) == -EACCES,
            "invalid identity: every peer is denied a connection to its listener");
      Check(names::Authorize(app, peer) == -EACCES,
            "invalid identity: it is denied a connection to every peer");
    }
    for (const auto& other : invalid) {
      Check(ConnectStatus(registry, "invalid", other) == -EACCES &&
            names::Authorize(app, other) == -EACCES,
            "invalid identity: even itself and other invalid applications are denied");
    }
  }
  Check(names::Authorize(kUnauthenticated, kUnauthenticated) == 0,
        "invalid identity: genuine unauthenticated tools still reach each other");
}

void ReleaseFreesTheName() {
  Registry registry;
  registry.Bind("lock", 1, kAppA);
  registry.Listen(1);
  Check(registry.Release(1), "release: the last reference to the bound socket frees its name");
  Check(!registry.Release(1), "release: a second release finds nothing");
  Check(!registry.Release(9), "release: a socket that never bound frees nothing");
  Check(registry.Resolve("lock").status == -ECONNREFUSED, "release: a freed name is ECONNREFUSED");
  Check(registry.Bind("lock", 2, kAppB) == 0, "release: another app may bind a freed name");
  Check(registry.NameOf(1) == std::nullopt, "release: the released socket has no name");
  Check(registry.Size() == 1, "release: only the new binding remains");
}

void CallerContexts() {
  using names::Caller;
  const auto app = names::ContextOf(Caller::kApplication, 10061, LaunchPolicy{AppClass::kOrdinary, 34});
  const auto expected = policy::ForApplication(10061, LaunchPolicy{AppClass::kOrdinary, 34});
  Check(expected && app.domain == expected->domain && app.level == expected->level,
        "caller: an app's context comes from its UID and trusted launch policy");
  Check(names::ContextOf(Caller::kApplication, 10061, std::nullopt).domain == policy::Domain::kInvalid,
        "caller: an app enrolled without a launch policy is invalid, never a tooling caller");
  Check(names::ContextOf(Caller::kApplication, 1000, LaunchPolicy{AppClass::kOrdinary, 34}).domain ==
            policy::Domain::kInvalid,
        "caller: an app UID outside 10000-19999 with an ordinary policy is invalid");
  Check(names::ContextOf(Caller::kSystemServer, 1000, std::nullopt).domain == policy::Domain::kSystemServer,
        "caller: the system server role is system_server");
  Check(names::ContextOf(Caller::kServiceManager, 1000, std::nullopt).domain == policy::Domain::kServiceManager,
        "caller: the service manager role is servicemanager");
  Check(names::ContextOf(Caller::kShell, 2000, std::nullopt).domain == policy::Domain::kShell,
        "caller: the launcher and operator roles are shell");
  Check(names::ContextOf(Caller::kUnknown, 10061, LaunchPolicy{AppClass::kOrdinary, 34}).domain ==
            policy::Domain::kUnauthenticated,
        "caller: no authenticated identity is unauthenticated, whatever else is known");
}

}  // namespace

// The protected broker's resolution (ResolveNative): the broker learns that
// a bound socket listens, or that its last reference is gone, only when it
// asks, and asks in Linux's order.
struct NativeState {
  std::map<Endpoint, bool> listening;
  std::map<Endpoint, bool> released;
  int released_asks = 0;
  int listening_asks = 0;
};

names::NativeResolution<Endpoint> ResolveNative(Registry& registry, NativeState& state, const std::string& name,
                                                const SecurityContext& client) {
  return names::ResolveNative(registry, name, client,
      [&](Endpoint endpoint) { ++state.released_asks; return state.released[endpoint]; },
      [&](Endpoint endpoint) { ++state.listening_asks; return state.listening[endpoint]; });
}

void NativeResolutionFollowsLinuxOrder() {
  Registry registry;
  NativeState state;
  auto found = ResolveNative(registry, state, "srv", kAppA);
  Check(found.status == -ECONNREFUSED && !found.released, "native: a name nobody bound is ECONNREFUSED");
  Check(state.released_asks == 0 && state.listening_asks == 0, "native: an unbound name asks the socket nothing");

  Check(registry.Bind("srv", 1, kAppA) == 0, "native: bind");
  Check(registry.Bound("srv") == std::optional<Endpoint>(1) && !registry.Bound("other"),
        "native: Bound finds the socket of a name that does not listen yet");
  found = ResolveNative(registry, state, "srv", kAppA);
  Check(found.status == -ECONNREFUSED, "native: a bound name that does not listen is ECONNREFUSED");
  found = ResolveNative(registry, state, "srv", kAppB);
  Check(found.status == -ECONNREFUSED,
        "native: a denied caller of a name that does not listen gets ECONNREFUSED, not EACCES");

  state.listening[1] = true;
  found = ResolveNative(registry, state, "srv", kAppB);
  Check(found.status == -EACCES && found.endpoint == 1 && !found.released,
        "native: another app targeting SDK 34 gets EACCES once the socket listens");
  Check(registry.Size() == 1 && registry.Bound("srv") == std::optional<Endpoint>(1),
        "native: a denied connect leaves the binding as it is");
  found = ResolveNative(registry, state, "srv", kAppA);
  Check(found.status == 0 && found.endpoint == 1, "native: the binding app connects to its listener");
  state.listening[1] = false;  // the broker saw it listen once; listening lasts until the socket goes
  found = ResolveNative(registry, state, "srv", kAppA);
  Check(found.status == 0, "native: a listener stays one until its last reference goes");

  state.released[1] = true;
  found = ResolveNative(registry, state, "srv", kAppB);
  Check(found.status == -ECONNREFUSED && found.released && found.endpoint == 1,
        "native: a socket whose last reference is gone frees its name: ECONNREFUSED, even for a denied caller");
  Check(registry.Size() == 0 && !registry.NameOf(1), "native: the freed name is gone from the table");
  Check(registry.Bind("srv", 2, kAppB) == 0, "native: another app binds the freed name");
  found = ResolveNative(registry, state, "srv", kAppB);
  Check(found.status == -ECONNREFUSED && !found.released, "native: the new binding does not listen yet");

  const std::string embedded = Bytes("a\0b", 3);
  Check(registry.Bind(embedded, 3, LegacyA()) == 0 && registry.Bind("a", 4, LegacyA()) == 0,
        "native: a name and its bytes before an embedded NUL are two names");
  state.listening[3] = true;
  found = ResolveNative(registry, state, embedded, LegacyB());
  Check(found.status == 0 && found.endpoint == 3, "native: legacy apps of one domain and level connect");
  found = ResolveNative(registry, state, "a", LegacyB());
  Check(found.status == -ECONNREFUSED && found.endpoint == 4, "native: the prefix name does not listen");
}

void RouteKeepsOneNamespacePerEnvironment() {
  using names::Namespace;
  using names::Route;
  Check(Route(true, false, true) == Namespace::kManagedBroker,
        "route: a managed socket goes to the unprotected broker's table");
  Check(Route(false, true, true) == Namespace::kProtectedBroker,
        "route: the protected runtime goes to its broker's table");
  Check(Route(true, true, true) == Namespace::kManagedBroker,
        "route: a managed socket is the managed broker's even if a protected endpoint shows");
  Check(Route(false, false, true) == Namespace::kUnavailable,
        "route: a broker that cannot take the socket fails it, never another namespace");
  Check(Route(false, false, false) == Namespace::kStandalone,
        "route: only a process no broker serves uses the standalone namespace");
}

std::string Narrow(std::wstring_view text) {
  std::string narrow;
  for (const wchar_t c : text) narrow.push_back(static_cast<char>(c));
  return narrow;
}

// The protected broker's transport directory (abstract_transport.h), built
// as the protected session builds it: %ProgramData%\Gesher Protected Android,
// then abstract-<16 digits of the SHA-256 of the environment's data root>.
// The data root itself (<parent>\<desktop SID>\desktop-<profile hash>) is far
// too long for a transport under it, which is why the transports are not in
// its tmp\server (the system_server's TEMP).
void TransportDirectoryFitsSunPath() {
  namespace transport = gesher::abstract_transport;
  const std::wstring parent = std::wstring(L"C:\\ProgramData") + L"\\Gesher Protected Android";
  Check(parent == transport::kDefaultParent, "transport: the default protected parent");
  // The longest SID a desktop user has (S-1-5-21, three domain words and a
  // RID, each up to 4294967295) and the persistent device's profile hash.
  const std::wstring longest_sid = L"S-1-5-21-4294967295-4294967295-4294967295-4294967295";
  const std::wstring typical_sid = L"S-1-5-21-3623811015-3361044348-30300820-1001";
  const std::wstring profile_hash(64, L'f');
  const std::wstring hash = L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  for (const auto& sid : {typical_sid, longest_sid}) {
    const std::wstring root = parent + L"\\" + sid + L"\\desktop-" + profile_hash;
    const std::wstring temporary = root + L"\\tmp\\server\\gesher-abstract";
    Check(!transport::Fits(temporary.size()),
          "transport: a transport in the data root's tmp\\server would not fit sun_path");
    const std::wstring directory = transport::Directory(parent, hash);
    Check(directory == parent + L"\\abstract-0123456789abcdef", "transport: the directory's name");
    Check(transport::Fits(directory.size()) && transport::TransportBytes(directory.size()) == 91,
          "transport: a transport in the environment's directory fits sun_path");
    Check(transport::PathProblem(Narrow(directory)) == nullptr, "transport: the broker takes the directory");
  }
  Check(transport::kMaxDirectoryBytes == 81 && transport::Fits(81) && !transport::Fits(82),
        "transport: 81 bytes of directory leave a transport its 107 bytes and NUL");
  const std::wstring moved = transport::Directory(L"D:\\Machine Data\\ProgramData\\Gesher Protected Android", hash);
  Check(transport::Fits(moved.size()), "transport: a moved %ProgramData% of up to 55 bytes still fits");
  const std::wstring far = transport::Directory(
      L"D:\\Machine Data\\Shared\\Windows\\ProgramData\\Gesher Protected Android", hash);
  Check(!transport::Fits(far.size()) && transport::PathProblem(Narrow(far)) != nullptr,
        "transport: a directory too long for sun_path is refused, not truncated");
  Check(transport::Directory(parent, L"0123").empty(), "transport: a short hash names no directory");
  Check(transport::Directory(parent, L"0123456789ABCDEF").empty(), "transport: only a lowercase digest");
  Check(transport::Directory(parent, L"..\\..\\..\\..\\x").empty(), "transport: a hash is no path");
  Check(transport::Directory(parent + L"\\", hash) == transport::Directory(parent, hash),
        "transport: a trailing separator of the parent is dropped");
  // The parent's entries that uninstall removes, a repair skips and a test
  // tells apart from the desktop users' <SID> directories.
  Check(transport::IsDirectoryName(L"abstract-0123456789abcdef"), "transport: a directory's own name is one");
  const std::wstring built = transport::Directory(parent, hash);
  Check(transport::IsDirectoryName(std::wstring_view(built).substr(built.rfind(L'\\') + 1)),
        "transport: Directory builds a name IsDirectoryName takes");
  static_assert(transport::IsDirectoryName(L"abstract-fedcba9876543210"), "a constant expression");
  for (const wchar_t* other : {L"S-1-5-21-3623811015-3361044348-30300820-1001", L"abstract-", L"abstract-0123456789abcde",
                               L"abstract-0123456789abcdef0", L"abstract-0123456789ABCDEF", L"Abstract-0123456789abcdef",
                               L"abstract-0123456789abcdeg", L"xabstract-0123456789abcde", L"abstract-..\\0123456789ab"}) {
    Check(!transport::IsDirectoryName(other), "transport: only abstract-<16 lowercase hex digits> is a directory's name");
  }
  Check(transport::PathProblem("") != nullptr, "transport: no directory is refused");
  Check(transport::PathProblem("C:\\ProgramData\\Gesher Protected Android\\abstract-\xe9") != nullptr,
        "transport: a directory that is not printable ASCII is refused");
}

// How the protected session prepares the directory (abstract_transport.h
// PrepareDirectory) when it cannot use it: remove it, make it again, and
// otherwise start binderd without it. Never stop startup, and never pass a
// directory that failed a check. Win32 statuses, as the session's steps
// return them.
struct FakeDirectory {
  // Each make's result in turn (0 succeeds), with the stage it stops at.
  std::vector<unsigned long> makes;
  const char* failing_stage = "data.abstract-transport.verify";
  unsigned long removal = 0;
  bool removal_link = false;
  int made = 0, removed = 0;
  bool again_seen = false;
  gesher::abstract_transport::Preparation Run() {
    return gesher::abstract_transport::PrepareDirectory(
        [this](bool again, const char** stage) -> unsigned long {
          if (again != (made > 0)) again_seen = true;  // `again` must say whether it was removed
          const unsigned long status = made < static_cast<int>(makes.size()) ? makes[static_cast<size_t>(made)] : 0;
          ++made;
          *stage = status ? failing_stage : "data.abstract-transport.verify";
          return status;
        },
        [this](bool* link) -> unsigned long {
          ++removed;
          *link = removal_link;
          return removal;
        });
  }
};

void TransportDirectoryNeverStopsStartup() {
  namespace transport = gesher::abstract_transport;
  {
    FakeDirectory directory;
    directory.makes = {0};
    const auto result = directory.Run();
    Check(result.available && !result.recreated && !result.refused_stage && !result.unavailable_stage &&
              directory.made == 1 && directory.removed == 0,
          "transport preparation: a directory that serves is used as it is, never removed");
  }
  {
    // Explorer's Continue left an entry for the desktop user (win32=5,
    // ace_desktop_user): removed and made again.
    FakeDirectory directory;
    directory.makes = {5, 0};
    directory.failing_stage = "data.abstract-transport.validate";
    const auto result = directory.Run();
    Check(result.available && result.recreated && result.refused_status == 5 &&
              std::string_view(result.refused_stage) == "data.abstract-transport.validate" &&
              !result.unavailable_stage && directory.made == 2 && directory.removed == 1 && !directory.again_seen,
          "transport preparation: a refused directory is removed and made again");
  }
  {
    // A junction or symbolic link at the path or in it: nothing is made again.
    FakeDirectory directory;
    directory.makes = {5, 0};
    directory.removal = 4395;  // ERROR_REPARSE_POINT_ENCOUNTERED
    directory.removal_link = true;
    const auto result = directory.Run();
    Check(!result.available && !result.recreated && directory.made == 1 && directory.removed == 1 &&
              std::string_view(result.unavailable_stage) == transport::kLinkStage &&
              result.unavailable_status == 4395 && result.refused_status == 5,
          "transport preparation: a link makes the names unavailable, never followed or made again");
  }
  {
    FakeDirectory directory;
    directory.makes = {5, 0};
    directory.removal = 32;  // ERROR_SHARING_VIOLATION
    const auto result = directory.Run();
    Check(!result.available && directory.made == 1 &&
              std::string_view(result.unavailable_stage) == transport::kResetStage && result.unavailable_status == 32,
          "transport preparation: a removal that fails makes the names unavailable");
  }
  {
    FakeDirectory directory;
    directory.makes = {5, 1314};  // the second make fails too (ERROR_PRIVILEGE_NOT_HELD)
    directory.failing_stage = "data.abstract-transport.grant";
    const auto result = directory.Run();
    Check(!result.available && !result.recreated && directory.made == 2 && directory.removed == 1 &&
              std::string_view(result.unavailable_stage) == "data.abstract-transport.grant" &&
              result.unavailable_status == 1314,
          "transport preparation: a directory that fails again is not used, and startup goes on");
  }
  {
    FakeDirectory directory;
    directory.makes = {5, 5, 0};
    const auto result = directory.Run();
    Check(!result.available && directory.made == 2 && directory.removed == 1,
          "transport preparation: one removal and one more make, no loop");
  }
}

int main() {
  BindTakesTheNameForEveryCaller();
  NamesAreBytes();
  ConnectFindsOnlyListeners();
  ConnectFollowsBothSelinuxLayers();
  UnauthenticatedCallersStayApart();
  InvalidApplicationsCannotConnect();
  ReleaseFreesTheName();
  CallerContexts();
  NativeResolutionFollowsLinuxOrder();
  RouteKeepsOneNamespacePerEnvironment();
  TransportDirectoryFitsSunPath();
  TransportDirectoryNeverStopsStartup();
  std::printf("abstract names: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
