// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// The desktop proxy settings as the protected runtime uses them
// (compat/net/desktop_proxy_settings.h): Chromium's switches for a protected
// app's WebView2 (only for a proxy the app's network rules let it reach), and
// the loopback endpoints its WFP policy admits. Pure
// functions; the WFP rules themselves are native_network_policy_test's. The
// switches are checked with Windows' own command-line parser
// (CommandLineToArgvW, which Chromium's command line uses). A proxy's name is
// judged by the addresses an injected resolver gives; the WebView host's real
// resolver (system_resolver.h) is checked against Windows' own for localhost
// and its time limit.
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include "../../compat/net/desktop_proxy_settings.h"
#include "../../compat/net/system_resolver.h"
#include "../../compat/usb_storage/local_proxy_endpoints.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace proxy = gesher::net::desktop_proxy;
namespace {
int failures = 0;
void Check(bool ok, const char* label) {
  std::printf("%s: %s\n", ok ? "PASS" : "FAIL", label);
  if (!ok) ++failures;
}
proxy::LocalEndpoint V4(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
  proxy::LocalEndpoint e{4, {}, port};
  e.address[0] = a; e.address[1] = b; e.address[2] = c; e.address[3] = d;
  return e;
}
proxy::LocalEndpoint V6Loopback(uint16_t port) {
  proxy::LocalEndpoint e{6, {}, port};
  e.address[15] = 1;
  return e;
}
std::vector<proxy::LocalEndpoint> Endpoints(const wchar_t* list, const wchar_t* pac = L"") {
  proxy::Settings settings;
  settings.proxy = list;
  settings.pac_url = pac;
  return proxy::LocalEndpoints(settings);
}
// The arguments WebView2's browser process gets, split as Chromium splits them:
// the switches before and after stand for the host's other arguments, so a
// value that ran on would change them too.
std::vector<std::wstring> Argv(const std::wstring& arguments) {
  const std::wstring line = L"msedgewebview2.exe --before " + arguments + L" --after";
  int count = 0;
  wchar_t** argv = CommandLineToArgvW(line.c_str(), &count);
  std::vector<std::wstring> out;
  if (!argv) return {L"<CommandLineToArgvW failed>"};
  for (int i = 1; i < count; ++i) out.emplace_back(argv[i]);
  LocalFree(argv);
  return out;
}
// Whether the switches, split by Windows, are exactly the intended ones with
// the settings' (trimmed) values unchanged, or there are none for kInvalid.
bool ExactSwitches(const proxy::Settings& settings) {
  std::wstring arguments;
  const auto mode = proxy::ChromiumArguments(settings, &arguments);
  const auto pac = proxy::detail::Trim(settings.pac_url), server = proxy::detail::Trim(settings.proxy),
             bypass = proxy::detail::Trim(settings.bypass);
  std::vector<std::wstring> expected{L"--before"};
  switch (mode) {
    case proxy::Mode::kInvalid:
    case proxy::Mode::kUnreachable: if (!arguments.empty()) return false; expected.clear(); break;
    case proxy::Mode::kPac: expected.push_back(L"--proxy-pac-url=" + pac); break;
    case proxy::Mode::kFixed:
      expected.push_back(L"--proxy-server=" + server);
      if (!bypass.empty()) expected.push_back(L"--proxy-bypass-list=" + bypass);
      break;
    case proxy::Mode::kAutoDetect: expected.push_back(L"--proxy-auto-detect"); break;
    case proxy::Mode::kDirect: expected.push_back(L"--no-proxy-server"); break;
  }
  if (mode == proxy::Mode::kInvalid || mode == proxy::Mode::kUnreachable) return true;
  expected.push_back(L"--after");
  return Argv(arguments) == expected;
}
bool Contains(const std::vector<std::wstring>& argv, const wchar_t* value) {
  for (const auto& argument : argv)
    if (argument == value) return true;
  return false;
}
std::wstring Arguments(bool auto_detect, const wchar_t* pac, const wchar_t* server, const wchar_t* bypass,
                       proxy::Mode* mode) {
  proxy::Settings settings{auto_detect, pac, server, bypass};
  std::wstring out;
  *mode = proxy::ChromiumArguments(settings, &out);
  return out;
}
// An isolated app's reach: INTERNET, and the LAN and PC-localhost grants as
// given. The PC is DESKTOP-PC (also desktop-pc.corp.example) at 192.168.1.20
// and 2001:db8:1::20, on the on-link subnets 192.168.1.0/24 and
// 203.0.113.0/24 (a global subnet on the LAN).
proxy::Address A4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) { return {4, {a, b, c, d}}; }
proxy::Reach Isolated(bool lan, bool host, int* reads = nullptr) {
  proxy::Reach reach;
  reach.internet = true;
  reach.private_network = lan;
  reach.host_loopback = host;
  reach.host_names = {L"DESKTOP-PC", L"desktop-pc", L"desktop-pc.corp.example."};
  reach.host_network = [reads](proxy::HostNetwork* network) {
    if (reads) ++*reads;
    proxy::Address own6{6, {0x20, 0x01, 0x0d, 0xb8, 0, 1}};
    own6.bytes[15] = 0x20;
    network->addresses = {A4(127, 0, 0, 1), A4(192, 168, 1, 20), own6};
    network->on_link = {{A4(192, 168, 1, 0), 24}, {A4(203, 0, 113, 0), 24}, {A4(0, 0, 0, 0), 0}};
    return true;
  };
  return reach;
}
proxy::Address A6(std::initializer_list<uint8_t> head, uint8_t last) {
  proxy::Address address{6, {}};
  size_t i = 0;
  for (uint8_t byte : head) address.bytes[i++] = byte;
  address.bytes[15] = last;
  return address;
}
// Isolated(lan, host) whose resolver answers from names (a name absent from
// it fails to resolve), counting each lookup per name.
proxy::Reach Resolving(bool lan, bool host, std::map<std::wstring, std::vector<proxy::Address>> names,
                       std::shared_ptr<std::map<std::wstring, int>> lookups) {
  auto reach = Isolated(lan, host);
  reach.resolve = [names = std::move(names), lookups](std::wstring_view name, std::vector<proxy::Address>* out) {
    ++(*lookups)[std::wstring(name)];
    const auto found = names.find(std::wstring(name));
    if (found == names.end()) return false;
    *out = found->second;
    return true;
  };
  return reach;
}
int Lookups(const std::shared_ptr<std::map<std::wstring, int>>& lookups) {
  int total = 0;
  for (const auto& [name, count] : *lookups) total += count;
  return total;
}
// The mode for these settings and this reach; the switches must be
// ChromiumArguments' own exactly, or none for kUnreachable.
proxy::Mode ModeFor(const proxy::Reach& reach, const wchar_t* server, const wchar_t* pac = L"",
                    bool auto_detect = false) {
  const proxy::Settings settings{auto_detect, pac, server, L""};
  std::wstring arguments, unrestricted;
  const auto mode = proxy::ChromiumArguments(settings, reach, &arguments);
  proxy::ChromiumArguments(settings, &unrestricted);
  if (mode == proxy::Mode::kUnreachable ? !arguments.empty() : arguments != unrestricted)
    return proxy::Mode::kInvalid;
  return mode;
}
}  // namespace

