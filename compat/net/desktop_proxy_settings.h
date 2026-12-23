// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
//
// The desktop user's Windows proxy settings (WinHTTP's view of Internet
// Options) as used by the protected runtime (docs/webview.md, docs/sandbox.md):
//
// - ChromiumArguments: Chromium's proxy switches for a protected app's
//   WebView2, which otherwise reads the private runtime account's settings.
// - LocalEndpoints: the loopback endpoints those settings name (a proxy
//   server on this PC, or the PAC script's own address), the only PC-localhost
//   destinations the authority admits for an app without the PC-localhost grant.
//
// Pure functions without Winsock, shared by the authority and the WebView host.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gesher::net::desktop_proxy {

// WINHTTP_CURRENT_USER_IE_PROXY_CONFIG's fields, as published in
// proxy.properties (autoDetect, autoConfigUrl, proxy, bypass).
struct Settings {
  bool auto_detect = false;
  std::wstring pac_url, proxy, bypass;
};

// What ChromiumArguments chose, for the log (values are not logged).
enum class Mode { kInvalid, kPac, kFixed, kAutoDetect, kDirect };

inline const char* ModeName(Mode mode) {
  switch (mode) {
    case Mode::kPac: return "PAC script";
    case Mode::kFixed: return "proxy server";
    case Mode::kAutoDetect: return "automatic detection";
    case Mode::kDirect: return "no proxy";
    case Mode::kInvalid: break;
  }
  return "not usable as switches (the runtime account's settings apply)";
}

namespace detail {
// Whether value can be one double-quoted command-line argument that Windows'
// parser (CommandLineToArgvW, which Chromium uses) gives back unchanged and
// whole. A quote would end it; a backslash before the closing quote (or a
// quote) escapes it, so "127.0.0.1:8080\" would run on into the next switch
// and let the following value add switches of its own. The settings are the
// desktop user's (HKCU, writable by any program of that user), so neither is
// accepted, nor control characters. A space is safe inside the quotes (WinHTTP
// lists and bypass lists may hold some, and Chromium's own Windows reader gets
// the same string); Trim drops spaces and tabs at the ends, and control
// characters, tabs included, are refused inside.
inline bool Quotable(std::wstring_view value) {
  if (value.size() > 8192) return false;
  for (wchar_t c : value)
    if (c < 0x20 || c == 0x7f || c == L'"' || c == L'\\') return false;
  return true;
}
inline std::wstring Trim(std::wstring_view value) {
  size_t begin = 0, end = value.size();
  while (begin < end && (value[begin] == L' ' || value[begin] == L'\t')) ++begin;
  while (end > begin && (value[end - 1] == L' ' || value[end - 1] == L'\t')) --end;
  return std::wstring(value.substr(begin, end - begin));
}
inline wchar_t Lower(wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c; }
inline std::wstring LowerText(std::wstring_view value) {
  std::wstring out(value);
  for (auto& c : out) c = Lower(c);
  return out;
}
}  // namespace detail

// Chromium's switches for the same effective settings. Windows' own order
// (automatic detection, then the script, then the server, each falling back to
// the next) cannot be expressed with Chromium's switches, which select one
// mode. The PAC script comes first and a configured server before automatic
// detection, as Gesher's Android proxy does (WindowsProxy.java); a server or
// script on a network without WPAD is then used exactly as on the desktop.
// The values are WinHTTP's strings, which Chromium's switches parse with the
// same parsers as Chromium's own Windows settings reader. A value that cannot
// be one quoted argument (detail::Quotable: a quote, a backslash or a control
// character) returns kInvalid and no switches, so no value can add a switch.
inline Mode ChromiumArguments(const Settings& settings, std::wstring* arguments) {
  arguments->clear();
  const auto pac = detail::Trim(settings.pac_url);
  const auto proxy = detail::Trim(settings.proxy);
  const auto bypass = detail::Trim(settings.bypass);
  if (!detail::Quotable(pac) || !detail::Quotable(proxy) || !detail::Quotable(bypass)) return Mode::kInvalid;
  if (!pac.empty()) {
    *arguments = L"--proxy-pac-url=\"" + pac + L"\"";
    return Mode::kPac;
  }
  if (!proxy.empty()) {
    *arguments = L"--proxy-server=\"" + proxy + L"\"";
    if (!bypass.empty()) *arguments += L" --proxy-bypass-list=\"" + bypass + L"\"";
    return Mode::kFixed;
  }
  if (settings.auto_detect) {
    *arguments = L"--proxy-auto-detect";
    return Mode::kAutoDetect;
  }
  *arguments = L"--no-proxy-server";
  return Mode::kDirect;
}

struct LocalEndpoint {
  uint32_t family = 0;                 // 4 or 6
  std::array<uint8_t, 16> address{};   // network byte order; IPv4 in the first 4
  uint16_t port = 0;                   // host byte order
  bool operator==(const LocalEndpoint&) const = default;
};

