/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's Windows Bluetooth radio bridge (docs/bluetooth.md).
// The private system server runs in an AppContainer under the runtime's own
// identity, with the bluetooth capability but no radio control: there
// Windows.Devices.Radios' RequestAccessAsync/SetStateAsync answer
// E_ACCESSDENIED and the radio's state cannot be read, so Android saw the
// radio off and could never turn it on. binderd therefore starts the
// desktop-user media host (Kind kBluetoothRadio) and relays this protocol
// between it and the system server. Only the radio's on/off state, its
// switch, and a classic inquiry's result cross it (BluetoothApis'
// BluetoothFindFirstDevice lists no radio, and so no device, from the
// AppContainer: #951); BluetoothManagerService and BluetoothRequests keep
// every Android permission check and the user's consent.
//
// This header has no Windows dependency so its framing, dispatch and reply
// checks run in host tests (tools/test_bluetooth_radio_broker.py). Frames are
// host-endian headers ({magic, op_or_status, bytes}) around big-endian
// payloads.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace gesher::devices::bluetooth::radio_broker {

inline constexpr uint32_t kMagic = 0x52424447;  // "GDBR"

enum Op : uint32_t {
  // -> empty; <- {present:u8, on:u8, path:u8, radio_state:i32, hr:i32}
  kGetState = 1,
  // -> {on:u8 (0|1)}; <- {access:i32, result:i32, hr:i32}
  kSetState = 2,
  // -> {seconds:u8 (1..kMaxInquirySeconds)};
  // <- {hr:i32, count:u16, count x {address:u64, class:u32, flags:u8 (1 bonded,
  //     2 connected), name_bytes:u16, name (UTF-8)}}
  kInquiry = 3,
};

inline constexpr int32_t kOk = 0, kFailed = 1, kInvalid = 2;

inline constexpr uint32_t kMaxRequestPayload = 1;
inline constexpr uint32_t kStateReplyBytes = 3 + 2 * 4;
inline constexpr uint32_t kSwitchReplyBytes = 3 * 4;
// An inquiry: at most this long (Windows takes it in units of 1.28 s), at most
// this many devices, names of at most 248 UTF-16 units (BLUETOOTH_DEVICE_INFO's
// szName) as UTF-8, and at most 64 KiB in all; the host leaves out the devices
// past either bound.
inline constexpr uint32_t kMaxInquirySeconds = 30;
inline constexpr uint32_t kMaxInquiryDevices = 128;
inline constexpr uint32_t kMaxNameBytes = 248 * 3;
inline constexpr uint32_t kInquiryHeaderBytes = 4 + 2;
inline constexpr uint32_t kInquiryDeviceBytes = 8 + 4 + 1 + 2;  // before its name
inline constexpr uint32_t kMaxInquiryReplyBytes = 64 * 1024;
inline constexpr uint64_t kMaxAddress = 0xFFFFFFFFFFFFull;      // 48 bits, never 0
inline constexpr uint32_t kMaxClassOfDevice = 0xFFFFFF;          // 24 bits
inline constexpr uint32_t kMaxReplyPayload = kMaxInquiryReplyBytes;
inline constexpr size_t kHeaderBytes = 3 * sizeof(uint32_t);

struct Header {
  uint32_t magic = kMagic, op_or_status = 0, bytes = 0;
};
static_assert(sizeof(Header) == kHeaderBytes);

// Where the radio's state came from.
enum Path : uint8_t {
  kPathNone = 0,     // no adapter
  kPathRadios = 1,   // Windows.Devices.Radios' Radio.State
  kPathClassic = 2,  // no Radio object: BluetoothApis lists a local radio only while it is on
};

// Windows.Devices.Radios.RadioState and RadioAccessStatus (raw values).
inline constexpr int32_t kRadioStateOn = 1, kRadioStateMax = 3;  // Unknown, On, Off, Disabled
inline constexpr int32_t kAccessAllowed = 1, kAccessMax = 3;     // Unspecified, Allowed, DeniedByUser, DeniedBySystem
inline constexpr int32_t kNotReached = -1;
inline constexpr int32_t kAccessDenied = static_cast<int32_t>(0x80070005u);  // E_ACCESSDENIED

