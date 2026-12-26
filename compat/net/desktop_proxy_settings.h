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
// - ChromiumArguments with a Reach: the same switches, or none when the proxy
//   or PAC script they name is one the app's network rules do not let it reach
//   (a LAN proxy without the LAN grant, the PC's own name without the
//   PC-localhost grant), so that its WebView uses the runtime account's own
//   settings as before. A proxy's name is judged by the addresses the system
//   resolver gives for it (Reach::resolve), or by the name when that fails.
//
// Pure functions without Winsock, shared by the authority and the WebView host
// (the resolver and the PC's address table are given as functions;
// system_resolver.h is the WebView host's resolver).
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gesher::net::desktop_proxy {

// WINHTTP_CURRENT_USER_IE_PROXY_CONFIG's fields, as published in
// proxy.properties (autoDetect, autoConfigUrl, proxy, bypass).
struct Settings {
  bool auto_detect = false;
  std::wstring pac_url, proxy, bypass;
};

// What ChromiumArguments chose, for the log (values are not logged).
enum class Mode { kInvalid, kPac, kFixed, kAutoDetect, kDirect, kUnreachable };

inline const char* ModeName(Mode mode) {
  switch (mode) {
    case Mode::kPac: return "PAC script";
    case Mode::kFixed: return "proxy server";
    case Mode::kAutoDetect: return "automatic detection";
    case Mode::kDirect: return "no proxy";
    case Mode::kUnreachable:
      return "a proxy or PAC script this app's network access does not reach "
             "(no switches: the runtime account's settings apply, as before)";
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

namespace detail {
// Each entry of WinHTTP's proxy list ("host:port",
// "http=host:port;https=host:port", "socks=host:port", with optional
// "scheme://"; ';', ',' and whitespace separate entries), lower-cased, as the
// proxy's scheme and the rest ("host[:port][/...]").
template <typename Entry>
void ForEachProxy(std::wstring_view list, Entry&& entry_fn) {
  size_t at = 0;
  while (at < list.size()) {
    const auto end = list.find_first_of(L"; \t,\r\n", at);
    const auto entry = LowerText(list.substr(at, end == std::wstring_view::npos ? std::wstring_view::npos : end - at));
    at = end == std::wstring_view::npos ? list.size() : end + 1;
    if (entry.empty()) continue;
    std::wstring_view value(entry), key;
    const auto equal = value.find(L'=');
    if (equal != std::wstring_view::npos) { key = value.substr(0, equal); value = value.substr(equal + 1); }
    std::wstring_view scheme = key;
    const auto separator = value.find(L"://");
    if (separator != std::wstring_view::npos) { scheme = value.substr(0, separator); value = value.substr(separator + 3); }
    else if (key == L"https" || key == L"ftp") scheme = L"http";  // "https=host" is an HTTP proxy for https URLs
    entry_fn(scheme, value);
  }
}
}  // namespace detail

// The loopback endpoints of WinHTTP's proxy list (detail::ForEachProxy) and
// of the PAC script's own URL. A PAC script's answers and WPAD are not known
// in advance: they are not included (docs/webview.md).
inline std::vector<LocalEndpoint> LocalEndpoints(const Settings& settings) {
  std::vector<LocalEndpoint> endpoints;
  detail::ForEachProxy(settings.proxy, [&endpoints](std::wstring_view scheme, std::wstring_view value) {
    const uint16_t default_port = detail::DefaultPort(scheme);
    std::wstring host;
    uint16_t port = 0;
    if (default_port && detail::Authority(value, default_port, &host, &port))
      detail::LoopbackHost(host, port, &endpoints);
  });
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

// What an isolated (AppContainer) app's WebView can reach, mirroring
// NativeNetworkPolicy's WFP rules (docs/sandbox.md): with INTERNET, public
// destinations and the loopback endpoints LocalEndpoints admits; the LAN (the
// private ranges and on-link subnets) only with the LAN grant; loopback and
// the PC's own addresses only with the PC-localhost grant; nothing without
// INTERNET.
struct Address {
  uint32_t family = 0;                 // 4 or 6
  std::array<uint8_t, 16> bytes{};     // network byte order; IPv4 in the first 4
};
struct Prefix {
  Address address;
  uint8_t bits = 0;
};
// The ranges NativeNetworkPolicy always treats as private, whatever the routes
// say (its Snapshot adds exactly these): one table for both, so the WebView's
// judgment and the WFP rules cannot drift apart.
inline constexpr std::array<Prefix, 10> kFixedPrivateRanges{{
    {{4, {0, 0, 0, 0}}, 8},          // 0.0.0.0/8
    {{4, {10, 0, 0, 0}}, 8},         // 10.0.0.0/8
    {{4, {100, 64, 0, 0}}, 10},      // 100.64.0.0/10
    {{4, {169, 254, 0, 0}}, 16},     // 169.254.0.0/16
    {{4, {172, 16, 0, 0}}, 12},      // 172.16.0.0/12
    {{4, {192, 168, 0, 0}}, 16},     // 192.168.0.0/16
    {{4, {224, 0, 0, 0}}, 3},        // 224.0.0.0/3
    {{6, {0xfc, 0x00}}, 7},          // fc00::/7
    {{6, {0xfe, 0x80}}, 10},         // fe80::/10
    {{6, {0xff, 0x00}}, 8},          // ff00::/8
}};
// The PC's own unicast addresses and its on-link route prefixes (no next hop,
// a nonzero length), as NativeNetworkPolicy reads them.
struct HostNetwork {
  std::vector<Address> addresses;
  std::vector<Prefix> on_link;
};
struct Reach {
  // Not in an AppContainer (an unisolated app): Gesher's rules do not apply.
  bool unrestricted = false;
  bool internet = false, private_network = false, host_loopback = false;
  // The PC's own names (NetBIOS, DNS host and fully qualified names).
  std::vector<std::wstring> host_names;
  // Reads HostNetwork; called at most once, only for an address (a literal,
  // or a name's resolved address). Absent, or false: such an address cannot
  // be judged and is reached only with every grant.
  std::function<bool(HostNetwork*)> host_network;
  // Resolves a DNS name to its addresses with the system resolver (both
  // families), as Chromium resolves a proxy's name when it connects, within a
  // bounded time (WithinBudget); false when it fails, times out or gives no
  // address. Called at most once per name, and only when the answer can matter
  // (INTERNET without both the LAN and PC-localhost grants); never for an
  // address literal, localhost, *.localhost or the PC's own names. Absent, or
  // false: the name is judged by the name alone.
  std::function<bool(std::wstring_view name, std::vector<Address>*)> resolve;
};

// A Reach::resolve that gives every lookup what remains of one budget of
// budget_ms, counted from the first lookup (now_ms is a monotonic clock in
// milliseconds); once the budget is spent, lookup is not called and the name
// is judged by the name alone. lookup waits at most timeout_ms.
inline std::function<bool(std::wstring_view, std::vector<Address>*)> WithinBudget(
    uint64_t budget_ms, std::function<uint64_t()> now_ms,
    std::function<bool(std::wstring_view, uint32_t timeout_ms, std::vector<Address>*)> lookup) {
  struct State {
    bool started = false;
    uint64_t deadline = 0;
  };
  auto state = std::make_shared<State>();
  return [state, budget_ms, now_ms = std::move(now_ms), lookup = std::move(lookup)](
             std::wstring_view name, std::vector<Address>* out) {
    const uint64_t now = now_ms();
    if (!state->started) {
      state->started = true;
      state->deadline = now + budget_ms;
    }
    if (now >= state->deadline) return false;
    const uint64_t left = state->deadline - now;
    return lookup(name, static_cast<uint32_t>(left > 0xffffffffu ? 0xffffffffu : left), out);
  };
}

// Where a proxy's host is, as the app's rules see it.
enum class Destination {
  kLocalProxy,  // loopback endpoints that LocalEndpoints admits (all of them)
  kLoopback,    // other loopback: needs the PC-localhost grant
  kHost,        // the PC's own address or name: needs the PC-localhost grant
  kPrivate,     // the LAN: needs the LAN grant
  kPublic,      // anything else: INTERNET suffices
  kUnknown,     // not judged: reached only with every grant
};

namespace detail {
inline bool InPrefix(const Address& address, const Address& prefix, uint8_t bits) {
  if (address.family != prefix.family || bits > (address.family == 4 ? 32 : 128)) return false;
  for (size_t i = 0; bits; ++i) {
    const uint8_t take = bits >= 8 ? 8 : bits;
    const uint8_t mask = static_cast<uint8_t>(0xff << (8 - take));
    if ((address.bytes[i] & mask) != (prefix.bytes[i] & mask)) return false;
    bits = static_cast<uint8_t>(bits - take);
  }
  return true;
}
// kFixedPrivateRanges.
inline bool FixedPrivate(const Address& address) {
  for (const auto& range : kFixedPrivateRanges)
    if (InPrefix(address, range.address, range.bits)) return true;
  return false;
}
inline bool EndsWith(std::wstring_view text, std::wstring_view suffix) {
  return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}
// The URL standard's "ends in a number": a host Chromium reads as an IPv4
// address (127.1, 0x7f.1, 2130706433), unless it is a strict dotted quad.
inline bool EndsInNumber(std::wstring_view name) {
  const auto dot = name.rfind(L'.');
  const auto last = dot == std::wstring_view::npos ? name : name.substr(dot + 1);
  if (last.empty()) return false;
  bool digits = true;
  for (wchar_t c : last) digits = digits && c >= L'0' && c <= L'9';
  if (digits) return true;
  if (last.size() < 2 || last[0] != L'0' || last[1] != L'x') return false;
  for (wchar_t c : last.substr(2))
    if (HexDigit(c) < 0) return false;
  return true;
}
inline std::wstring HostName(std::wstring_view name) {
  std::wstring out = LowerText(Trim(name));
  if (!out.empty() && out.back() == L'.') out.pop_back();
  return out;
}

// Classifies the hosts of one settings' proxies for one app.
class Classifier {
 public:
  Classifier(const Settings& settings, const Reach& reach) : admitted_(LocalEndpoints(settings)), reach_(reach) {}

  // resolvable, when given, is set to the host's name when the result is the name
  // heuristic's below (a name that resolving can judge better), else cleared.
  Destination Classify(std::wstring_view host, uint16_t port, std::wstring* resolvable = nullptr) {
    if (resolvable) resolvable->clear();
    std::vector<LocalEndpoint> loopback;
    if (LoopbackHost(host, port, &loopback)) {
      for (const auto& endpoint : loopback) {
        bool admitted = false;
        for (const auto& known : admitted_) admitted = admitted || known == endpoint;
        if (!admitted) return Destination::kLoopback;
      }
      return Destination::kLocalProxy;
    }
    std::wstring name = LowerText(host);
    const bool bracketed = name.size() >= 2 && name.front() == L'[' && name.back() == L']';
    if (bracketed) name = name.substr(1, name.size() - 2);
    else if (!name.empty() && name.back() == L'.') name.pop_back();
    if (name.empty()) return Destination::kUnknown;
    if (bracketed) {
      // A zone (fe80::1%12) names a link: the address is link-local anyway.
      const auto zone = name.find(L'%');
      std::array<uint8_t, 16> v6{};
      if (!ParseIpv6(std::wstring_view(name).substr(0, zone), &v6) || v6 == std::array<uint8_t, 16>{})
        return Destination::kUnknown;
      return ClassifyAddress(Unmapped(Address{6, v6}));
    }
    std::array<uint8_t, 4> v4{};
    if (ParseIpv4(name, &v4)) {
      Address address{4, {}};
      for (size_t i = 0; i < 4; ++i) address.bytes[i] = v4[i];
      return ClassifyAddress(address);
    }
    // A name. Chromium resolves it when it connects; HostReachable resolves
    // it the same way, and judges it by the name alone (below) when that
    // fails. Anything Chromium could read otherwise than as written
    // (non-ASCII, escapes, a numeric IPv4 form) is not judged.
    for (wchar_t c : name)
      if (!((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'_' || c == L'.'))
        return Destination::kUnknown;
    if (EndsInNumber(name)) return Destination::kUnknown;
    // Chromium answers *.localhost with loopback itself.
    if (EndsWith(name, L".localhost")) return Destination::kLoopback;
    for (const auto& own : reach_.host_names) {
      const auto pc = HostName(own);
      if (pc.empty()) continue;
      if (name == pc || name == pc + L".local") return Destination::kHost;
    }
    if (resolvable) *resolvable = name;
    // A single-label name (resolved through the DNS suffix, LLMNR or
    // NetBIOS), an mDNS name (.local) or a home network name (.home.arpa) is
    // on the LAN.
    if (name.find(L'.') == std::wstring::npos || EndsWith(name, L".local") || EndsWith(name, L".home.arpa"))
      return Destination::kPrivate;
    return Destination::kPublic;
  }

  bool Reachable(Destination destination) const {
    if (reach_.unrestricted) return true;
    if (!reach_.internet) return false;
    switch (destination) {
      case Destination::kLocalProxy:
      case Destination::kPublic: return true;
      case Destination::kLoopback:
      case Destination::kHost: return reach_.host_loopback;
      case Destination::kPrivate: return reach_.private_network;
      case Destination::kUnknown: break;
    }
    return reach_.private_network && reach_.host_loopback;
  }

  // Whether the app reaches host:port. A name is resolved (Reach::resolve)
  // when the answer can matter, and is reached only if every address it
  // resolves to is: Chromium may connect to any of them (both families, in
  // the order the resolver gives, falling back from one to the next), so a
  // switch is given only when no choice can be blocked. When resolving
  // fails, the name is judged by the name alone (Classify).
  bool HostReachable(std::wstring_view host, uint16_t port) {
    std::wstring name;
    const Destination destination = Classify(host, port, &name);
    const std::vector<Address>* addresses = name.empty() ? nullptr : Resolved(name);
    if (!addresses) return Reachable(destination);
    for (const auto& address : *addresses)
      if (!Reachable(ClassifyResolved(address, port))) return false;
    return true;
  }

  // The PAC script's own URL: only http and https are judged by their host.
  bool PacReachable(std::wstring_view pac_url) {
    const auto pac = LowerText(Trim(pac_url));
    const auto separator = pac.find(L"://");
    if (separator == std::wstring::npos) return Reachable(Destination::kUnknown);
    const std::wstring_view scheme(pac.data(), separator);
    std::wstring host;
    uint16_t port = 0;
    if ((scheme != L"http" && scheme != L"https") ||
        !Authority(std::wstring_view(pac).substr(separator + 3), DefaultPort(scheme), &host, &port))
      return Reachable(Destination::kUnknown);
    return HostReachable(host, port);
  }

  // Every proxy server of the list; direct:// entries name none.
  bool ServersReachable(std::wstring_view list) {
    bool reachable = true;
    ForEachProxy(list, [this, &reachable](std::wstring_view scheme, std::wstring_view value) {
      if (!reachable || scheme == L"direct") return;
      std::wstring host;
      uint16_t port = 0;
      reachable = Authority(value, DefaultPort(scheme), &host, &port) ? HostReachable(host, port)
                                                                      : Reachable(Destination::kUnknown);
    });
    return reachable;
  }

 private:
  // Windows classifies IPv4-mapped IPv6 traffic at its IPv4 layers.
  static Address Unmapped(const Address& address) {
    if (address.family != 6) return address;
    const auto& v6 = address.bytes;
    bool mapped = v6[10] == 0xff && v6[11] == 0xff;
    for (size_t i = 0; i < 10; ++i) mapped = mapped && v6[i] == 0;
    if (!mapped) return address;
    Address v4{4, {}};
    for (size_t i = 0; i < 4; ++i) v4.bytes[i] = v6[12 + i];
    return v4;
  }

  // Whether resolving a name can change the answer: not when the app reaches
  // nothing (no INTERNET) or everything (both grants), or is not isolated.
  bool Resolving() const {
    return reach_.resolve && !reach_.unrestricted && reach_.internet &&
           !(reach_.private_network && reach_.host_loopback);
  }

  // The name's addresses, resolved once per name; null when not resolved.
  const std::vector<Address>* Resolved(const std::wstring& name) {
    if (!Resolving()) return nullptr;
    for (const auto& [known, addresses] : resolved_)
      if (known == name) return addresses.empty() ? nullptr : &addresses;
    std::vector<Address> addresses;
    if (!reach_.resolve(name, &addresses)) addresses.clear();
    resolved_.emplace_back(name, std::move(addresses));
    return resolved_.back().second.empty() ? nullptr : &resolved_.back().second;
  }

  // An address a name resolved to: loopback as a literal would be (the
  // admitted endpoints at this port, else other loopback), anything else as
  // ClassifyAddress judges it.
  Destination ClassifyResolved(const Address& resolved, uint16_t port) {
    const Address address = Unmapped(resolved);
    static constexpr std::array<uint8_t, 16> kZero{}, kLoopback6{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    if (address.family != 4 && address.family != 6) return Destination::kUnknown;
    if (address.family == 6 && address.bytes == kZero) return Destination::kUnknown;
    if ((address.family == 4 && address.bytes[0] == 127) || (address.family == 6 && address.bytes == kLoopback6)) {
      LocalEndpoint endpoint{address.family, {}, port};
      endpoint.address = address.bytes;
      if (address.family == 4)
        for (size_t i = 4; i < 16; ++i) endpoint.address[i] = 0;
      for (const auto& known : admitted_)
        if (known == endpoint) return Destination::kLocalProxy;
      return Destination::kLoopback;
    }
    return ClassifyAddress(address);
  }

  Destination ClassifyAddress(const Address& address) {
    if (!read_) {
      read_ = true;
      known_ = reach_.host_network && reach_.host_network(&network_);
    }
    if (!known_) return Destination::kUnknown;
    for (const auto& own : network_.addresses)
      if (InPrefix(address, own, address.family == 4 ? 32 : 128)) return Destination::kHost;
    if (FixedPrivate(address)) return Destination::kPrivate;
    for (const auto& prefix : network_.on_link)
      if (prefix.bits && InPrefix(address, prefix.address, prefix.bits)) return Destination::kPrivate;
    return Destination::kPublic;
  }

  std::vector<LocalEndpoint> admitted_;
  const Reach& reach_;
  bool read_ = false, known_ = false;
  HostNetwork network_;
  std::vector<std::pair<std::wstring, std::vector<Address>>> resolved_;
};
}  // namespace detail

// The switches for one app (docs/webview.md): ChromiumArguments', unless the
// PAC script's URL or a proxy server they name is a destination the app's
// network rules (reach) block. Then none at all (kUnreachable): its WebView
// uses the runtime account's settings, as it did before the desktop user's
// settings were given to WebView2, instead of a proxy it cannot connect to.
// Automatic detection and no proxy are given as ChromiumArguments gives them;
// WPAD's answer is not known in advance.
inline Mode ChromiumArguments(const Settings& settings, const Reach& reach, std::wstring* arguments) {
  std::wstring candidate;
  const Mode mode = ChromiumArguments(settings, &candidate);
  arguments->clear();
  if (!reach.unrestricted && (mode == Mode::kPac || mode == Mode::kFixed)) {
    detail::Classifier classifier(settings, reach);
    if (!(mode == Mode::kPac ? classifier.PacReachable(settings.pac_url)
                             : classifier.ServersReachable(detail::Trim(settings.proxy))))
      return Mode::kUnreachable;
  }
  *arguments = std::move(candidate);
  return mode;
}

}  // namespace gesher::net::desktop_proxy
