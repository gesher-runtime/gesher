// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// The desktop proxy settings as the protected runtime uses them
// (compat/net/desktop_proxy_settings.h): Chromium's switches for a protected
// app's WebView2 (only for a proxy the app's network rules let it reach), and
// the loopback endpoints its WFP policy admits. Pure
// functions; the WFP rules themselves are native_network_policy_test's. The
// switches are checked with Windows' own command-line parser
// (CommandLineToArgvW, which Chromium's command line uses).
#include <windows.h>
#include <shellapi.h>
#include "../../compat/net/desktop_proxy_settings.h"
#include "../../compat/usb_storage/local_proxy_endpoints.h"
#include <cstdio>
#include <cstdlib>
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
    unsigned wrong = 0, valid = 0;
    for (int i = 0; i < 20000; ++i) {
      proxy::Settings settings{next() % 2 == 0, next() % 3 ? L"" : random_value(), random_value(), random_value()};
      if (!ExactSwitches(settings)) ++wrong;
      std::wstring arguments;
      if (proxy::ChromiumArguments(settings, &arguments) != proxy::Mode::kInvalid) ++valid;
    }
    std::printf("generated settings: %u usable as switches\n", valid);
    Check(!wrong && valid > 100, "generated settings: no switch but the intended ones");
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