struct State {
  bool present = false;
  bool on = false;
  uint8_t path = kPathNone;
  int32_t radio_state = 0;  // RadioState when path is kPathRadios, else 0
  int32_t hr = 0;           // with no adapter the failure that says why (< 0), else S_OK
};

// One switch: RequestAccessAsync's and SetStateAsync's RadioAccessStatus
// (kNotReached when that call was not made or failed), and the HRESULT of a
// call that failed (S_OK when both calls completed, whatever they answered).
struct Switch {
  int32_t access = kNotReached;
  int32_t result = kNotReached;
  int32_t hr = 0;
};

// One device a classic inquiry found (BLUETOOTH_DEVICE_INFO).
struct Found {
  uint64_t address = 0;
  uint32_t class_of_device = 0;
  bool bonded = false;     // fAuthenticated
  bool connected = false;  // fConnected
  std::string name;        // UTF-8, may be empty
};

// A classic inquiry: BluetoothFindFirstDevice's failure (< 0, then no
// devices) or S_OK with what it found.
struct Inquiry {
  int32_t hr = 0;
  std::vector<Found> devices;
};

// Well-formed UTF-8 (no overlong forms, surrogates or code points past
// U+10FFFF) without NUL.
inline bool ValidName(const std::string& name) {
  if (name.size() > kMaxNameBytes) return false;
  const auto* p = reinterpret_cast<const uint8_t*>(name.data());
  const size_t n = name.size();
  for (size_t i = 0; i < n;) {
    const uint8_t c = p[i];
    if (c == 0) return false;
    if (c < 0x80) {
      ++i;
      continue;
    }
    size_t extra = 0;
    uint32_t cp = 0, min = 0;
    if ((c & 0xE0) == 0xC0) {
      extra = 1, cp = c & 0x1F, min = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
      extra = 2, cp = c & 0x0F, min = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
      extra = 3, cp = c & 0x07, min = 0x10000;
    } else {
      return false;
    }
    if (n - i - 1 < extra) return false;
    for (size_t k = 1; k <= extra; ++k) {
      if ((p[i + k] & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (p[i + k] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += extra + 1;
  }
  return true;
}

inline bool ValidFound(const Found& d) {
  return d.address != 0 && d.address <= kMaxAddress && d.class_of_device <= kMaxClassOfDevice &&
         ValidName(d.name);
}

// The rules both ends hold the host's answers to, so that a malformed or
// contradictory answer is never taken for the radio's state.
inline bool ValidState(const State& s) {
  if (s.path > kPathClassic) return false;
  // No adapter: nothing on, no path or RadioState, and a failure HRESULT.
  if (!s.present) return s.hr < 0 && !s.on && s.path == kPathNone && s.radio_state == 0;
  // An adapter: S_OK and where its state came from.
  if (s.hr != 0 || s.path == kPathNone) return false;
  if (s.path == kPathClassic) return s.radio_state == 0;
  return s.radio_state >= 0 && s.radio_state <= kRadioStateMax &&
         s.on == (s.radio_state == kRadioStateOn);
}
inline bool ValidSwitch(const Switch& s) {
  const auto status = [](int32_t v) { return v == kNotReached || (v >= 0 && v <= kAccessMax); };
  if (!status(s.access) || !status(s.result)) return false;
  // A call failed: RequestAccessAsync itself, or, once access was allowed,
  // finding the radio or SetStateAsync. A refusal is no failure.
  if (s.hr < 0)
    return s.result == kNotReached && (s.access == kNotReached || s.access == kAccessAllowed);
  // Both calls that were due completed: the switch ran only once access was allowed.
  return s.hr == 0 && s.access != kNotReached &&
         (s.access == kAccessAllowed) == (s.result != kNotReached);
}

// The switch's outcome as Backend::SetEnabled reports it: a failed call's
// HRESULT, E_ACCESSDENIED unless both statuses are Allowed, else S_OK.
inline int32_t SwitchOutcome(const Switch& s) {
  if (s.hr < 0) return s.hr;
  return s.access == kAccessAllowed && s.result == kAccessAllowed ? 0 : kAccessDenied;
}

inline void PutU8(std::vector<uint8_t>* out, uint8_t value) { out->push_back(value); }
inline void PutBig32(std::vector<uint8_t>* out, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) out->push_back(static_cast<uint8_t>(value >> shift));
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
  bool GetBig16(uint16_t* out) {
    if (size_ - pos_ < 2) return false;
    *out = static_cast<uint16_t>((uint32_t{data_[pos_]} << 8) | data_[pos_ + 1]);
    pos_ += 2;
    return true;
  }
  bool GetBytes(size_t count, std::string* out) {
    if (size_ - pos_ < count) return false;
    out->assign(reinterpret_cast<const char*>(data_ + pos_), count);
    pos_ += count;
    return true;
  }
  bool GetBig32(int32_t* out) {
    if (size_ - pos_ < 4) return false;
    *out = static_cast<int32_t>((uint32_t{data_[pos_]} << 24) | (uint32_t{data_[pos_ + 1]} << 16) |
                                (uint32_t{data_[pos_ + 2]} << 8) | data_[pos_ + 3]);
    pos_ += 4;
    return true;
  }

 private:
  const uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
};

inline bool EncodeState(const State& s, std::vector<uint8_t>* out) {
  out->clear();
  if (!ValidState(s)) return false;
  PutU8(out, s.present ? 1 : 0);
  PutU8(out, s.on ? 1 : 0);
  PutU8(out, s.path);
  PutBig32(out, static_cast<uint32_t>(s.radio_state));
  PutBig32(out, static_cast<uint32_t>(s.hr));
  return true;
}
inline bool DecodeState(const std::vector<uint8_t>& reply, State* out) {
  if (reply.size() != kStateReplyBytes) return false;
  Reader reader(reply.data(), reply.size());
  uint8_t present = 0, on = 0, path = 0;
  State s;
  if (!reader.GetU8(&present) || present > 1 || !reader.GetU8(&on) || on > 1 ||
      !reader.GetU8(&path) || !reader.GetBig32(&s.radio_state) || !reader.GetBig32(&s.hr) ||
      !reader.Done())
    return false;
  s.present = present != 0;
  s.on = on != 0;
  s.path = path;
  if (!ValidState(s)) return false;
  *out = s;
  return true;
}
inline bool EncodeSwitch(const Switch& s, std::vector<uint8_t>* out) {
  out->clear();
  if (!ValidSwitch(s)) return false;
  PutBig32(out, static_cast<uint32_t>(s.access));
  PutBig32(out, static_cast<uint32_t>(s.result));
  PutBig32(out, static_cast<uint32_t>(s.hr));
  return true;
}
inline bool DecodeSwitch(const std::vector<uint8_t>& reply, Switch* out) {
  if (reply.size() != kSwitchReplyBytes) return false;
  Reader reader(reply.data(), reply.size());
  Switch s;
  if (!reader.GetBig32(&s.access) || !reader.GetBig32(&s.result) || !reader.GetBig32(&s.hr) ||
      !reader.Done() || !ValidSwitch(s))
    return false;
  *out = s;
  return true;
}

inline void PutBig16(std::vector<uint8_t>* out, uint32_t value) {
  out->push_back(static_cast<uint8_t>(value >> 8));
  out->push_back(static_cast<uint8_t>(value));
}

// The host's inquiry, as sent: false (nothing to send) for a success code
// other than S_OK or a failure that lists devices. Devices that break
// ValidFound for their address or class, and repeats of an address, are left
// out; a name that is not valid UTF-8 or too long goes as none; the devices
// past kMaxInquiryDevices or kMaxInquiryReplyBytes are left out.
inline bool EncodeInquiry(const Inquiry& inquiry, std::vector<uint8_t>* out) {
  out->clear();
  if (inquiry.hr > 0 || (inquiry.hr < 0 && !inquiry.devices.empty())) return false;
  std::vector<uint8_t> body;
  std::vector<uint64_t> seen;
  uint32_t count = 0;
  for (const Found& d : inquiry.devices) {
    if (count == kMaxInquiryDevices) break;
    Found sent = d;
    if (!ValidName(sent.name)) sent.name.clear();
    if (!ValidFound(sent)) continue;
    bool repeat = false;
    for (uint64_t a : seen) repeat = repeat || a == sent.address;
    if (repeat) continue;
    if (kInquiryHeaderBytes + body.size() + kInquiryDeviceBytes + sent.name.size() >
        kMaxInquiryReplyBytes)
      break;
    seen.push_back(sent.address);
    PutBig32(&body, static_cast<uint32_t>(sent.address >> 32));
    PutBig32(&body, static_cast<uint32_t>(sent.address));
    PutBig32(&body, sent.class_of_device);
    PutU8(&body, static_cast<uint8_t>((sent.bonded ? 1 : 0) | (sent.connected ? 2 : 0)));
    PutBig16(&body, static_cast<uint32_t>(sent.name.size()));
    body.insert(body.end(), sent.name.begin(), sent.name.end());
    ++count;
  }
  PutBig32(out, static_cast<uint32_t>(inquiry.hr));
  PutBig16(out, count);
  out->insert(out->end(), body.begin(), body.end());
  return true;
}

// The system server's check of the host's inquiry: every bound and rule of
// EncodeInquiry, with nothing left out or repaired; any break refuses it all.
inline bool DecodeInquiry(const std::vector<uint8_t>& reply, Inquiry* out) {
  if (reply.size() < kInquiryHeaderBytes || reply.size() > kMaxInquiryReplyBytes) return false;
  Reader reader(reply.data(), reply.size());
  Inquiry inquiry;
  uint16_t count = 0;
  if (!reader.GetBig32(&inquiry.hr) || !reader.GetBig16(&count) || inquiry.hr > 0 ||
      count > kMaxInquiryDevices || (inquiry.hr < 0 && count != 0))
    return false;
  for (uint32_t i = 0; i < count; ++i) {
    int32_t high = 0, low = 0, cod = 0;
    uint8_t flags = 0;
    uint16_t length = 0;
    if (!reader.GetBig32(&high) || !reader.GetBig32(&low) || !reader.GetBig32(&cod) ||
        !reader.GetU8(&flags) || flags > 3 || !reader.GetBig16(&length) || length > kMaxNameBytes)
      return false;
    Found d;
    d.address = (uint64_t{static_cast<uint32_t>(high)} << 32) | static_cast<uint32_t>(low);
    d.class_of_device = static_cast<uint32_t>(cod);
    d.bonded = (flags & 1) != 0;
    d.connected = (flags & 2) != 0;
    if (!reader.GetBytes(length, &d.name) || !ValidFound(d)) return false;
    for (const Found& have : inquiry.devices) {
      if (have.address == d.address) return false;
    }
    inquiry.devices.push_back(std::move(d));
  }
  if (!reader.Done()) return false;
  *out = std::move(inquiry);
  return true;
}

struct Backend {
  virtual ~Backend() = default;
  virtual State GetState() = 0;
  virtual Switch SetState(bool on) = 0;
  // A classic inquiry of about `seconds` (1..kMaxInquirySeconds).
  virtual Inquiry Inquire(int seconds) = 0;
};

// One request: kInvalid for an unknown op or a payload that is not exactly
// the op's (the host then closes the connection), kFailed when the backend's
// answer breaks ValidState/ValidSwitch or EncodeInquiry's rules (nothing is
// sent but the status).
inline int32_t Dispatch(Backend& backend, uint32_t op, const std::vector<uint8_t>& request,
                        std::vector<uint8_t>* reply) {
  reply->clear();
  Reader reader(request.data(), request.size());
  switch (op) {
    case kGetState: {
      if (!reader.Done()) return kInvalid;
      return EncodeState(backend.GetState(), reply) ? kOk : kFailed;
    }
    case kSetState: {
      uint8_t on = 0;
      if (!reader.GetU8(&on) || on > 1 || !reader.Done()) return kInvalid;
      return EncodeSwitch(backend.SetState(on != 0), reply) ? kOk : kFailed;
    }
    case kInquiry: {
      uint8_t seconds = 0;
      if (!reader.GetU8(&seconds) || seconds < 1 || seconds > kMaxInquirySeconds || !reader.Done())
        return kInvalid;
      return EncodeInquiry(backend.Inquire(seconds), reply) ? kOk : kFailed;
    }
    default:
      return kInvalid;
  }
}

}  // namespace gesher::devices::bluetooth::radio_broker
