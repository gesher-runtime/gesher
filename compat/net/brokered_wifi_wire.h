/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's Windows Wi-Fi bridge (docs/windows-wifi.md).
// The private system server runs in an AppContainer under the runtime's own
// identity, where Windows denies WlanOpenHandle (ERROR_ACCESS_DENIED) even
// with the wiFiControl capability. binderd therefore starts the desktop-user
// media host (Kind kWifi) and relays this protocol between it and the system
// server, which keeps every Android permission, location, redaction and user
// approval check in WifiService and WifiConnections.
//
// This header has no Windows dependency so its framing and dispatch run in
// host tests (tools/test_wifi_broker.py). Frames are host-endian headers
// ({magic, op_or_status, bytes}) around big-endian payloads.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gesher::net::wifi_broker {

inline constexpr uint32_t kMagic = 0x46574447;  // "GDWF"

enum Op : uint32_t {
  // -> empty; <- UTF-8 hardware census (empty if unavailable)
  kHardware = 1,
  // -> {scan:u8 (0|1)}; <- UTF-8 snapshot (empty if unavailable)
  kSnapshot = 2,
  // -> {poll_ms:u32}; <- {bits:u32} (kFailed if WLAN watch ended)
  kWatchWait = 3,
  // -> {if_index:i32, xml:str16, profile:str16, has_bssid:u8, [bssid:6], timeout_ms:u32};
  // <- {result:i32}
  kConnect = 4,
  // -> {if_index:i32, remove:opt_str16, restore:opt_str16}; <- {ok:u8}
  kDisconnect = 5,
  // -> {if_index:i32, xml:opt_str16, profile:str16}; <- {ok:u8}
  kStoreProfile = 6,
  // -> {if_index:i32}; <- {name:opt_str16}
  kCurrentProfile = 7,
  // -> {prefix:str16}; <- {lines:opt_str16}
  kInterfaceProfiles = 8,
};

inline constexpr int32_t kOk = 0, kFailed = 1, kInvalid = 2;

inline constexpr uint32_t kMaxRequestPayload = 256u * 1024;
inline constexpr uint32_t kMaxReplyPayload = 4u * 1024 * 1024 + 64;
inline constexpr uint32_t kMaxProfileChars = 255;  // WLAN_MAX_NAME_LENGTH - 1
inline constexpr uint32_t kMaxXmlChars = 64u * 1024;
inline constexpr uint32_t kMaxPrefixChars = 64;
inline constexpr uint32_t kMaxTimeoutMs = 60000;
inline constexpr uint32_t kMaxPollMs = 300000;
inline constexpr size_t kHeaderBytes = 3 * sizeof(uint32_t);

struct Header {
  uint32_t magic = kMagic, op_or_status = 0, bytes = 0;
};
static_assert(sizeof(Header) == kHeaderBytes);

inline void WipeBytes(void* data, size_t size) {
  if (!data || size == 0) return;
  volatile uint8_t* p = static_cast<volatile uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) p[i] = 0;
}
inline void Wipe(std::vector<uint8_t>* buf) {
  if (!buf) return;
  WipeBytes(buf->data(), buf->size());
  buf->clear();
}
inline void Wipe(std::u16string* text) {
  if (!text) return;
  WipeBytes(text->data(), text->size() * sizeof(char16_t));
  text->clear();
}

inline void PutU8(std::vector<uint8_t>* out, uint8_t value) {
  out->push_back(value);
}
inline void PutBig32(std::vector<uint8_t>* out, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8)
    out->push_back(static_cast<uint8_t>(value >> shift));
}
inline bool PutStr16(std::vector<uint8_t>* out, const std::u16string& value,
                     uint32_t max_chars) {
  if (value.empty() || value.size() > max_chars ||
      value.find(u'\0') != std::u16string::npos)
    return false;
  PutBig32(out, static_cast<uint32_t>(value.size()));
  for (char16_t unit : value) {
    out->push_back(static_cast<uint8_t>(unit >> 8));
    out->push_back(static_cast<uint8_t>(unit));
  }
  return true;
}
inline bool PutOptStr16(std::vector<uint8_t>* out, bool present,
                        const std::u16string& value, uint32_t max_chars) {
  if (!present) {
    PutBig32(out, 0xffffffffu);
    return true;
  }
  if (value.size() > max_chars || value.find(u'\0') != std::u16string::npos)
    return false;
  PutBig32(out, static_cast<uint32_t>(value.size()));
  for (char16_t unit : value) {
    out->push_back(static_cast<uint8_t>(unit >> 8));
    out->push_back(static_cast<uint8_t>(unit));
  }
  return true;
}

