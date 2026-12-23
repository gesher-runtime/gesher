// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
// The desktop proxy settings as the protected runtime uses them
// (compat/net/desktop_proxy_settings.h): Chromium's switches for a protected
// app's WebView2, and the loopback endpoints its WFP policy admits. Pure
// functions; the WFP rules themselves are native_network_policy_test's.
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
std::wstring Arguments(bool auto_detect, const wchar_t* pac, const wchar_t* server, const wchar_t* bypass,
                       proxy::Mode* mode) {
  proxy::Settings settings{auto_detect, pac, server, bypass};
  std::wstring out;
  *mode = proxy::ChromiumArguments(settings, &out);
  return out;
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
