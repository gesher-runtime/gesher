/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's Windows Bluetooth radio bridge (docs/bluetooth.md).
// The private system server runs in an AppContainer under the runtime's own
// identity, with the bluetooth capability but no radio control: there
// Windows.Devices.Radios' RequestAccessAsync/SetStateAsync answer
// E_ACCESSDENIED and the radio's state cannot be read, so Android saw the
// radio off and could never turn it on. binderd therefore starts the
// desktop-user media host (Kind kBluetoothRadio) and relays this protocol
// between it and the system server. Only the radio's on/off state and its
// switch cross it; BluetoothManagerService and BluetoothRequests keep every
// Android permission check and the user's consent.
//
// This header has no Windows dependency so its framing, dispatch and reply
// checks run in host tests (tools/test_bluetooth_radio_broker.py). Frames are
// host-endian headers ({magic, op_or_status, bytes}) around big-endian
// payloads.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gesher::devices::bluetooth::radio_broker {

inline constexpr uint32_t kMagic = 0x52424447;  // "GDBR"

enum Op : uint32_t {
  // -> empty; <- {present:u8, on:u8, path:u8, radio_state:i32, hr:i32}
  kGetState = 1,
  // -> {on:u8 (0|1)}; <- {access:i32, result:i32, hr:i32}
  kSetState = 2,
};

inline constexpr int32_t kOk = 0, kFailed = 1, kInvalid = 2;

inline constexpr uint32_t kMaxRequestPayload = 1;
inline constexpr uint32_t kStateReplyBytes = 3 + 2 * 4;
inline constexpr uint32_t kSwitchReplyBytes = 3 * 4;
inline constexpr uint32_t kMaxReplyPayload = kSwitchReplyBytes;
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

struct Backend {
  virtual ~Backend() = default;
  virtual State GetState() = 0;
  virtual Switch SetState(bool on) = 0;
};

// One request: kInvalid for an unknown op or a payload that is not exactly
// the op's (the host then closes the connection), kFailed when the backend's
// answer breaks ValidState/ValidSwitch (nothing is sent but the status).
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
    default:
      return kInvalid;
  }
}

}  // namespace gesher::devices::bluetooth::radio_broker