class Reader {
 public:
  Reader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
  bool Done() const { return pos_ == size_; }
  bool GetU8(uint8_t* out) {
    if (size_ - pos_ < 1) return false;
    *out = data_[pos_++];
    return true;
  }
  bool GetBig32(uint32_t* out) {
    if (size_ - pos_ < 4) return false;
    *out = (uint32_t{data_[pos_]} << 24) | (uint32_t{data_[pos_ + 1]} << 16) |
           (uint32_t{data_[pos_ + 2]} << 8) | data_[pos_ + 3];
    pos_ += 4;
    return true;
  }
  bool GetBytes(uint8_t* out, size_t count) {
    if (size_ - pos_ < count) return false;
    std::memcpy(out, data_ + pos_, count);
    pos_ += count;
    return true;
  }
  bool GetStr16(std::u16string* out, uint32_t max_chars) {
    uint32_t len = 0;
    if (!GetBig32(&len) || len == 0 || len > max_chars) return false;
    if (size_ - pos_ < static_cast<size_t>(len) * 2) return false;
    out->clear();
    out->reserve(len);
    for (uint32_t i = 0; i < len; ++i) {
      char16_t unit = static_cast<char16_t>(
          (uint16_t{data_[pos_]} << 8) | data_[pos_ + 1]);
      pos_ += 2;
      if (unit == u'\0') {
        Wipe(out);
        return false;
      }
      out->push_back(unit);
    }
    return true;
  }
  bool GetOptStr16(bool* present, std::u16string* out, uint32_t max_chars) {
    uint32_t len = 0;
    if (!GetBig32(&len)) return false;
    if (len == 0xffffffffu) {
      *present = false;
      out->clear();
      return true;
    }
    if (len > max_chars || size_ - pos_ < static_cast<size_t>(len) * 2)
      return false;
    out->clear();
    out->reserve(len);
    for (uint32_t i = 0; i < len; ++i) {
      char16_t unit = static_cast<char16_t>(
          (uint16_t{data_[pos_]} << 8) | data_[pos_ + 1]);
      pos_ += 2;
      if (unit == u'\0') {
        Wipe(out);
        return false;
      }
      out->push_back(unit);
    }
    *present = true;
    return true;
  }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
};

struct Backend {
  virtual ~Backend() = default;
  virtual std::string Hardware() = 0;
  virtual std::string Snapshot(bool scan) = 0;
  virtual bool WatchWait(uint32_t poll_ms, uint32_t* bits) = 0;
  virtual int32_t Connect(int32_t if_index, const std::u16string& xml,
                          const std::u16string& profile, bool has_bssid,
                          const uint8_t* bssid, uint32_t timeout_ms) = 0;
  virtual bool Disconnect(int32_t if_index, bool has_remove,
                          const std::u16string& remove, bool has_restore,
                          const std::u16string& restore) = 0;
  virtual bool StoreProfile(int32_t if_index, bool has_xml,
                            const std::u16string& xml,
                            const std::u16string& profile) = 0;
  virtual std::u16string CurrentProfile(int32_t if_index) = 0;
  virtual bool InterfaceProfiles(const std::u16string& prefix,
                                 std::u16string* out) = 0;
};

// The host runs as the desktop user and does not trust the system server: it
// only touches profiles named with Gesher's prefix (WlanProfiles.PREFIX).
inline bool OwnProfileName(const std::u16string& name) {
  static constexpr char16_t kPrefix[] = u"Gesher-";
  constexpr size_t kPrefixChars = sizeof(kPrefix) / sizeof(kPrefix[0]) - 1;
  return name.size() > kPrefixChars && name.compare(0, kPrefixChars, kPrefix) == 0;
}