int main() {
  proxy::Mode mode{};
  // Chromium's switches: one mode, PAC before a server before detection.
  Check(Arguments(false, L"", L"127.0.0.1:8080", L"<local>;*.corp", &mode) ==
            L"--proxy-server=\"127.0.0.1:8080\" --proxy-bypass-list=\"<local>;*.corp\"" &&
            mode == proxy::Mode::kFixed, "fixed server and bypass list");
  Check(Arguments(true, L"", L"http=127.0.0.1:8080;https=127.0.0.1:8443", L"", &mode) ==
            L"--proxy-server=\"http=127.0.0.1:8080;https=127.0.0.1:8443\"" && mode == proxy::Mode::kFixed,
        "a configured server comes before automatic detection; no empty bypass switch");
  Check(Arguments(true, L"http://127.0.0.1:9000/proxy.pac", L"127.0.0.1:8080", L"", &mode) ==
            L"--proxy-pac-url=\"http://127.0.0.1:9000/proxy.pac\"" && mode == proxy::Mode::kPac,
        "a PAC script comes first");
  Check(Arguments(true, L"", L"", L"", &mode) == L"--proxy-auto-detect" && mode == proxy::Mode::kAutoDetect,
        "automatic detection alone");
  Check(Arguments(false, L"", L"", L"", &mode) == L"--no-proxy-server" && mode == proxy::Mode::kDirect,
        "no proxy: direct, not the runtime account's settings");
  Check(Arguments(false, L"", L"127.0.0.1:1\" --remote-debugging-port=9222", L"", &mode).empty() &&
            mode == proxy::Mode::kInvalid, "a quote cannot add another switch");
  Check(Arguments(false, L"", L"127.0.0.1:1\n--x", L"", &mode).empty() && mode == proxy::Mode::kInvalid,
        "control characters are refused");

  // Windows' parser: a backslash before the closing quote escapes it, so a
  // value ending in one would run on and let the next value add switches. The
  // harness sees that composition inject a switch...
  Check(Contains(Argv(L"--proxy-server=\"127.0.0.1:8080\\\" --proxy-bypass-list=\"x --ignore-certificate-errors --y=\""),
                 L"--ignore-certificate-errors"),
        "the parser: a trailing backslash would let the bypass list add a switch");
  // ...and ChromiumArguments refuses every backslash and quote.
  Check(Arguments(false, L"", L"127.0.0.1:8080\\", L"x --ignore-certificate-errors --y=", &mode).empty() &&
            mode == proxy::Mode::kInvalid, "a trailing backslash in the proxy server adds no switches");
  Check(Arguments(false, L"", L"127.0.0.1:8080\\", L"x --renderer-cmd-prefix=calc --y=", &mode).empty() &&
            mode == proxy::Mode::kInvalid, "a trailing backslash cannot add --renderer-cmd-prefix");
  Check(Arguments(false, L"http://127.0.0.1:9000/proxy.pac\\", L"", L"", &mode).empty() &&
            mode == proxy::Mode::kInvalid, "a trailing backslash in the PAC URL adds no switches");
  Check(Arguments(false, L"", L"127.0.0.1:8080", L"<local>\\", &mode).empty() && mode == proxy::Mode::kInvalid,
        "a trailing backslash in the bypass list adds no switches");
  Check(Arguments(false, L"", L"127.0.0.1:8080", L"a\\b", &mode).empty() && mode == proxy::Mode::kInvalid,
        "a backslash anywhere adds no switches");
  Check(Arguments(false, L"", L"127.0.0.1:8080", L"<local>\" --ignore-certificate-errors", &mode).empty() &&
            mode == proxy::Mode::kInvalid, "a quote in the bypass list adds no switches");
  Check(Arguments(false, L"http://127.0.0.1/\"x\".pac", L"", L"", &mode).empty() && mode == proxy::Mode::kInvalid,
        "embedded quotes in the PAC URL add no switches");
  {
    // Spaces stay inside their quoted value: a bypass list that reads like a
    // switch is only a (useless) bypass entry.
    const proxy::Settings settings{false, L"", L"127.0.0.1:8080", L"<local>; --some-switch"};
    Check(ExactSwitches(settings), "a bypass list containing \" --some-switch\" stays one argument");
    std::wstring arguments;
    proxy::ChromiumArguments(settings, &arguments);
    Check(!Contains(Argv(arguments), L"--some-switch"), "no --some-switch argument");
  }
  for (const auto& settings : {proxy::Settings{false, L"", L"127.0.0.1:8080", L"<local>;*.corp"},
                               proxy::Settings{true, L"  http://127.0.0.1:9000/proxy.pac  ", L"", L""},
                               proxy::Settings{false, L"", L"http=127.0.0.1:8080 https=127.0.0.1:8443", L""},
                               proxy::Settings{true, L"", L"", L""}, proxy::Settings{}})
    Check(ExactSwitches(settings), "Windows' parser gives exactly the intended switches");
  {
    // Every combination of the characters that matter to Windows' parser:
    // either no switches, or exactly the intended ones.
    static constexpr wchar_t kAlphabet[] = L"a1:.\\\" \t;-=<>*/";
    uint32_t seed = 0x915;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    const auto random_value = [&] {
      std::wstring value;
      for (unsigned n = next() % 10; n; --n) value.push_back(kAlphabet[next() % (std::size(kAlphabet) - 1)]);
      return value;
    };
    // Host-like values too, so that the Reach overload judges many hosts.
    static constexpr const wchar_t* kTokens[] = {
        L"127.0.0.1", L"localhost", L"[::1]", L"10.0.0.5", L"192.168.1.20", L"198.51.100.7", L"[fe80::1]",
        L"[::ffff:10.0.0.5]", L"proxy", L"proxy.example", L"desktop-pc", L"wpad.local", L"x.localhost", L"127.1",
        L":8080", L":3128", L":0", L";", L" ", L",", L"http=", L"socks=", L"https://", L"quic://", L"direct://",
        L"/proxy.pac", L"[", L"]", L"@", L"%2e", L"."};
    const auto host_like = [&] {
      std::wstring value;
      for (unsigned n = next() % 8; n; --n) value += kTokens[next() % std::size(kTokens)];
      return value;
    };
    // Every reach gives ChromiumArguments' own switches exactly, or none
    // (kUnreachable) and only for a proxy or PAC script; unisolated, or with
    // every grant, always the switches; without INTERNET, no proxy server or
    // PAC script (a list of only direct:// entries names none).
    const std::map<std::wstring, std::vector<proxy::Address>> names{
        {L"proxy", {A4(10, 0, 0, 5)}}, {L"proxy.example", {A4(198, 51, 100, 7), A4(192, 168, 1, 20)}},
        {L"wpad.local", {A4(127, 0, 0, 1)}}};
    auto lookups = std::make_shared<std::map<std::wstring, int>>();
    proxy::Reach unisolated, offline = Isolated(true, true);
    unisolated.unrestricted = true;
    offline.internet = false;
    const proxy::Reach reaches[] = {Isolated(false, false), Isolated(true, false), Isolated(false, true),
                                    Isolated(true, true), unisolated, offline,
                                    Resolving(false, false, names, lookups), Resolving(true, false, names, lookups),
                                    Resolving(false, true, names, lookups)};
    unsigned wrong = 0, valid = 0, reach_wrong = 0, unreachable = 0;
    for (int i = 0; i < 20000; ++i) {
      proxy::Settings settings{next() % 2 == 0, next() % 3 ? L"" : (i % 2 ? random_value() : L"http://" + host_like()),
                               i % 2 ? random_value() : host_like(), random_value()};
      if (!ExactSwitches(settings)) ++wrong;
      std::wstring arguments;
      const auto mode = proxy::ChromiumArguments(settings, &arguments);
      if (mode != proxy::Mode::kInvalid) ++valid;
      const bool judged = mode == proxy::Mode::kPac || mode == proxy::Mode::kFixed;
      for (size_t r = 0; r < std::size(reaches); ++r) {
        std::wstring reached = L"<unset>";
        const auto reach_mode = proxy::ChromiumArguments(settings, reaches[r], &reached);
        const bool same = reach_mode == mode && reached == arguments;
        const bool none = reach_mode == proxy::Mode::kUnreachable && reached.empty();
        unreachable += none;
        if (!(same || (judged && none))) ++reach_wrong;
        if ((r == 3 || r == 4) && !same) ++reach_wrong;  // every grant, unisolated
        if (r == 5 && judged && !none) {  // without INTERNET: only a list that names no server
          int servers = 0;
          proxy::detail::ForEachProxy(proxy::detail::Trim(settings.proxy),
                                      [&servers](std::wstring_view scheme, std::wstring_view) { servers += scheme != L"direct"; });
          if (mode != proxy::Mode::kFixed || servers) ++reach_wrong;
        }
      }
    }
    std::printf("generated settings: %u usable as switches, %u judged unreachable\n", valid, unreachable);
    Check(!wrong && valid > 100, "generated settings: no switch but the intended ones");
    Check(!reach_wrong && unreachable > 100,
          "generated settings with every reach: the same switches, or none for an unreachable proxy");
  }

  // Loopback endpoints of WinHTTP's proxy list.
  Check(Endpoints(L"127.0.0.1:10001") == std::vector{V4(127, 0, 0, 1, 10001)}, "IPv4 loopback server");
  Check(Endpoints(L"localhost:8080") == std::vector{V4(127, 0, 0, 1, 8080), V6Loopback(8080)},
        "localhost: both loopback addresses");
  Check(Endpoints(L"LocalHost.:8080").size() == 2, "localhost: case and a final dot");
  Check(Endpoints(L"[::1]:3128") == std::vector{V6Loopback(3128)}, "IPv6 loopback server");
  Check(Endpoints(L"[0:0:0:0:0:0:0:1]:3128") == std::vector{V6Loopback(3128)}, "IPv6 loopback, long form");
  Check(Endpoints(L"[::ffff:127.0.0.2]:3128") == std::vector{V4(127, 0, 0, 2, 3128)},
        "IPv4-mapped loopback is IPv4");
  Check(Endpoints(L"http=127.0.0.1:8080;https=127.0.0.1:8443 ftp=proxy.example:21") ==
            std::vector{V4(127, 0, 0, 1, 8080), V4(127, 0, 0, 1, 8443)},
        "per-scheme list: only the loopback servers");
  Check(Endpoints(L"socks=127.0.0.1") == std::vector{V4(127, 0, 0, 1, 1080)}, "SOCKS default port");
  Check(Endpoints(L"127.0.0.1") == std::vector{V4(127, 0, 0, 1, 80)}, "HTTP default port");
  Check(Endpoints(L"https://127.0.0.1") == std::vector{V4(127, 0, 0, 1, 443)}, "HTTPS proxy default port");
  Check(Endpoints(L"http://127.0.0.1:8080, 127.0.0.1:8080") == std::vector{V4(127, 0, 0, 1, 8080)},
        "duplicates once");
  Check(Endpoints(L"proxy.example:8080;10.0.0.1:8080;192.168.1.2:3128;[fe80::1]:80").empty(),
        "non-loopback servers are not PC-local endpoints");
  Check(Endpoints(L"127.0.0.1:0;127.0.0.1:65536;127.0.0.1:x;127.0.0.01:80;127.1:80;user@127.0.0.1:80;::1:80").empty(),
        "malformed ports, addresses and credentials give nothing");
  Check(Endpoints(L"127.0.0.1:10001 [::1]:10001") == std::vector{V4(127, 0, 0, 1, 10001), V6Loopback(10001)},
        "whitespace separates entries");
  Check(Endpoints(L"direct://;quic://127.0.0.1:443").empty(), "direct and QUIC entries give nothing");

  // The PAC script's own address; its answers are not known in advance.
  Check(Endpoints(L"", L"http://127.0.0.1:9000/proxy.pac?user=a@b") == std::vector{V4(127, 0, 0, 1, 9000)},
        "a loopback PAC script's address");
  Check(Endpoints(L"", L"https://localhost/wpad.dat").size() == 2, "a PAC script on localhost, default port");
  Check(Endpoints(L"", L"http://wpad.example/wpad.dat").empty(), "a remote PAC script gives nothing");
  Check(Endpoints(L"", L"file://C:/proxy.pac").empty(), "a file PAC script gives nothing");

  {
    std::wstring many;
    for (int port = 1; port <= 40; ++port) many += L"127.0.0.1:" + std::to_wstring(port) + L";";
    Check(Endpoints(many.c_str()).size() == proxy::kMaxLocalEndpoints, "bounded number of endpoints");
  }

  // Only a proxy the app can reach becomes its WebView's switch; one its
  // rules block gives none (kUnreachable), and the WebView goes direct.
  {
    using M = proxy::Mode;
    const auto none = Isolated(false, false), lan = Isolated(true, false), host = Isolated(false, true),
               all = Isolated(true, true);
    Check(ModeFor(none, L"127.0.0.1:8080") == M::kFixed, "a loopback proxy: switch without grants");
    Check(ModeFor(none, L"localhost:8080") == M::kFixed && ModeFor(none, L"[::1]:8080") == M::kFixed,
          "localhost and ::1: switch without grants");
    Check(ModeFor(none, L"192.168.1.5:3128") == M::kUnreachable, "a LAN proxy without the LAN grant: no switch");
    Check(ModeFor(lan, L"192.168.1.5:3128") == M::kFixed, "a LAN proxy with the LAN grant: switch");
    Check(ModeFor(host, L"192.168.1.5:3128") == M::kUnreachable, "the PC-localhost grant does not reach the LAN");
    for (const auto* server : {L"10.1.2.3:8080", L"172.16.0.9:8080", L"100.64.0.1:8080", L"169.254.3.4:8080",
                               L"[fe80::1]:8080", L"[fe80::1%25eth0]:8080", L"[fd00::5]:8080",
                               L"[::ffff:192.168.1.5]:8080", L"203.0.113.7:8080", L"proxy:8080",
                               L"proxy.local:8080", L"proxy.home.arpa:8080", L"http://PROXY.Local.:3128"}) {
      Check(ModeFor(none, server) == M::kUnreachable && ModeFor(lan, server) == M::kFixed,
            "LAN ranges, on-link subnets and LAN names need the LAN grant");
    }
    for (const auto* server : {L"desktop-pc:8080", L"DESKTOP-PC.corp.example:8080", L"desktop-pc.local:8080",
                               L"192.168.1.20:8080", L"[2001:db8:1::20]:8080"}) {
      Check(ModeFor(none, server) == M::kUnreachable && ModeFor(lan, server) == M::kUnreachable &&
                ModeFor(host, server) == M::kFixed,
            "the PC's own name or address needs the PC-localhost grant, not the LAN grant");
    }
    Check(ModeFor(none, L"proxy.example.com:8080") == M::kFixed && ModeFor(none, L"198.51.100.7:8080") == M::kFixed &&
              ModeFor(none, L"[2001:db8::7]:8080") == M::kFixed && ModeFor(none, L"https://proxy.example:443") == M::kFixed,
          "a public proxy, by name or address: switch with INTERNET");
    Check(ModeFor(none, L"http=127.0.0.1:8080;socks=10.0.0.5:1080") == M::kUnreachable &&
              ModeFor(lan, L"http=127.0.0.1:8080;socks=10.0.0.5:1080") == M::kFixed,
          "every server of a per-scheme list must be reachable");
    Check(ModeFor(none, L"127.0.0.1:8080;direct://") == M::kFixed, "direct:// names no server");
    Check(ModeFor(none, L"quic://127.0.0.1:443") == M::kUnreachable && ModeFor(host, L"quic://127.0.0.1:443") == M::kFixed,
          "loopback the permits do not admit needs the PC-localhost grant");
    Check(ModeFor(none, L"filter.localhost:8080") == M::kUnreachable && ModeFor(host, L"filter.localhost:8080") == M::kFixed,
          "*.localhost is loopback");
    {
      std::wstring many;
      for (int port = 1; port <= 17; ++port) many += L"127.0.0.1:" + std::to_wstring(port) + L";";
      Check(ModeFor(none, many.c_str()) == M::kUnreachable, "loopback beyond the admitted 16 is not reached");
    }
    for (const auto* server : {L"127.1:8080", L"0x7f.0.0.1:8080", L"2130706433:8080", L"10.1:8080",
                               L"pr%6fxy.example:8080", L"[::]:8080", L"[zz::1]:8080", L"quic://proxy.example"}) {
      Check(ModeFor(lan, server) == M::kUnreachable && ModeFor(host, server) == M::kUnreachable &&
                ModeFor(all, server) == M::kFixed,
            "a host Gesher cannot judge needs every grant");
    }
    // The PAC script's own address, judged the same way.
    Check(ModeFor(none, L"", L"http://127.0.0.1:9000/proxy.pac") == M::kPac, "a loopback PAC script: switch");
    Check(ModeFor(none, L"", L"http://192.168.1.2/proxy.pac") == M::kUnreachable,
          "a PAC script on the LAN without the LAN grant: no switch");
    Check(ModeFor(lan, L"", L"http://192.168.1.2/proxy.pac") == M::kPac, "a PAC script on the LAN with the grant");
    Check(ModeFor(none, L"", L"http://wpad/wpad.dat") == M::kUnreachable, "a PAC script on a LAN name: no switch");
    Check(ModeFor(none, L"", L"https://pac.example.com/proxy.pac") == M::kPac, "a public PAC script: switch");
    Check(ModeFor(none, L"", L"http://desktop-pc:8080/proxy.pac") == M::kUnreachable &&
              ModeFor(host, L"", L"http://desktop-pc:8080/proxy.pac") == M::kPac,
          "a PAC script by the PC's name needs the PC-localhost grant");
    Check(ModeFor(none, L"", L"file://C:/proxy.pac") == M::kUnreachable && ModeFor(all, L"", L"file://C:/proxy.pac") == M::kPac,
          "a PAC URL that is not http(s) is not judged");
    Check(ModeFor(none, L"127.0.0.1:8080", L"http://192.168.1.2/proxy.pac") == M::kUnreachable,
          "the mode stays the PR's: an unreachable PAC script gives no switches, not the server's");
    // Automatic detection and no proxy are unchanged.
    Check(ModeFor(none, L"", L"", true) == M::kAutoDetect, "automatic detection: unchanged");
    Check(ModeFor(none, L"") == M::kDirect, "no proxy: unchanged");
    // No INTERNET: nothing is reached.
    proxy::Reach offline = Isolated(true, true);
    offline.internet = false;
    Check(ModeFor(offline, L"127.0.0.1:8080") == M::kUnreachable && ModeFor(offline, L"proxy.example.com:80") == M::kUnreachable,
          "without INTERNET no proxy is reached");
    // Not in an AppContainer: Gesher's rules do not apply.
    proxy::Reach unisolated;
    unisolated.unrestricted = true;
    Check(ModeFor(unisolated, L"192.168.1.5:3128") == M::kFixed && ModeFor(unisolated, L"desktop-pc:8080") == M::kFixed,
          "an unisolated app keeps every switch");
    // The PC's addresses are read once, and only for an address literal.
    int reads = 0;
    const auto counted = Isolated(false, false, &reads);
    ModeFor(counted, L"127.0.0.1:8080;localhost:8081;proxy.example:80");
    Check(reads == 0, "names and loopback need no address table");
    reads = 0;
    std::wstring arguments;
    proxy::ChromiumArguments(proxy::Settings{false, L"", L"198.51.100.7:80;198.51.100.8:80", L""}, counted, &arguments);
    Check(reads == 1, "the address table is read once");
    proxy::Reach unreadable = Isolated(true, false);
    unreadable.host_network = [](proxy::HostNetwork*) { return false; };
    Check(ModeFor(unreadable, L"198.51.100.7:8080") == M::kUnreachable && ModeFor(unreadable, L"127.0.0.1:8080") == M::kFixed &&
              ModeFor(unreadable, L"proxy.example:8080") == M::kFixed,
          "without the PC's addresses an address literal is not judged; loopback and names are");
    // Hardening first: a refused value is still kInvalid.
    Check(ModeFor(none, L"10.0.0.1:8080\\") == M::kInvalid, "an unusable value is still refused as before");
  }

  // A proxy's name is judged by the addresses it resolves to: every one of
  // them must be reachable. When resolving fails, by the name alone.
  {
    using M = proxy::Mode;
    const std::map<std::wstring, std::vector<proxy::Address>> names{
        {L"proxy.corp.example", {A4(10, 0, 0, 5)}},
        {L"proxy.lan", {A4(192, 168, 1, 5)}},
        {L"proxy.internal", {A6({0xfd, 0x00}, 5)}},
        {L"desktop-pc.lan", {A4(192, 168, 1, 20)}},
        {L"pc6.example", {A6({0x20, 0x01, 0x0d, 0xb8, 0, 1}, 0x20)}},
        {L"mixed.example", {A4(198, 51, 100, 7), A4(10, 0, 0, 5)}},
        {L"pc-and-lan.example", {A4(192, 168, 1, 20), A4(192, 168, 1, 5)}},
        {L"public.example", {A4(198, 51, 100, 7), A6({0x20, 0x01, 0x0d, 0xb8}, 7)}},
        {L"proxy", {A4(198, 51, 100, 9)}},
        {L"mapped.example", {A6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 10, 0, 0, 0}, 5)}},
        {L"onlink.example", {A4(203, 0, 113, 9)}},
        {L"loop.example", {A4(127, 0, 0, 1)}},
        {L"loop6.example", {A6({}, 1)}},
        {L"empty.example", {}},
        {L"zero6.example", {A6({}, 0)}},
    };
    auto lookups = std::make_shared<std::map<std::wstring, int>>();
    const auto none = Resolving(false, false, names, lookups), lan = Resolving(true, false, names, lookups),
               host = Resolving(false, true, names, lookups);
    Check(ModeFor(none, L"proxy.corp.example:8080") == M::kUnreachable && ModeFor(lan, L"proxy.corp.example:8080") == M::kFixed &&
              ModeFor(host, L"proxy.corp.example:8080") == M::kUnreachable,
          "a name at a LAN address needs the LAN grant");
    for (const auto* server : {L"proxy.lan:3128", L"proxy.internal:3128", L"mapped.example:3128", L"onlink.example:3128"})
      Check(ModeFor(none, server) == M::kUnreachable && ModeFor(lan, server) == M::kFixed,
            "names at private, IPv4-mapped private and on-link addresses need the LAN grant");
    for (const auto* server : {L"desktop-pc.lan:8080", L"pc6.example:8080"})
      Check(ModeFor(none, server) == M::kUnreachable && ModeFor(lan, server) == M::kUnreachable &&
                ModeFor(host, server) == M::kFixed,
            "a name at the PC's own address needs the PC-localhost grant");
    Check(ModeFor(none, L"mixed.example:8080") == M::kUnreachable && ModeFor(lan, L"mixed.example:8080") == M::kFixed,
          "a name at public and private addresses needs the grant for every one");
    Check(ModeFor(lan, L"pc-and-lan.example:8080") == M::kUnreachable &&
              ModeFor(host, L"pc-and-lan.example:8080") == M::kUnreachable &&
              ModeFor(Isolated(true, true), L"pc-and-lan.example:8080") == M::kFixed,
          "a name at the PC's and a LAN address needs both grants");
    Check(ModeFor(none, L"public.example:8080") == M::kFixed, "a name at public addresses: INTERNET suffices");
    Check(ModeFor(none, L"proxy:8080") == M::kFixed, "a single-label name at a public address: INTERNET suffices");
    Check(ModeFor(none, L"loop.example:8080") == M::kUnreachable && ModeFor(none, L"loop6.example:8080") == M::kUnreachable &&
              ModeFor(host, L"loop.example:8080") == M::kFixed,
          "a name at loopback is other loopback: the PC-localhost grant");
    Check(ModeFor(none, L"127.0.0.1:8080;loop.example:8080") == M::kFixed &&
              ModeFor(none, L"127.0.0.1:8081;loop.example:8080") == M::kUnreachable,
          "a name at an admitted loopback endpoint (same address and port) is the local proxy");
    Check(ModeFor(none, L"zero6.example:8080") == M::kUnreachable && ModeFor(lan, L"zero6.example:8080") == M::kUnreachable,
          "a name at :: is not judged");
    Check(ModeFor(none, L"", L"http://proxy.corp.example/proxy.pac") == M::kUnreachable &&
              ModeFor(lan, L"", L"http://proxy.corp.example/proxy.pac") == M::kPac &&
              ModeFor(none, L"", L"https://public.example/proxy.pac") == M::kPac,
          "the PAC script's host is resolved the same way");
    // Resolving fails (or gives nothing): the name alone, as without a resolver.
    Check(ModeFor(none, L"failing.example:8080") == M::kFixed && ModeFor(none, L"empty.example:8080") == M::kFixed &&
              ModeFor(none, L"wpad:80") == M::kUnreachable && ModeFor(none, L"printer.local:80") == M::kUnreachable &&
              ModeFor(lan, L"wpad:80") == M::kFixed,
          "a name that does not resolve is judged by the name");
    // Once per name; never for literals, localhost, *.localhost, the PC's own
    // names or a host that is not judged.
    lookups->clear();
    std::wstring arguments;
    proxy::ChromiumArguments(proxy::Settings{false, L"", L"http=public.example:80;https=public.example:443;socks=proxy:1080", L""},
                             none, &arguments);
    Check((*lookups)[L"public.example"] == 1 && (*lookups)[L"proxy"] == 1 && Lookups(lookups) == 2,
          "each name is resolved once");
    lookups->clear();
    ModeFor(host, L"127.0.0.1:1;localhost:2;198.51.100.7:3;[2001:db8::7]:4;x.localhost:5;desktop-pc:6;"
                  L"DESKTOP-PC.corp.example.:7;desktop-pc.local:8;[::ffff:192.168.1.5]:9");
    ModeFor(none, L"127.1:8080");
    ModeFor(none, L"pr%6fxy.example:8080");
    Check(Lookups(lookups) == 0, "literals, localhost, the PC's names and unjudged hosts are not resolved");
    // Only when the answer can matter.
    lookups->clear();
    auto all = Resolving(true, true, names, lookups);
    auto offline = Resolving(true, false, names, lookups);
    offline.internet = false;
    auto unisolated = Resolving(false, false, names, lookups);
    unisolated.unrestricted = true;
    Check(ModeFor(all, L"proxy.corp.example:8080") == M::kFixed && ModeFor(offline, L"public.example:8080") == M::kUnreachable &&
              ModeFor(unisolated, L"proxy.corp.example:8080") == M::kFixed && Lookups(lookups) == 0,
          "no lookup with both grants, without INTERNET or unisolated");
    // Resolved addresses need the PC's address table; unreadable, they are not judged.
    auto unreadable = Resolving(true, false, names, lookups);
    unreadable.host_network = [](proxy::HostNetwork*) { return false; };
    Check(ModeFor(unreadable, L"proxy.corp.example:8080") == M::kUnreachable &&
              ModeFor(unreadable, L"loop.example:8080") == M::kUnreachable,
          "without the PC's addresses a resolved address is not judged");
  }

  // One budget for all the lookups of a judgment.
  {
    uint64_t clock = 1000;
    std::vector<uint32_t> timeouts;
    auto resolve = proxy::WithinBudget(
        1500, [&clock] { return clock; },
        [&timeouts, &clock](std::wstring_view, uint32_t timeout_ms, std::vector<proxy::Address>* out) {
          timeouts.push_back(timeout_ms);
          clock += 600;  // each lookup takes 600 ms
          out->push_back(A4(10, 0, 0, 5));
          return true;
        });
    std::vector<proxy::Address> out;
    const bool first = resolve(L"a.example", &out), second = resolve(L"b.example", &out),
               third = resolve(L"c.example", &out), fourth = resolve(L"d.example", &out);
    Check(first && second && third && !fourth && timeouts == std::vector<uint32_t>{1500, 900, 300},
          "each lookup gets what remains of the budget; once spent, none is made");
    uint64_t still = 5;
    int calls = 0;
    auto spent = proxy::WithinBudget(0, [&still] { return still; },
                                     [&calls](std::wstring_view, uint32_t, std::vector<proxy::Address>*) {
                                       ++calls;
                                       return true;
                                     });
    Check(!spent(L"a.example", &out) && calls == 0, "a zero budget makes no lookup");
    // A timed-out lookup (false) leaves the name to the heuristic.
    auto reach = Isolated(false, false);
    reach.resolve = proxy::WithinBudget(1500, [&clock] { return clock; },
                                        [&clock](std::wstring_view, uint32_t timeout_ms, std::vector<proxy::Address>*) {
                                          clock += timeout_ms;
                                          return false;
                                        });
    Check(ModeFor(reach, L"proxy.corp.example:80;proxy.lan:81") == proxy::Mode::kFixed &&
              ModeFor(reach, L"wpad:80") == proxy::Mode::kUnreachable,
          "a timed-out lookup leaves the name to the name heuristic");
  }

  // The WebView host's resolver: Windows' own, bounded.
  {
    std::vector<proxy::Address> out;
    ULONGLONG start = GetTickCount64();
    const bool local = proxy::ResolveWithin(L"localhost", 5000, &out);
    bool loopback = !out.empty();
    for (const auto& address : out)
      loopback = loopback && ((address.family == 4 && address.bytes[0] == 127) ||
                              (address.family == 6 && address.bytes == A6({}, 1).bytes));
    std::printf("localhost: %zu addresses in %llu ms\n", out.size(), GetTickCount64() - start);
    Check(local && loopback, "Windows' resolver gives localhost's loopback addresses");
    start = GetTickCount64();
    Check(!proxy::ResolveWithin(L"localhost", 0, &out) && out.empty() && GetTickCount64() - start < 100,
          "no time, no lookup");
    start = GetTickCount64();
    const bool invalid = proxy::ResolveWithin(L"gesher-proxy-check.invalid", 1500, &out);
    const ULONGLONG took = GetTickCount64() - start;
    std::printf(".invalid: %s in %llu ms\n", invalid ? "resolved" : "not resolved", took);
    Check(!invalid && out.empty() && took < 1500 + 500, "a name that does not resolve fails within its time");
    Check(!proxy::ResolveWithin(std::wstring_view(L"a\0b", 3), 1000, &out), "a name with NUL is refused");
  }

  // The fixed private ranges: one table for this judgment and
  // NativeNetworkPolicy's Snapshot, with the documented contents.
  {
    const std::pair<const wchar_t*, uint8_t> documented[] = {
        {L"0.0.0.0", 8}, {L"10.0.0.0", 8}, {L"100.64.0.0", 10}, {L"169.254.0.0", 16}, {L"172.16.0.0", 12},
        {L"192.168.0.0", 16}, {L"224.0.0.0", 3}, {L"fc00::", 7}, {L"fe80::", 10}, {L"ff00::", 8}};
    bool same = std::size(documented) == proxy::kFixedPrivateRanges.size();
    for (size_t i = 0; same && i < std::size(documented); ++i) {
      proxy::Address address;
      std::array<uint8_t, 4> v4{};
      if (proxy::detail::ParseIpv4(documented[i].first, &v4)) {
        address.family = 4;
        for (size_t j = 0; j < 4; ++j) address.bytes[j] = v4[j];
      } else if (proxy::detail::ParseIpv6(documented[i].first, &address.bytes)) {
        address.family = 6;
      }
      const auto& range = proxy::kFixedPrivateRanges[i];
      same = range.address.family == address.family && range.address.bytes == address.bytes &&
             range.bits == documented[i].second;
    }
    Check(same, "the fixed private ranges are the documented ones");
    // The former bit tests, against the table.
    const auto former = [](const proxy::Address& address) {
      const auto& b = address.bytes;
      if (address.family == 4)
        return b[0] == 0 || b[0] == 10 || (b[0] == 100 && (b[1] & 0xc0) == 64) || (b[0] == 169 && b[1] == 254) ||
               (b[0] == 172 && (b[1] & 0xf0) == 16) || (b[0] == 192 && b[1] == 168) || (b[0] & 0xe0) == 224;
      return (b[0] & 0xfe) == 0xfc || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) || b[0] == 0xff;
    };
    unsigned differ = 0;
    for (unsigned first = 0; first < 256; ++first)
      for (unsigned second = 0; second < 256; ++second) {
        const proxy::Address v4{4, {static_cast<uint8_t>(first), static_cast<uint8_t>(second), 1, 2}};
        const proxy::Address v6{6, {static_cast<uint8_t>(first), static_cast<uint8_t>(second), 1, 2}};
        differ += former(v4) != proxy::detail::FixedPrivate(v4);
        differ += former(v6) != proxy::detail::FixedPrivate(v6);
      }
    Check(!differ, "the table classifies every address as the former bit tests did");
    Check(!proxy::detail::FixedPrivate(A4(100, 63, 255, 255)) && proxy::detail::FixedPrivate(A4(100, 127, 255, 255)) &&
              !proxy::detail::FixedPrivate(A4(100, 128, 0, 0)) && !proxy::detail::FixedPrivate(A4(172, 32, 0, 0)) &&
              !proxy::detail::FixedPrivate(A4(223, 255, 255, 255)) && proxy::detail::FixedPrivate(A4(255, 255, 255, 255)) &&
              !proxy::detail::FixedPrivate(A6({0xfe, 0xc0}, 1)) && !proxy::detail::FixedPrivate(A6({0x20, 0x01}, 1)),
          "the ranges' edges");
  }

  // The publication: subscribers hear only changes, while alive.
  {
    gesher::usb_storage::LocalProxyEndpoints published;
    int calls = 0;
    auto owner = std::make_shared<int>(0);
    published.Subscribe(owner, [&calls] { ++calls; });
    published.Publish({});
    Check(calls == 0, "no change, no notification");
    published.Publish({V4(127, 0, 0, 1, 10001)});
    Check(calls == 1 && published.Current() == std::vector{V4(127, 0, 0, 1, 10001)}, "a change notifies");
    published.Publish({V4(127, 0, 0, 1, 10001)});
    Check(calls == 1, "the same endpoints again do not notify");
    owner.reset();
    published.Publish({});
    Check(calls == 1 && published.Current().empty(), "a released subscriber is not called; removal published");
  }

  std::printf(failures ? "FAILED: %d\n" : "PASS: desktop proxy settings\n", failures);
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