// The most endpoints the authority admits; more are ignored (never widened).
inline constexpr size_t kMaxLocalEndpoints = 16;

namespace detail {
// Strict dotted-quad IPv4 (four decimal parts, 0-255, no leading zeros).
inline bool ParseIpv4(std::wstring_view text, std::array<uint8_t, 4>* out) {
  size_t part = 0, at = 0;
  while (part < 4) {
    size_t end = at;
    unsigned value = 0;
    while (end < text.size() && text[end] >= L'0' && text[end] <= L'9' && end - at < 3) {
      value = value * 10 + static_cast<unsigned>(text[end] - L'0');
      ++end;
    }
    if (end == at || value > 255 || (end - at > 1 && text[at] == L'0')) return false;
    (*out)[part++] = static_cast<uint8_t>(value);
    if (part < 4) {
      if (end >= text.size() || text[end] != L'.') return false;
      at = end + 1;
    } else if (end != text.size()) return false;
  }
  return true;
}
inline int HexDigit(wchar_t c) {
  if (c >= L'0' && c <= L'9') return c - L'0';
  if (c >= L'a' && c <= L'f') return c - L'a' + 10;
  if (c >= L'A' && c <= L'F') return c - L'A' + 10;
  return -1;
}
// RFC 4291 text form, with "::" and a trailing dotted IPv4; no zone.
inline bool ParseIpv6(std::wstring_view text, std::array<uint8_t, 16>* out) {
  if (text.empty() || text.size() > 45) return false;
  std::array<uint16_t, 8> head{}, tail{};
  size_t heads = 0, tails = 0;
  bool compressed = false;
  size_t at = 0;
  if (text.substr(0, 2) == L"::") { compressed = true; at = 2; }
  else if (text[0] == L':') return false;
  while (at < text.size()) {
    auto& groups = compressed ? tail : head;
    auto& count = compressed ? tails : heads;
    if (heads + tails >= 8) return false;
    const size_t colon = text.find(L':', at);
    const auto group = text.substr(at, colon == std::wstring_view::npos ? std::wstring_view::npos : colon - at);
    if (group.find(L'.') != std::wstring_view::npos) {
      std::array<uint8_t, 4> v4{};
      if (colon != std::wstring_view::npos || heads + tails > 6 || !ParseIpv4(group, &v4)) return false;
      groups[count++] = static_cast<uint16_t>(v4[0] << 8 | v4[1]);
      groups[count++] = static_cast<uint16_t>(v4[2] << 8 | v4[3]);
      at = text.size();
      break;
    }
    if (group.empty() || group.size() > 4) return false;
    unsigned value = 0;
    for (wchar_t c : group) {
      const int digit = HexDigit(c);
      if (digit < 0) return false;
      value = value * 16 + static_cast<unsigned>(digit);
    }
    groups[count++] = static_cast<uint16_t>(value);
    if (colon == std::wstring_view::npos) { at = text.size(); break; }
    at = colon + 1;
    if (at < text.size() && text[at] == L':') {
      if (compressed) return false;
      compressed = true;
      ++at;
    } else if (at == text.size()) return false;  // a trailing single ':'
  }
  if (compressed ? heads + tails > 7 : heads != 8) return false;
  std::array<uint16_t, 8> words{};
  for (size_t i = 0; i < heads; ++i) words[i] = head[i];
  for (size_t i = 0; i < tails; ++i) words[8 - tails + i] = tail[i];
  for (size_t i = 0; i < 8; ++i) {
    (*out)[2 * i] = static_cast<uint8_t>(words[i] >> 8);
    (*out)[2 * i + 1] = static_cast<uint8_t>(words[i] & 0xff);
  }
  return true;
}
inline void Add(std::vector<LocalEndpoint>* out, const LocalEndpoint& endpoint) {
  for (const auto& known : *out)
    if (known == endpoint) return;
  if (out->size() < kMaxLocalEndpoints) out->push_back(endpoint);
}
// The loopback addresses a host names: "localhost" (both families),
// 127.0.0.0/8, ::1 and IPv4-mapped 127.0.0.0/8. Other names (the PC's own
// name or LAN address) are not loopback and are not admitted here.
inline bool LoopbackHost(std::wstring_view host, uint16_t port, std::vector<LocalEndpoint>* out) {
  std::wstring name = LowerText(host);
  if (name.size() >= 2 && name.front() == L'[' && name.back() == L']') name = name.substr(1, name.size() - 2);
  if (!name.empty() && name.back() == L'.') name.pop_back();
  if (name == L"localhost") {
    LocalEndpoint v4{4, {127, 0, 0, 1}, port}, v6{6, {}, port};
    v6.address[15] = 1;
    Add(out, v4);
    Add(out, v6);
    return true;
  }
  std::array<uint8_t, 4> v4{};
  if (ParseIpv4(name, &v4)) {
    if (v4[0] != 127) return false;
    LocalEndpoint endpoint{4, {}, port};
    for (size_t i = 0; i < 4; ++i) endpoint.address[i] = v4[i];
    Add(out, endpoint);
    return true;
  }
  std::array<uint8_t, 16> v6{};
  if (!ParseIpv6(name, &v6)) return false;
  static constexpr std::array<uint8_t, 16> kLoopback{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  bool mapped = v6[10] == 0xff && v6[11] == 0xff;
  for (size_t i = 0; i < 10; ++i) mapped = mapped && v6[i] == 0;
  if (mapped) {
    // Windows classifies mapped IPv4 traffic at its IPv4 layers.
    if (v6[12] != 127) return false;
    LocalEndpoint endpoint{4, {}, port};
    for (size_t i = 0; i < 4; ++i) endpoint.address[i] = v6[12 + i];
    Add(out, endpoint);
    return true;
  }
  if (v6 != kLoopback) return false;
  Add(out, LocalEndpoint{6, v6, port});
  return true;
}
// "[scheme://]host[:port][/...]", with scheme's default port.
inline bool Authority(std::wstring_view text, uint16_t default_port, std::wstring* host, uint16_t* port) {
  const auto end = text.find_first_of(L"/?#");
  if (end != std::wstring_view::npos) text = text.substr(0, end);
  if (text.find(L'@') != std::wstring_view::npos || text.empty()) return false;
  std::wstring_view port_text;
  if (text.front() == L'[') {
    const auto close = text.find(L']');
    if (close == std::wstring_view::npos) return false;
    *host = std::wstring(text.substr(0, close + 1));
    const auto rest = text.substr(close + 1);
    if (!rest.empty()) {
      if (rest.front() != L':') return false;
      port_text = rest.substr(1);
    }
  } else {
    const auto colon = text.rfind(L':');
    if (colon != std::wstring_view::npos && text.find(L':') != colon) return false;  // bare IPv6
    *host = std::wstring(text.substr(0, colon));
    if (colon != std::wstring_view::npos) port_text = text.substr(colon + 1);
  }
  if (host->empty()) return false;
  if (port_text.empty()) { *port = default_port; return default_port != 0; }
  if (port_text.size() > 5) return false;
  unsigned value = 0;
  for (wchar_t c : port_text) {
    if (c < L'0' || c > L'9') return false;
    value = value * 10 + static_cast<unsigned>(c - L'0');
  }
  if (!value || value > 65535) return false;
  *port = static_cast<uint16_t>(value);
  return true;
}
inline uint16_t DefaultPort(std::wstring_view scheme) {
  if (scheme.substr(0, 5) == L"socks") return 1080;
  if (scheme == L"https") return 443;
  if (scheme == L"http" || scheme.empty()) return 80;
  return 0;  // quic, direct and anything else: no endpoint
}
}  // namespace detail

// The loopback endpoints of WinHTTP's proxy list ("host:port",
// "http=host:port;https=host:port", "socks=host:port", with optional
// "scheme://"; ';', ',' and whitespace separate entries) and of the PAC
// script's own URL. A PAC script's answers and WPAD are not known in advance:
// they are not included (docs/webview.md).
inline std::vector<LocalEndpoint> LocalEndpoints(const Settings& settings) {
  std::vector<LocalEndpoint> endpoints;
  const std::wstring_view list(settings.proxy);
  size_t at = 0;
  while (at < list.size()) {
    const auto end = list.find_first_of(L"; \t,\r\n", at);
    const auto entry = detail::LowerText(list.substr(at, end == std::wstring_view::npos ? std::wstring_view::npos : end - at));
    at = end == std::wstring_view::npos ? list.size() : end + 1;
    if (entry.empty()) continue;
    std::wstring_view value(entry), key;
    const auto equal = value.find(L'=');
    if (equal != std::wstring_view::npos) { key = value.substr(0, equal); value = value.substr(equal + 1); }
    std::wstring_view scheme = key;
    const auto separator = value.find(L"://");
    if (separator != std::wstring_view::npos) { scheme = value.substr(0, separator); value = value.substr(separator + 3); }
    else if (key == L"https" || key == L"ftp") scheme = L"http";  // "https=host" is an HTTP proxy for https URLs
    const uint16_t default_port = detail::DefaultPort(scheme);
    std::wstring host;
    uint16_t port = 0;
    if (default_port && detail::Authority(value, default_port, &host, &port))
      detail::LoopbackHost(host, port, &endpoints);
  }
  const auto pac = detail::LowerText(detail::Trim(settings.pac_url));
  const auto separator = pac.find(L"://");
  if (separator != std::wstring::npos) {
    const std::wstring_view scheme(pac.data(), separator);
    std::wstring host;
    uint16_t port = 0;
    if ((scheme == L"http" || scheme == L"https") &&
        detail::Authority(std::wstring_view(pac).substr(separator + 3), detail::DefaultPort(scheme), &host, &port))
      detail::LoopbackHost(host, port, &endpoints);
  }
  return endpoints;
}

}  // namespace gesher::net::desktop_proxy