// True when xml is one WLANProfile element whose single direct <name> child is
// exactly profile. Deliberately strict: no DOCTYPE, CDATA, namespace prefixes or
// entity references in the name, so Windows cannot read a different name.
inline bool ProfileXmlNamed(const std::u16string& xml, const std::u16string& profile) {
  std::vector<std::u16string> open;
  std::u16string name;
  int names = 0, roots = 0;
  bool in_name = false;
  size_t i = 0;
  const auto space = [](char16_t c) { return c == u' ' || c == u'\t' || c == u'\r' || c == u'\n'; };
  while (i < xml.size()) {
    if (xml[i] != u'<') {
      if (in_name) {
        if (xml[i] == u'&') return false;
        name.push_back(xml[i]);
      } else if (open.empty() && !space(xml[i])) {
        return false;
      }
      ++i;
      continue;
    }
    if (xml.compare(i, 2, u"<?") == 0 || xml.compare(i, 4, u"<!--") == 0) {
      if (in_name) return false;
      const bool comment = xml[i + 1] == u'!';
      const size_t end = xml.find(comment ? u"-->" : u"?>", i + 2);
      if (end == std::u16string::npos) return false;
      i = end + (comment ? 3 : 2);
      continue;
    }
    if (xml.compare(i, 2, u"<!") == 0) return false;
    const bool closing = xml.compare(i, 2, u"</") == 0;
    size_t cursor = i + (closing ? 2 : 1), start = cursor;
    while (cursor < xml.size() && !space(xml[cursor]) && xml[cursor] != u'/' && xml[cursor] != u'>') ++cursor;
    const std::u16string tag = xml.substr(start, cursor - start);
    if (tag.empty() || tag.find(u':') != std::u16string::npos) return false;
    char16_t quote = 0;
    while (cursor < xml.size() && (quote || xml[cursor] != u'>')) {
      if (quote ? xml[cursor] == quote : xml[cursor] == u'"' || xml[cursor] == u'\'')
        quote = quote ? 0 : xml[cursor];
      ++cursor;
    }
    if (cursor >= xml.size()) return false;
    const bool empty = !closing && xml[cursor - 1] == u'/';
    i = cursor + 1;
    if (closing) {
      if (open.empty() || open.back() != tag) return false;
      open.pop_back();
      in_name = false;
      continue;
    }
    if (in_name) return false;
    if (open.empty() && (++roots > 1 || tag != u"WLANProfile")) return false;
    if (open.size() == 1 && tag == u"name") {
      if (++names > 1 || empty) return false;
      in_name = true;
    }
    if (!empty) open.push_back(tag);
  }
  return open.empty() && roots == 1 && names == 1 && name == profile;
}

inline int32_t Dispatch(Backend& backend, uint32_t op,
                        const std::vector<uint8_t>& request,
                        std::vector<uint8_t>* reply) {
  reply->clear();
  Reader reader(request.data(), request.size());
  switch (op) {
    case kHardware: {
      if (!reader.Done()) return kInvalid;
      std::string text = backend.Hardware();
      if (text.size() > kMaxReplyPayload) return kFailed;
      reply->assign(text.begin(), text.end());
      return kOk;
    }
    case kSnapshot: {
      uint8_t scan = 0;
      if (!reader.GetU8(&scan) || scan > 1 || !reader.Done()) return kInvalid;
      std::string text = backend.Snapshot(scan != 0);
      if (text.size() > kMaxReplyPayload) return kFailed;
      reply->assign(text.begin(), text.end());
      return kOk;
    }
    case kWatchWait: {
      uint32_t poll_ms = 0;
      if (!reader.GetBig32(&poll_ms) || poll_ms == 0 || poll_ms > kMaxPollMs ||
          !reader.Done())
        return kInvalid;
      uint32_t bits = 0;
      if (!backend.WatchWait(poll_ms, &bits)) return kFailed;
      PutBig32(reply, bits);
      return kOk;
    }
    case kConnect: {
      uint32_t raw_index = 0, timeout_ms = 0;
      uint8_t has_bssid = 0;
      std::array<uint8_t, 6> bssid{};
      std::u16string xml, profile;
      struct XmlGuard {
        std::u16string* s;
        ~XmlGuard() { Wipe(s); }
      } guard{&xml};
      if (!reader.GetBig32(&raw_index) ||
          static_cast<int32_t>(raw_index) <= 0 ||
          !reader.GetStr16(&xml, kMaxXmlChars) ||
          !reader.GetStr16(&profile, kMaxProfileChars) ||
          !reader.GetU8(&has_bssid) || has_bssid > 1)
        return kInvalid;
      if (has_bssid && !reader.GetBytes(bssid.data(), bssid.size()))
        return kInvalid;
      if (!reader.GetBig32(&timeout_ms) || timeout_ms == 0 ||
          timeout_ms > kMaxTimeoutMs || !reader.Done())
        return kInvalid;
      if (!OwnProfileName(profile) || !ProfileXmlNamed(xml, profile)) return kInvalid;
      int32_t result = backend.Connect(
          static_cast<int32_t>(raw_index), xml, profile, has_bssid != 0,
          has_bssid ? bssid.data() : nullptr, timeout_ms);
      PutBig32(reply, static_cast<uint32_t>(result));
      return kOk;
    }
    case kDisconnect: {
      uint32_t raw_index = 0;
      bool has_remove = false, has_restore = false;
      std::u16string remove, restore;
      if (!reader.GetBig32(&raw_index) ||
          static_cast<int32_t>(raw_index) <= 0 ||
          !reader.GetOptStr16(&has_remove, &remove, kMaxProfileChars) ||
          !reader.GetOptStr16(&has_restore, &restore, kMaxProfileChars) ||
          !reader.Done())
        return kInvalid;
      if ((has_remove && !OwnProfileName(remove)) || (has_restore && restore.empty()))
        return kInvalid;
      bool ok = backend.Disconnect(static_cast<int32_t>(raw_index), has_remove,
                                   remove, has_restore, restore);
      PutU8(reply, ok ? 1 : 0);
      return kOk;
    }
    case kStoreProfile: {
      uint32_t raw_index = 0;
      bool has_xml = false;
      std::u16string xml, profile;
      struct XmlGuard {
        std::u16string* s;
        ~XmlGuard() { Wipe(s); }
      } guard{&xml};
      if (!reader.GetBig32(&raw_index) ||
          static_cast<int32_t>(raw_index) <= 0 ||
          !reader.GetOptStr16(&has_xml, &xml, kMaxXmlChars) ||
          !reader.GetStr16(&profile, kMaxProfileChars) || !reader.Done())
        return kInvalid;
      if (!OwnProfileName(profile) || (has_xml && !ProfileXmlNamed(xml, profile)))
        return kInvalid;
      bool ok = backend.StoreProfile(static_cast<int32_t>(raw_index), has_xml,
                                     xml, profile);
      PutU8(reply, ok ? 1 : 0);
      return kOk;
    }
    case kCurrentProfile: {
      uint32_t raw_index = 0;
      if (!reader.GetBig32(&raw_index) ||
          static_cast<int32_t>(raw_index) <= 0 || !reader.Done())
        return kInvalid;
      std::u16string name = backend.CurrentProfile(static_cast<int32_t>(raw_index));
      if (!PutOptStr16(reply, !name.empty(), name, kMaxProfileChars))
        return kFailed;
      return kOk;
    }
    case kInterfaceProfiles: {
      std::u16string prefix, lines;
      if (!reader.GetStr16(&prefix, kMaxPrefixChars) || !reader.Done())
        return kInvalid;
      bool ok = backend.InterfaceProfiles(prefix, &lines);
      constexpr uint32_t kMaxLinesChars = (kMaxReplyPayload - 4) / 2;
      if (!PutOptStr16(reply, ok, lines, kMaxLinesChars)) return kFailed;
      return kOk;
    }
    default:
      return kInvalid;
  }
}

}  // namespace gesher::net::wifi_broker
