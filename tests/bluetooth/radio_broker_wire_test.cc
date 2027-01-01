/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's Bluetooth radio broker protocol
// (compat/devices/brokered_bluetooth_radio_wire.h) on the build host: the
// host's dispatch and request checks, its refusal to send a malformed
// answer, the system server's checks of each reply, the switch's outcome,
// the classic inquiry's bounds, the RFCOMM connect, listen and answer
// encodings (#966), and the paired devices' bounds and the LE scan's request
// and answer (#1026). Run by tools/test_bluetooth_radio_broker.py.
#include "brokered_bluetooth_radio_wire.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace rb = gesher::devices::bluetooth::radio_broker;

namespace {

int checks = 0;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    std::exit(1);
  }
  ++checks;
}

struct FakeRadio final : rb::Backend {
  rb::State state;
  rb::Switch answer;
  rb::Inquiry inquiry;
  rb::BondedList bonded;
  int gets = 0, sets = 0, inquiries = 0, last_seconds = 0, listings = 0;
  bool last_on = false;

  rb::BondedList Bonded() override {
    ++listings;
    return bonded;
  }

  rb::Inquiry Inquire(int seconds) override {
    ++inquiries;
    last_seconds = seconds;
    return inquiry;
  }

  rb::State GetState() override {
    ++gets;
    return state;
  }
  rb::Switch SetState(bool on) override {
    ++sets;
    last_on = on;
    return answer;
  }
};

rb::State Radios(int32_t radio_state) {
  rb::State s;
  s.present = true;
  s.path = rb::kPathRadios;
  s.radio_state = radio_state;
  s.on = radio_state == rb::kRadioStateOn;
  return s;
}

rb::Switch Answer(int32_t access, int32_t result, int32_t hr) {
  rb::Switch s;
  s.access = access;
  s.result = result;
  s.hr = hr;
  return s;
}

std::vector<uint8_t> Big32(uint32_t value) {
  std::vector<uint8_t> out;
  rb::PutBig32(&out, value);
  return out;
}

std::vector<uint8_t> StateBytes(uint8_t present, uint8_t on, uint8_t path, uint32_t radio_state,
                                uint32_t hr) {
  std::vector<uint8_t> out = {present, on, path};
  rb::PutBig32(&out, radio_state);
  rb::PutBig32(&out, hr);
  return out;
}

std::vector<uint8_t> SwitchBytes(uint32_t access, uint32_t result, uint32_t hr) {
  std::vector<uint8_t> out;
  rb::PutBig32(&out, access);
  rb::PutBig32(&out, result);
  rb::PutBig32(&out, hr);
  return out;
}

rb::Found Dev(uint64_t address, uint32_t cod, bool bonded, bool connected, std::string name) {
  rb::Found d;
  d.address = address;
  d.class_of_device = cod;
  d.bonded = bonded;
  d.connected = connected;
  d.name = std::move(name);
  return d;
}

// One device as the wire lays it out.
void PutDevice(std::vector<uint8_t>* out, uint64_t address, uint32_t cod, uint8_t flags,
               const std::string& name, int length = -1) {
  rb::PutBig32(out, static_cast<uint32_t>(address >> 32));
  rb::PutBig32(out, static_cast<uint32_t>(address));
  rb::PutBig32(out, cod);
  rb::PutU8(out, flags);
  rb::PutBig16(out, length < 0 ? static_cast<uint32_t>(name.size()) : static_cast<uint32_t>(length));
  out->insert(out->end(), name.begin(), name.end());
}

std::vector<uint8_t> InquiryHead(uint32_t hr, uint32_t count) {
  std::vector<uint8_t> out;
  rb::PutBig32(&out, hr);
  rb::PutBig16(&out, count);
  return out;
}

rb::Paired Pair(uint64_t address, uint8_t kind, uint8_t type, uint32_t cod, bool connected,
                std::string name, std::vector<rb::Uuid> uuids = {}) {
  rb::Paired d;
  d.address = address;
  d.kind = kind;
  d.address_type = type;
  d.class_of_device = cod;
  d.connected = connected;
  d.name = std::move(name);
  d.uuids = std::move(uuids);
  return d;
}

rb::Uuid ShortUuid(uint16_t id) {
  return {0x00, 0x00, static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id), 0x00, 0x00, 0x10, 0x00,
          0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB};
}

// One paired device as the wire lays it out.
void PutPaired(std::vector<uint8_t>* out, uint64_t address, uint8_t kind, uint8_t type, uint32_t cod,
               uint8_t flags, const std::string& name, const std::vector<rb::Uuid>& uuids,
               int uuid_count = -1) {
  rb::PutBig32(out, static_cast<uint32_t>(address >> 32));
  rb::PutBig32(out, static_cast<uint32_t>(address));
  rb::PutU8(out, kind);
  rb::PutU8(out, type);
  rb::PutBig32(out, cod);
  rb::PutU8(out, flags);
  rb::PutBig16(out, static_cast<uint32_t>(name.size()));
  out->insert(out->end(), name.begin(), name.end());
  rb::PutBig16(out, static_cast<uint32_t>(uuid_count < 0 ? uuids.size() : static_cast<size_t>(uuid_count)));
  for (const rb::Uuid& u : uuids) rb::PutUuid(out, u);
}

constexpr int32_t kNotConnected = static_cast<int32_t>(0x8007048Fu);  // ERROR_DEVICE_NOT_CONNECTED
constexpr int32_t kTimeout = static_cast<int32_t>(0x800705B4u);       // ERROR_TIMEOUT

}  // namespace

int main() {
  FakeRadio radio;
  std::vector<uint8_t> reply;
  rb::State state;
  rb::Switch answer;

  // --- kGetState: the radio's state, read in the host.
  radio.state = Radios(rb::kRadioStateOn);
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kOk, "state ok");
  Check(reply == StateBytes(1, 1, rb::kPathRadios, 1, 0), "state wire bytes (big-endian)");
  Check(rb::DecodeState(reply, &state) && state.present && state.on &&
            state.path == rb::kPathRadios && state.radio_state == 1 && state.hr == 0,
        "state decodes");
  for (int32_t off : {0, 2, 3}) {
    radio.state = Radios(off);
    Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kOk &&
              rb::DecodeState(reply, &state) && !state.on && state.radio_state == off,
          "Unknown, Off and Disabled are off");
  }
  rb::State classic;
  classic.present = true;
  classic.path = rb::kPathClassic;
  classic.on = true;
  radio.state = classic;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kOk &&
            rb::DecodeState(reply, &state) && state.on && state.path == rb::kPathClassic,
        "BluetoothApis' answer crosses with its path");
  rb::State absent;
  absent.hr = kNotConnected;
  radio.state = absent;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kOk &&
            rb::DecodeState(reply, &state) && !state.present && !state.on &&
            state.hr == kNotConnected,
        "no adapter crosses with its HRESULT");
  const int gets = radio.gets;
  Check(rb::Dispatch(radio, rb::kGetState, {0}, &reply) == rb::kInvalid && reply.empty(),
        "state with a payload rejected");
  Check(radio.gets == gets, "a rejected request reaches no Windows call");

  // The host never sends an answer that contradicts itself.
  rb::State bad = Radios(rb::kRadioStateOn);
  bad.on = false;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed && reply.empty(),
        "state 1 reported off is not sent");
  bad = Radios(2);
  bad.on = true;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "state 2 reported on is not sent");
  bad = Radios(4);
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "unknown RadioState is not sent");
  bad = absent;
  bad.on = true;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "an absent radio that is on is not sent");
  bad = classic;
  bad.radio_state = 1;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "BluetoothApis has no RadioState");
  bad = Radios(1);
  bad.path = 3;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "unknown path is not sent");
  bad = Radios(1);
  bad.hr = kTimeout;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "a present radio carries no failure");
  bad.hr = 1;  // S_FALSE
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "a present radio carries S_OK only");
  // No adapter is a failure, with its HRESULT: never S_OK or a success code.
  bad = absent;
  bad.hr = 0;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed && reply.empty(),
        "an absent radio without a failure is not sent");
  bad.hr = 1;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "an absent radio with S_FALSE is not sent");
  bad = absent;
  bad.radio_state = rb::kRadioStateOn;
  radio.state = bad;
  Check(rb::Dispatch(radio, rb::kGetState, {}, &reply) == rb::kFailed, "an absent radio has no RadioState");

  // The system server takes only a well-formed state.
  Check(!rb::DecodeState({}, &state), "empty state reply refused");
  std::vector<uint8_t> raw = StateBytes(1, 1, rb::kPathRadios, 1, 0);
  raw.push_back(0);
  Check(!rb::DecodeState(raw, &state), "trailing byte refused");
  raw.resize(raw.size() - 2);
  Check(!rb::DecodeState(raw, &state), "short state refused");
  Check(!rb::DecodeState(StateBytes(2, 1, rb::kPathRadios, 1, 0), &state), "present 2 refused");
  Check(!rb::DecodeState(StateBytes(1, 2, rb::kPathRadios, 1, 0), &state), "on 2 refused");
  Check(!rb::DecodeState(StateBytes(1, 1, rb::kPathRadios, 2, 0), &state), "off state reported on refused");
  Check(!rb::DecodeState(StateBytes(1, 0, rb::kPathRadios, 1, 0), &state), "on state reported off refused");
  Check(!rb::DecodeState(StateBytes(1, 1, rb::kPathRadios, 0xffffffffu, 0), &state), "negative RadioState refused");
  Check(!rb::DecodeState(StateBytes(1, 1, rb::kPathNone, 0, 0), &state), "present without a path refused");
  Check(!rb::DecodeState(StateBytes(0, 1, rb::kPathNone, 0, 0x8007048Fu), &state), "absent and on refused");
  Check(!rb::DecodeState(StateBytes(0, 0, rb::kPathRadios, 0, 0x8007048Fu), &state), "absent with a path refused");
  Check(!rb::DecodeState(StateBytes(0, 0, rb::kPathNone, 0, 0), &state), "absent with S_OK refused");
  Check(!rb::DecodeState(StateBytes(0, 0, rb::kPathNone, 0, 1), &state), "absent with S_FALSE refused");
  Check(!rb::DecodeState(StateBytes(0, 0, rb::kPathNone, 1, 0x8007048Fu), &state),
        "absent with RadioState 1 refused");
  Check(!rb::DecodeState(StateBytes(0, 0, rb::kPathNone, 2, 0x8007048Fu), &state),
        "absent with RadioState 2 refused");
  Check(rb::DecodeState(StateBytes(0, 0, rb::kPathNone, 0, 0x8007048Fu), &state) && !state.present &&
            !state.on && state.radio_state == 0 && state.hr == kNotConnected,
        "absent with RadioState 0 and a failure taken");
  Check(!rb::DecodeState(StateBytes(1, 1, rb::kPathRadios, 1, 1), &state), "present with S_FALSE refused");
  Check(!rb::DecodeState(StateBytes(1, 1, rb::kPathClassic, 1, 0), &state), "BluetoothApis with a RadioState refused");
  Check(!rb::DecodeState(StateBytes(1, 1, 7, 1, 0), &state), "unknown path refused");
  state = Radios(2);
  Check(!rb::DecodeState(StateBytes(1, 1, rb::kPathRadios, 2, 0), &state) && state.radio_state == 2,
        "a refused reply leaves the caller's state alone");

  // --- kSetState: RequestAccessAsync and SetStateAsync in the host.
  radio.answer = Answer(rb::kAccessAllowed, rb::kAccessAllowed, 0);
  Check(rb::Dispatch(radio, rb::kSetState, {1}, &reply) == rb::kOk && radio.last_on,
        "switch on reaches the radio");
  Check(reply == SwitchBytes(1, 1, 0), "switch wire bytes (big-endian)");
  Check(rb::DecodeSwitch(reply, &answer) && rb::SwitchOutcome(answer) == 0, "allowed switch succeeds");
  Check(rb::Dispatch(radio, rb::kSetState, {0}, &reply) == rb::kOk && !radio.last_on,
        "switch off reaches the radio");
  const int sets = radio.sets;
  Check(rb::Dispatch(radio, rb::kSetState, {2}, &reply) == rb::kInvalid, "switch flag 2 rejected");
  Check(rb::Dispatch(radio, rb::kSetState, {}, &reply) == rb::kInvalid, "switch without a flag rejected");
  Check(rb::Dispatch(radio, rb::kSetState, {1, 0}, &reply) == rb::kInvalid, "switch trailing byte rejected");
  Check(rb::Dispatch(radio, rb::kSetState, Big32(1), &reply) == rb::kInvalid, "switch flag as u32 rejected");
  Check(radio.sets == sets, "a rejected switch reaches no Windows call");
  Check(rb::Dispatch(radio, 0, {}, &reply) == rb::kInvalid, "op 0 rejected");
  Check(rb::Dispatch(radio, 3, {}, &reply) == rb::kInvalid, "op 3 (inquiry) without seconds rejected");
  Check(rb::Dispatch(radio, 4, {10}, &reply) == rb::kInvalid, "op 4 rejected");
  Check(rb::Dispatch(radio, 0xffffffffu, {1}, &reply) == rb::kInvalid, "op ~0 rejected");
  Check(radio.sets == sets && reply.empty(), "unknown ops reach no Windows call");

  // Every answer Windows can give, with its outcome for SetEnabled.
  struct Case {
    rb::Switch s;
    int32_t outcome;
    const char* what;
  } cases[] = {
      {Answer(1, 1, 0), 0, "allowed and switched"},
      {Answer(2, rb::kNotReached, 0), rb::kAccessDenied, "denied by the user: no switch"},
      {Answer(3, rb::kNotReached, 0), rb::kAccessDenied, "denied by the system: no switch"},
      {Answer(0, rb::kNotReached, 0), rb::kAccessDenied, "unspecified: no switch"},
      {Answer(1, 3, 0), rb::kAccessDenied, "SetStateAsync denied by the system"},
      {Answer(1, 2, 0), rb::kAccessDenied, "SetStateAsync denied by the user"},
      {Answer(1, 0, 0), rb::kAccessDenied, "SetStateAsync unspecified"},
      {Answer(rb::kNotReached, rb::kNotReached, kTimeout), kTimeout, "RequestAccessAsync failed"},
      {Answer(1, rb::kNotReached, kNotConnected), kNotConnected, "no Radio object after access"},
      {Answer(1, rb::kNotReached, kTimeout), kTimeout, "SetStateAsync failed"},
  };
  for (const Case& c : cases) {
    radio.answer = c.s;
    Check(rb::Dispatch(radio, rb::kSetState, {1}, &reply) == rb::kOk, c.what);
    Check(rb::DecodeSwitch(reply, &answer) && answer.access == c.s.access &&
              answer.result == c.s.result && answer.hr == c.s.hr,
          c.what);
    Check(rb::SwitchOutcome(answer) == c.outcome, c.what);
  }

  // Contradictory switch answers are neither sent nor taken.
  const rb::Switch contradictions[] = {
      Answer(2, 1, 0),                            // switched although access was denied
      Answer(1, rb::kNotReached, 0),              // allowed, not switched, no failure
      Answer(rb::kNotReached, rb::kNotReached, 0),  // nothing asked, no failure
      Answer(1, 1, kTimeout),                     // switched and failed
      Answer(2, rb::kNotReached, kTimeout),       // refused and failed
      Answer(4, rb::kNotReached, 0),              // unknown RadioAccessStatus
      Answer(1, 4, 0),
      Answer(-2, rb::kNotReached, kTimeout),
      Answer(1, 1, 1),                            // S_FALSE is not sent
  };
  for (const rb::Switch& c : contradictions) {
    radio.answer = c;
    Check(rb::Dispatch(radio, rb::kSetState, {1}, &reply) == rb::kFailed && reply.empty(),
          "contradictory switch not sent");
    Check(!rb::DecodeSwitch(SwitchBytes(static_cast<uint32_t>(c.access),
                                        static_cast<uint32_t>(c.result),
                                        static_cast<uint32_t>(c.hr)),
                            &answer),
          "contradictory switch refused");
  }
  Check(!rb::DecodeSwitch({}, &answer), "empty switch reply refused");
  std::vector<uint8_t> long_switch = SwitchBytes(1, 1, 0);
  long_switch.push_back(0);
  Check(!rb::DecodeSwitch(long_switch, &answer), "trailing switch byte refused");
  Check(!rb::DecodeSwitch(StateBytes(1, 1, rb::kPathRadios, 1, 0), &answer), "a state is not a switch");
  Check(!rb::DecodeState(SwitchBytes(1, 1, 0), &state), "a switch is not a state");

  // --- kInquiry: BluetoothFindFirstDevice in the host (#951).
  constexpr uint64_t kBuds = 0x00025B00A5A5ull;
  constexpr uint64_t kSpeaker = 0x00025B00B0B0ull;
  constexpr int32_t kNoRadio = static_cast<int32_t>(0x80070490u);  // ERROR_NOT_FOUND
  rb::Inquiry inquiry;
  radio.inquiry.hr = 0;
  radio.inquiry.devices = {Dev(kBuds, 0x240404, true, true, "Galaxy Buds3 Pro (A5A5)"),
                           Dev(kSpeaker, 0x240414, false, false, u8"רמקול")};
  Check(rb::Dispatch(radio, rb::kInquiry, {10}, &reply) == rb::kOk && radio.last_seconds == 10,
        "inquiry reaches the radio with its seconds");
  {
    std::vector<uint8_t> want = InquiryHead(0, 2);
    PutDevice(&want, kBuds, 0x240404, 3, "Galaxy Buds3 Pro (A5A5)");
    PutDevice(&want, kSpeaker, 0x240414, 0, u8"רמקול");
    Check(reply == want, "inquiry wire bytes (big-endian, UTF-8 names)");
  }
  Check(rb::DecodeInquiry(reply, &inquiry) && inquiry.hr == 0 && inquiry.devices.size() == 2 &&
            inquiry.devices[0].address == kBuds && inquiry.devices[0].bonded &&
            inquiry.devices[0].connected && inquiry.devices[0].class_of_device == 0x240404 &&
            inquiry.devices[0].name == "Galaxy Buds3 Pro (A5A5)" && !inquiry.devices[1].bonded &&
            !inquiry.devices[1].connected && inquiry.devices[1].name == u8"רמקול",
        "inquiry decodes");
  radio.inquiry.devices.clear();
  Check(rb::Dispatch(radio, rb::kInquiry, {1}, &reply) == rb::kOk && reply == InquiryHead(0, 0) &&
            rb::DecodeInquiry(reply, &inquiry) && inquiry.devices.empty() && inquiry.hr == 0,
        "none found: S_OK and no devices");
  radio.inquiry.hr = kNoRadio;
  Check(rb::Dispatch(radio, rb::kInquiry, {30}, &reply) == rb::kOk &&
            rb::DecodeInquiry(reply, &inquiry) && inquiry.hr == kNoRadio && inquiry.devices.empty(),
        "a failed inquiry crosses with its HRESULT");
  // Requests: seconds 1..30, exactly one byte.
  const int inquiries = radio.inquiries;
  Check(rb::Dispatch(radio, rb::kInquiry, {}, &reply) == rb::kInvalid, "inquiry without seconds rejected");
  Check(rb::Dispatch(radio, rb::kInquiry, {0}, &reply) == rb::kInvalid, "inquiry of 0 s rejected");
  Check(rb::Dispatch(radio, rb::kInquiry, {31}, &reply) == rb::kInvalid, "inquiry of 31 s rejected");
  Check(rb::Dispatch(radio, rb::kInquiry, {255}, &reply) == rb::kInvalid, "inquiry of 255 s rejected");
  Check(rb::Dispatch(radio, rb::kInquiry, {10, 0}, &reply) == rb::kInvalid, "inquiry trailing byte rejected");
  Check(radio.inquiries == inquiries && reply.empty(), "a rejected inquiry reaches no Windows call");

  // The host never sends a contradictory inquiry; it leaves out what breaks the bounds.
  radio.inquiry.hr = kNoRadio;
  radio.inquiry.devices = {Dev(kBuds, 0, true, true, "")};
  Check(rb::Dispatch(radio, rb::kInquiry, {10}, &reply) == rb::kFailed && reply.empty(),
        "a failure with devices is not sent");
  radio.inquiry.hr = 1;  // S_FALSE
  radio.inquiry.devices.clear();
  Check(rb::Dispatch(radio, rb::kInquiry, {10}, &reply) == rb::kFailed, "S_FALSE is not sent");
  radio.inquiry.hr = 0;
  radio.inquiry.devices = {Dev(0, 0, false, false, "zero"), Dev(rb::kMaxAddress + 1, 0, false, false, "wide"),
                           Dev(kBuds, rb::kMaxClassOfDevice + 1, false, false, "class"),
                           Dev(kSpeaker, 0x240414, false, false, std::string("nul\0name", 8)),
                           Dev(kSpeaker, 0x240414, true, false, "again"),
                           Dev(kBuds, 0x240404, false, true, std::string("\xC0\xAF", 2))};
  Check(rb::Dispatch(radio, rb::kInquiry, {10}, &reply) == rb::kOk &&
            rb::DecodeInquiry(reply, &inquiry) && inquiry.devices.size() == 2 &&
            inquiry.devices[0].address == kSpeaker && inquiry.devices[0].name.empty() &&
            !inquiry.devices[0].bonded && inquiry.devices[1].address == kBuds &&
            inquiry.devices[1].name.empty() && inquiry.devices[1].connected,
        "bad addresses and classes left out, a repeat left out, bad names sent as none");
  radio.inquiry.devices.clear();
  for (uint64_t i = 1; i <= rb::kMaxInquiryDevices + 5; ++i) {
    radio.inquiry.devices.push_back(Dev(i, 0, false, false, "d"));
  }
  Check(rb::Dispatch(radio, rb::kInquiry, {10}, &reply) == rb::kOk &&
            rb::DecodeInquiry(reply, &inquiry) && inquiry.devices.size() == rb::kMaxInquiryDevices,
        "at most 128 devices are sent");
  radio.inquiry.devices.clear();
  const std::string longest(rb::kMaxNameBytes, 'n');
  for (uint64_t i = 1; i <= 100; ++i) radio.inquiry.devices.push_back(Dev(i, 0, false, false, longest));
  Check(rb::Dispatch(radio, rb::kInquiry, {10}, &reply) == rb::kOk &&
            reply.size() <= rb::kMaxInquiryReplyBytes && rb::DecodeInquiry(reply, &inquiry) &&
            inquiry.devices.size() ==
                (rb::kMaxInquiryReplyBytes - rb::kInquiryHeaderBytes) /
                    (rb::kInquiryDeviceBytes + rb::kMaxNameBytes) &&
            inquiry.devices.back().name == longest,
        "at most 64 KiB are sent, whole devices only");
  radio.inquiry.devices = {Dev(kBuds, 0, false, false, std::string(rb::kMaxNameBytes + 1, 'n')),
                           Dev(kSpeaker, 0, false, false, u8"\U0001F3A7 \u05D0")};
  Check(rb::Dispatch(radio, rb::kInquiry, {10}, &reply) == rb::kOk &&
            rb::DecodeInquiry(reply, &inquiry) && inquiry.devices.size() == 2 &&
            inquiry.devices[0].name.empty() && inquiry.devices[1].name == u8"\U0001F3A7 \u05D0",
        "a name past 744 bytes goes as none; 4-byte UTF-8 crosses");

  // The system server takes only a well-formed inquiry, whole.
  inquiry = rb::Inquiry{};
  inquiry.hr = 7;
  const auto refused = [&](const std::vector<uint8_t>& bytes, const char* what) {
    Check(!rb::DecodeInquiry(bytes, &inquiry) && inquiry.hr == 7, what);
  };
  refused({}, "empty inquiry refused");
  refused({0, 0, 0, 0, 0}, "short inquiry header refused");
  refused(InquiryHead(1, 0), "S_FALSE refused");
  {
    std::vector<uint8_t> b = InquiryHead(static_cast<uint32_t>(kNoRadio), 1);
    PutDevice(&b, kBuds, 0, 0, "");
    refused(b, "a failure with devices refused");
  }
  refused(InquiryHead(0, rb::kMaxInquiryDevices + 1), "129 devices refused");
  refused(InquiryHead(0, 1), "a count past the bytes refused");
  {
    std::vector<uint8_t> b = InquiryHead(0, 0);
    b.push_back(0);
    refused(b, "trailing byte refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, kBuds, 0, 0, "x");
    b.push_back('y');
    refused(b, "bytes after the last device refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, 0, 0, 0, "");
    refused(b, "address 0 refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, rb::kMaxAddress + 1, 0, 0, "");
    refused(b, "a 49-bit address refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, kBuds, rb::kMaxClassOfDevice + 1, 0, "");
    refused(b, "a 25-bit class refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, kBuds, 0, 4, "");
    refused(b, "unknown flags refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, kBuds, 0, 0, "abc", 4);
    refused(b, "a name longer than its bytes refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, kBuds, 0, 0, std::string(rb::kMaxNameBytes + 1, 'n'));
    refused(b, "a 745-byte name refused");
  }
  for (const std::string& bad :
       {std::string("\xC0\xAF", 2), std::string("\xED\xA0\x80", 3), std::string("\xF4\x90\x80\x80", 4),
        std::string("\xE0\x80", 2), std::string("\x80", 1), std::string("a\0b", 3),
        std::string("\xF8\x88\x80\x80\x80", 5)}) {
    std::vector<uint8_t> b = InquiryHead(0, 1);
    PutDevice(&b, kBuds, 0, 0, bad);
    refused(b, "a name that is not UTF-8 (overlong, surrogate, past U+10FFFF, cut, NUL) refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 2);
    PutDevice(&b, kBuds, 0, 0, "a");
    PutDevice(&b, kBuds, 0, 1, "b");
    refused(b, "a repeated address refused");
  }
  {
    std::vector<uint8_t> b = InquiryHead(0, 0);
    b.resize(rb::kMaxInquiryReplyBytes + 1, 0);
    refused(b, "a reply past 64 KiB refused");
  }
  refused(StateBytes(1, 1, rb::kPathRadios, 1, 0), "a state is not an inquiry");
  Check(!rb::DecodeState(InquiryHead(0, 0), &state) && !rb::DecodeSwitch(InquiryHead(0, 0), &answer),
        "an inquiry is neither a state nor a switch");

  // The reader never reads past its buffer: each case is a vector of exactly
  // that size, so a read beyond it is also caught by AddressSanitizer
  // (tools/test_bluetooth_radio_broker.py --sanitize).
  {
    const std::vector<uint8_t> none;
    rb::Reader r(none.data(), none.size());
    uint8_t u8 = 7;
    int32_t i32 = 7;
    Check(r.Done() && !r.GetU8(&u8) && u8 == 7 && !r.GetBig32(&i32) && i32 == 7,
          "an empty reader gives nothing");
  }
  {
    const std::vector<uint8_t> three = {0x01, 0x02, 0x03};
    rb::Reader r(three.data(), three.size());
    int32_t i32 = 7;
    uint8_t a = 0, b = 0, c = 0, d = 9;
    Check(!r.GetBig32(&i32) && i32 == 7, "3 bytes are not a 32-bit value");
    Check(r.GetU8(&a) && r.GetU8(&b) && r.GetU8(&c) && a == 1 && b == 2 && c == 3 && r.Done(),
          "a refused read consumes nothing");
    Check(!r.GetU8(&d) && d == 9, "no byte after the end");
  }
  {
    const std::vector<uint8_t> four = {0x80, 0x07, 0x04, 0x8F};
    rb::Reader r(four.data(), four.size());
    int32_t i32 = 0;
    uint8_t u8 = 9;
    Check(r.GetBig32(&i32) && i32 == kNotConnected && r.Done(), "4 bytes are one big-endian value");
    Check(!r.GetU8(&u8) && !r.GetBig32(&i32) && u8 == 9, "nothing after it");
  }
  {
    const std::vector<uint8_t> four = {0x00, 0x01, 0x02, 0x03};
    rb::Reader r(four.data(), four.size());
    uint8_t u8 = 9;
    int32_t i32 = 7;
    Check(r.GetU8(&u8) && u8 == 0 && !r.GetBig32(&i32) && i32 == 7 && !r.Done(),
          "3 bytes left are not a 32-bit value");
  }
  {
    const std::vector<uint8_t> five = {0xAA, 0x00, 0x00, 0x01, 0x00};
    rb::Reader r(five.data(), five.size());
    uint8_t u8 = 0;
    int32_t i32 = 0;
    Check(r.GetU8(&u8) && u8 == 0xAA && r.GetBig32(&i32) && i32 == 256 && r.Done(),
          "a byte, then 4 bytes");
  }

  // Frame limits.
  Check(rb::kStateReplyBytes <= rb::kMaxReplyPayload && rb::kSwitchReplyBytes <= rb::kMaxReplyPayload &&
            rb::kMaxInquiryReplyBytes <= rb::kMaxReplyPayload,
        "replies fit the limit");
  Check(rb::kInquiryHeaderBytes + rb::kInquiryDeviceBytes + rb::kMaxNameBytes <= rb::kMaxInquiryReplyBytes,
        "one device with the longest name always fits");
  Check(rb::kMaxRequestPayload == rb::kRfcommListenHeaderBytes + rb::kMaxServiceNameBytes &&
            rb::kRfcommConnectBytes <= rb::kMaxRequestPayload,
        "requests carry at most a listener's request with the longest name");

  // --- RFCOMM requests (#966): taken by the host's loop, never by Dispatch.
  for (uint32_t op : {rb::kRfcommConnect, rb::kRfcommListen}) {
    Check(rb::Dispatch(radio, op, {}, &reply) == rb::kInvalid && reply.empty(),
          "Dispatch takes no RFCOMM request");
  }
  {
    rb::Uuid spp = {0x00, 0x00, 0x11, 0x01, 0x00, 0x00, 0x10, 0x00,
                    0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB};
    rb::RfcommConnect c;
    c.address = 0x0011223344AAull;
    c.uuid = spp;
    c.channel = 0;
    c.secure = true;
    std::vector<uint8_t> bytes;
    Check(rb::EncodeRfcommConnect(c, &bytes) && bytes.size() == rb::kRfcommConnectBytes, "connect encodes");
    std::vector<uint8_t> expected = {0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44, 0xAA};
    expected.insert(expected.end(), spp.begin(), spp.end());
    expected.push_back(0);
    expected.push_back(1);
    Check(bytes == expected, "connect wire bytes: address (big-endian), UUID, channel, secure");
    rb::RfcommConnect d;
    Check(rb::DecodeRfcommConnect(bytes, &d) && d.address == c.address && d.uuid == spp &&
              d.channel == 0 && d.secure,
          "connect decodes");
    for (uint8_t channel : {1, 30}) {
      c.channel = channel;
      Check(rb::EncodeRfcommConnect(c, &bytes) && rb::DecodeRfcommConnect(bytes, &d) &&
                d.channel == channel,
            "a channel 1..30 round-trips");
    }
    c.channel = 31;
    Check(!rb::EncodeRfcommConnect(c, &bytes) && bytes.empty(), "channel 31 is not sent");
    c.channel = 3;
    for (uint64_t address : {uint64_t{0}, rb::kMaxAddress + 1}) {
      c.address = address;
      Check(!rb::EncodeRfcommConnect(c, &bytes), "an address of 0 or past 48 bits is not sent");
    }
    c.address = 0x0011223344AAull;
    Check(rb::EncodeRfcommConnect(c, &bytes), "a valid connect again");
    std::vector<uint8_t> bad = bytes;
    bad[rb::kRfcommConnectBytes - 1] = 2;
    Check(!rb::DecodeRfcommConnect(bad, &d), "secure is 0 or 1");
    bad = bytes;
    bad[rb::kRfcommConnectBytes - 2] = 31;
    Check(!rb::DecodeRfcommConnect(bad, &d), "a channel past 30 is refused");
    bad = bytes;
    for (int i = 0; i < 8; ++i) bad[i] = 0;
    Check(!rb::DecodeRfcommConnect(bad, &d), "address 0 is refused");
    bad = bytes;
    bad[1] = 1;
    Check(!rb::DecodeRfcommConnect(bad, &d), "an address past 48 bits is refused");
    bad = bytes;
    bad.pop_back();
    Check(!rb::DecodeRfcommConnect(bad, &d), "a short connect is refused");
    bad = bytes;
    bad.push_back(0);
    Check(!rb::DecodeRfcommConnect(bad, &d), "a long connect is refused");
  }
  {
    rb::RfcommListen l;
    l.secure = false;
    l.uuid[15] = 7;
    l.name = "Chat \xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d";
    std::vector<uint8_t> bytes;
    Check(rb::EncodeRfcommListen(l, &bytes) &&
              bytes.size() == rb::kRfcommListenHeaderBytes + l.name.size() && bytes[0] == 0 &&
              bytes[16] == 7 && bytes[17] == 0 && bytes[18] == l.name.size(),
          "listen encodes: secure, UUID, the name's length (big-endian) and the name");
    rb::RfcommListen m;
    Check(rb::DecodeRfcommListen(bytes, &m) && !m.secure && m.uuid == l.uuid && m.name == l.name,
          "listen decodes");
    l.name.clear();
    Check(rb::EncodeRfcommListen(l, &bytes) && rb::DecodeRfcommListen(bytes, &m) && m.name.empty(),
          "an empty name");
    l.name.assign(rb::kMaxServiceNameBytes, 'n');
    Check(rb::EncodeRfcommListen(l, &bytes) && rb::DecodeRfcommListen(bytes, &m) &&
              m.name.size() == rb::kMaxServiceNameBytes && bytes.size() == rb::kMaxRequestPayload,
          "the longest name");
    l.name.push_back('n');
    Check(!rb::EncodeRfcommListen(l, &bytes) && bytes.empty(), "a longer name is not sent");
    for (const char* name : {"a\0b", "\xc0\x80", "\xed\xa0\x80", "\xff"}) {
      l.name.assign(name, name[0] == 'a' ? 3 : std::char_traits<char>::length(name));
      Check(!rb::EncodeRfcommListen(l, &bytes), "a name that is not UTF-8 without NUL is not sent");
    }
    l.name = "ok";
    Check(rb::EncodeRfcommListen(l, &bytes), "a valid listen again");
    std::vector<uint8_t> bad = bytes;
    bad[0] = 2;
    Check(!rb::DecodeRfcommListen(bad, &m), "secure is 0 or 1");
    bad = bytes;
    bad[18] = 3;
    Check(!rb::DecodeRfcommListen(bad, &m), "a name longer than its bytes is refused");
    bad = bytes;
    bad.push_back('x');
    Check(!rb::DecodeRfcommListen(bad, &m), "bytes after the name are refused");
    bad = bytes;
    bad[19] = 0;
    Check(!rb::DecodeRfcommListen(bad, &m), "a NUL in the name is refused");
    bad.assign(bytes.begin(), bytes.begin() + 18);
    Check(!rb::DecodeRfcommListen(bad, &m), "a short listen is refused");
    bad.assign(rb::kRfcommListenHeaderBytes, 0);
    bad[17] = 0x03;
    bad[18] = 0x01;  // 769 bytes
    bad.resize(rb::kRfcommListenHeaderBytes + 769, 'n');
    Check(!rb::DecodeRfcommListen(bad, &m), "a name past the limit is refused");
  }
  {
    std::vector<uint8_t> bytes;
    rb::RfcommAnswer a;
    a.hr = 0;
    a.channel = 5;
    Check(rb::EncodeRfcommAnswer(a, &bytes) && bytes == std::vector<uint8_t>({0, 0, 0, 0, 0, 5}),
          "an answer: S_OK, no step, the channel");
    rb::RfcommAnswer b;
    Check(rb::DecodeRfcommAnswer(bytes, &b) && b.hr == 0 && b.channel == 5 && b.step == 0,
          "it decodes");
    a.hr = static_cast<int32_t>(0x8007271Du);  // HRESULT_FROM_WIN32(WSAEACCES)
    a.step = rb::kStepBind;
    a.channel = 0;
    Check(rb::EncodeRfcommAnswer(a, &bytes) && rb::DecodeRfcommAnswer(bytes, &b) &&
              b.hr == a.hr && b.step == rb::kStepBind && b.channel == 0,
          "a failure with its step");
    a.hr = 0;
    a.step = rb::kStepNone;
    a.channel = 0;
    Check(rb::EncodeRfcommAnswer(a, &bytes) && rb::DecodeRfcommAnswer(bytes, &b) && b.hr == 0 &&
              b.channel == 0,
          "S_OK without a channel: a connection whose channel Windows did not tell");
    a.hr = static_cast<int32_t>(0x8007271Du);
    a.step = rb::kStepBind;
    const struct {
      int32_t hr;
      uint8_t step, channel;
    } invalid[] = {
        {0, 0, 31}, {0, rb::kStepBind, 5}, {a.hr, rb::kStepNone, 0},
        {a.hr, rb::kStepBind, 1}, {a.hr, rb::kStepHost, 0}, {1, 0, 5}, {1, rb::kStepBind, 0},
    };
    for (const auto& v : invalid) {
      rb::RfcommAnswer c;
      c.hr = v.hr;
      c.step = v.step;
      c.channel = v.channel;
      Check(!rb::EncodeRfcommAnswer(c, &bytes) && bytes.empty(), "a contradictory answer is not sent");
      std::vector<uint8_t> raw;
      rb::PutBig32(&raw, static_cast<uint32_t>(v.hr));
      raw.push_back(v.step);
      raw.push_back(v.channel);
      Check(!rb::DecodeRfcommAnswer(raw, &b), "nor taken");
    }
    Check(!rb::DecodeRfcommAnswer({0, 0, 0, 0, 0}, &b), "a short answer is refused");
    Check(!rb::DecodeRfcommAnswer({0, 0, 0, 0, 0, 5, 0}, &b), "a long answer is refused");
    Check(std::string(rb::RfcommStepName(rb::kStepBind)) == "bind" &&
              std::string(rb::RfcommStepName(rb::kStepRegister)) == "WSASetService" &&
              std::string(rb::RfcommStepName(rb::kStepHost)) == "media host" &&
              std::string(rb::RfcommStepName(200)) == "none",
          "step names for the log");
  }

  // --- kBonded: the paired devices, listed in the host (#1026).
  {
    constexpr uint64_t kPods = 0x00A1B2C3D4E5ull;
    constexpr uint64_t kBand = 0x00C0FFEE0001ull;
    const rb::Uuid a2dp = ShortUuid(0x110B), hfp = ShortUuid(0x111E), spp = ShortUuid(0x1101);
    rb::BondedList list;
    radio.bonded.hr = 0;
    radio.bonded.devices = {Pair(kPods, rb::kKindClassic | rb::kKindLowEnergy, 0, 0x240418, true,
                                 "AirPods Pro", {a2dp, hfp}),
                            Pair(kBand, rb::kKindLowEnergy, 1, 0, false, u8"צמיד")};
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk && radio.listings == 1,
          "the paired devices are listed in the host");
    {
      std::vector<uint8_t> want = InquiryHead(0, 2);
      PutPaired(&want, kPods, 3, 0, 0x240418, 1, "AirPods Pro", {a2dp, hfp});
      PutPaired(&want, kBand, 2, 1, 0, 0, u8"צמיד", {});
      Check(reply == want, "paired devices' wire bytes (big-endian, UTF-8 names, UUIDs in text order)");
    }
    Check(rb::DecodeBonded(reply, &list) && list.hr == 0 && list.devices.size() == 2 &&
              list.devices[0].address == kPods && list.devices[0].kind == 3 &&
              list.devices[0].address_type == 0 && list.devices[0].class_of_device == 0x240418 &&
              list.devices[0].connected && list.devices[0].name == "AirPods Pro" &&
              list.devices[0].uuids == std::vector<rb::Uuid>{a2dp, hfp} &&
              list.devices[1].kind == rb::kKindLowEnergy && list.devices[1].address_type == 1 &&
              !list.devices[1].connected && list.devices[1].uuids.empty() &&
              list.devices[1].name == u8"צמיד",
          "paired devices decode");
    radio.bonded.devices.clear();
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk && reply == InquiryHead(0, 0) &&
              rb::DecodeBonded(reply, &list) && list.devices.empty(),
          "none paired: S_OK and no devices");
    radio.bonded.hr = static_cast<int32_t>(0x80070005u);
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk && rb::DecodeBonded(reply, &list) &&
              list.hr == static_cast<int32_t>(0x80070005u) && list.devices.empty(),
          "a listing that failed crosses with its HRESULT");
    const int listings = radio.listings;
    Check(rb::Dispatch(radio, rb::kBonded, {0}, &reply) == rb::kInvalid && reply.empty() &&
              radio.listings == listings,
          "a paired devices' request with a payload is rejected before Windows");

    // The host never sends a contradictory list; it leaves out what breaks the bounds.
    radio.bonded.devices = {Pair(kPods, 1, 0, 0, false, "")};
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kFailed && reply.empty(),
          "a failure with devices is not sent");
    radio.bonded.hr = 1;
    radio.bonded.devices.clear();
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kFailed, "S_FALSE is not sent");
    radio.bonded.hr = 0;
    std::vector<rb::Uuid> many;
    for (uint16_t i = 0; i < rb::kMaxDeviceUuids + 3; ++i) many.push_back(ShortUuid(static_cast<uint16_t>(0x2000 + i)));
    radio.bonded.devices = {Pair(0, 1, 0, 0, false, "zero"), Pair(rb::kMaxAddress + 1, 1, 0, 0, false, "wide"),
                            Pair(kPods, 0, 0, 0, false, "no kind"), Pair(kPods, 4, 0, 0, false, "kind 4"),
                            Pair(kPods, 2, 2, 0, false, "type 2"),
                            Pair(kPods, 1, 0, rb::kMaxClassOfDevice + 1, false, "class"),
                            Pair(kBand, 2, 1, 0, false, std::string("\xC0\xAF", 2), {spp, spp, a2dp}),
                            Pair(kBand, 1, 0, 0, true, "again"),
                            Pair(kPods, 1, 0, 0x240404, false, "many", many)};
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk && rb::DecodeBonded(reply, &list) &&
              list.devices.size() == 2 && list.devices[0].address == kBand &&
              list.devices[0].name.empty() &&
              list.devices[0].uuids == std::vector<rb::Uuid>{spp, a2dp} &&
              list.devices[1].address == kPods &&
              list.devices[1].uuids.size() == rb::kMaxDeviceUuids &&
              list.devices[1].uuids.front() == many.front() &&
              list.devices[1].uuids.back() == many[rb::kMaxDeviceUuids - 1],
          "bad addresses, kinds, types and classes left out, a repeat left out, a bad name as "
          "none, repeated UUIDs and those past 256 left out");
    Check(rb::kMaxBondedDevices == 1024 && rb::kMaxDeviceUuids == 256,
          "the paired devices' bounds are BluetoothManagerService's (MAX_BONDED_DEVICES 1024, "
          "MAX_DEVICE_UUIDS 256)");
    // A listing a bound would cut is no listing: a part of it read as all of it would
    // unpair the rest (#1026).
    const auto cut = [&](const char* what) {
      Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk && reply == InquiryHead(0x800700EAu, 0) &&
                rb::DecodeBonded(reply, &list) && list.hr == rb::kListingCut && list.devices.empty(),
            what);
    };
    radio.bonded.devices.clear();
    for (uint64_t i = 1; i <= rb::kMaxBondedDevices; ++i)
      radio.bonded.devices.push_back(Pair(i, 1, 0, 0, false, "d"));
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk && rb::DecodeBonded(reply, &list) &&
              list.hr == 0 && list.devices.size() == rb::kMaxBondedDevices,
          "1024 paired devices are sent whole");
    radio.bonded.devices.push_back(Pair(rb::kMaxBondedDevices + 1, 1, 0, 0, false, "d"));
    cut("1025 paired devices go as ERROR_MORE_DATA with none, never as the first 1024");
    radio.bonded.devices.back() = Pair(1, 1, 0, 0, false, "again");
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk && rb::DecodeBonded(reply, &list) &&
              list.hr == 0 && list.devices.size() == rb::kMaxBondedDevices,
          "a repeat past 1024 is left out, not counted as a cut");
    radio.bonded.devices.clear();
    const std::string longest(rb::kMaxNameBytes, 'n');
    std::vector<rb::Uuid> full(many.begin(), many.begin() + rb::kMaxDeviceUuids);
    const size_t device_bytes = rb::kBondedDeviceBytes + rb::kMaxNameBytes + 2 + 16 * rb::kMaxDeviceUuids;
    const size_t fit = (rb::kMaxBondedReplyBytes - rb::kBondedHeaderBytes) / device_bytes;
    for (uint64_t i = 1; i <= fit; ++i) radio.bonded.devices.push_back(Pair(i, 1, 0, 0, false, longest, full));
    Check(rb::Dispatch(radio, rb::kBonded, {}, &reply) == rb::kOk &&
              reply.size() <= rb::kMaxBondedReplyBytes && rb::DecodeBonded(reply, &list) &&
              list.hr == 0 && list.devices.size() == fit &&
              list.devices.back().name == longest && list.devices.back().uuids == full,
          "the largest devices that fit 256 KiB are sent whole");
    radio.bonded.devices.push_back(Pair(fit + 1, 1, 0, 0, false, longest, full));
    cut("a listing past 256 KiB goes as ERROR_MORE_DATA with none, never cut");

    // The system server takes only a well-formed list, whole.
    list = rb::BondedList{};
    list.hr = 7;
    const auto refused = [&](const std::vector<uint8_t>& bytes, const char* what) {
      Check(!rb::DecodeBonded(bytes, &list) && list.hr == 7, what);
    };
    const auto one = [&](uint64_t address, uint8_t kind, uint8_t type, uint32_t cod, uint8_t flags,
                         const std::string& name, const std::vector<rb::Uuid>& uuids, int count = -1) {
      std::vector<uint8_t> b = InquiryHead(0, 1);
      PutPaired(&b, address, kind, type, cod, flags, name, uuids, count);
      return b;
    };
    refused({}, "empty list refused");
    refused({0, 0, 0, 0, 0}, "short header refused");
    refused(InquiryHead(1, 0), "S_FALSE refused");
    {
      std::vector<uint8_t> b = InquiryHead(0x80070005u, 1);
      PutPaired(&b, kPods, 1, 0, 0, 0, "", {});
      refused(b, "a failure with devices refused");
    }
    refused(InquiryHead(0, rb::kMaxBondedDevices + 1), "1025 devices refused");
    {
      // 1025 well-formed devices, each within every other bound: the count alone refuses it.
      std::vector<uint8_t> b = InquiryHead(0, rb::kMaxBondedDevices + 1);
      for (uint64_t i = 1; i <= rb::kMaxBondedDevices + 1; ++i) PutPaired(&b, i, 1, 0, 0, 0, "", {});
      refused(b, "1025 well-formed devices refused whole");
      std::vector<uint8_t> ok = InquiryHead(0, rb::kMaxBondedDevices);
      for (uint64_t i = 1; i <= rb::kMaxBondedDevices; ++i) PutPaired(&ok, i, 1, 0, 0, 0, "", {});
      Check(rb::DecodeBonded(ok, &list) && list.devices.size() == rb::kMaxBondedDevices,
            "1024 well-formed devices taken");
      list = rb::BondedList{};
      list.hr = 7;
    }
    refused(InquiryHead(0, 1), "a count past the bytes refused");
    refused(one(0, 1, 0, 0, 0, "", {}), "address 0 refused");
    refused(one(rb::kMaxAddress + 1, 1, 0, 0, 0, "", {}), "a 49-bit address refused");
    refused(one(kPods, 0, 0, 0, 0, "", {}), "kind 0 refused");
    refused(one(kPods, 4, 0, 0, 0, "", {}), "kind 4 refused");
    refused(one(kPods, 2, 2, 0, 0, "", {}), "address type 2 refused");
    refused(one(kPods, 1, 0, rb::kMaxClassOfDevice + 1, 0, "", {}), "a 25-bit class refused");
    refused(one(kPods, 1, 0, 0, 2, "", {}), "unknown flags refused");
    refused(one(kPods, 1, 0, 0, 0, std::string("\xED\xA0\x80", 3), {}), "a name that is not UTF-8 refused");
    refused(one(kPods, 1, 0, 0, 0, std::string(rb::kMaxNameBytes + 1, 'n'), {}), "a 745-byte name refused");
    refused(one(kPods, 1, 0, 0, 0, "", {a2dp, a2dp}), "a repeated UUID refused");
    refused(one(kPods, 1, 0, 0, 0, "", {a2dp}, 2), "a UUID count past the bytes refused");
    {
      std::vector<rb::Uuid> over(many.begin(), many.begin() + rb::kMaxDeviceUuids + 1);
      refused(one(kPods, 1, 0, 0, 0, "", over), "257 UUIDs refused");
    }
    {
      std::vector<uint8_t> b = one(kPods, 1, 0, 0, 0, "x", {});
      b.push_back(0);
      refused(b, "bytes after the last device refused");
    }
    {
      std::vector<uint8_t> b = InquiryHead(0, 2);
      PutPaired(&b, kPods, 1, 0, 0, 0, "a", {});
      PutPaired(&b, kPods, 2, 0, 0, 0, "b", {});
      refused(b, "a repeated address refused");
    }
    std::vector<uint8_t> big(rb::kMaxBondedReplyBytes + 1, 0);
    refused(big, "a list past 256 KiB refused");
  }

  // --- kWaitChange / kWaitCancel: a wait for a change Windows announces (#1026).
  {
    std::vector<uint8_t> bytes;
    uint32_t ms = 0;
    rb::EncodeWaitChange(10000, &bytes);
    Check(bytes == Big32(10000) && rb::DecodeWaitChange(bytes, &ms) && ms == 10000, "a 10 s wait's request");
    rb::EncodeWaitChange(0, &bytes);
    Check(rb::DecodeWaitChange(bytes, &ms) && ms == 1, "a wait of 0 is sent as 1 ms");
    rb::EncodeWaitChange(rb::kMaxChangeWaitMs + 1, &bytes);
    Check(rb::DecodeWaitChange(bytes, &ms) && ms == rb::kMaxChangeWaitMs, "a longer wait is sent as 15 s");
    ms = 7;
    Check(!rb::DecodeWaitChange(Big32(0), &ms) && !rb::DecodeWaitChange(Big32(rb::kMaxChangeWaitMs + 1), &ms) &&
              !rb::DecodeWaitChange({0, 0, 1}, &ms) && !rb::DecodeWaitChange({0, 0, 0, 1, 0}, &ms) &&
              !rb::DecodeWaitChange(Big32(0xFFFFFFFFu), &ms) && ms == 7,
          "a wait of 0, past 15 s or of another size is refused");
    bool changed = false;
    rb::EncodeWaitChangeAnswer(true, &bytes);
    Check(bytes == std::vector<uint8_t>{1} && rb::DecodeWaitChangeAnswer(bytes, &changed) && changed,
          "a change's answer");
    rb::EncodeWaitChangeAnswer(false, &bytes);
    Check(bytes == std::vector<uint8_t>{0} && rb::DecodeWaitChangeAnswer(bytes, &changed) && !changed,
          "a time-out's answer");
    changed = true;
    Check(!rb::DecodeWaitChangeAnswer({}, &changed) && !rb::DecodeWaitChangeAnswer({2}, &changed) &&
              !rb::DecodeWaitChangeAnswer({0, 0}, &changed) && changed,
          "an answer other than one byte 0 or 1 is refused");
    const int gets = radio.gets, listings = radio.listings;
    Check(rb::Dispatch(radio, rb::kWaitChange, Big32(1000), &reply) == rb::kInvalid && reply.empty() &&
              rb::Dispatch(radio, rb::kWaitCancel, {}, &reply) == rb::kInvalid && reply.empty() &&
              radio.gets == gets && radio.listings == listings,
          "kWaitChange and kWaitCancel are the host loop's, not requests of Dispatch");
  }

  // --- kLeScan: an LE scan's watcher in the host (#1026): request and answer.
  {
    std::vector<uint8_t> bytes;
    bool active = false;
    rb::EncodeLeScan(true, &bytes);
    Check(bytes == std::vector<uint8_t>{1} && rb::DecodeLeScan(bytes, &active) && active, "active scan request");
    rb::EncodeLeScan(false, &bytes);
    Check(bytes == std::vector<uint8_t>{0} && rb::DecodeLeScan(bytes, &active) && !active, "passive scan request");
    Check(!rb::DecodeLeScan({}, &active) && !rb::DecodeLeScan({2}, &active) &&
              !rb::DecodeLeScan({1, 0}, &active),
          "a scan request other than one byte 0 or 1 is refused");
    int32_t hr = 7;
    Check(rb::EncodeLeScanAnswer(0, &bytes) && bytes == Big32(0) && rb::DecodeLeScanAnswer(bytes, &hr) && hr == 0,
          "a started watcher's answer");
    Check(rb::EncodeLeScanAnswer(static_cast<int32_t>(0x800710DFu), &bytes) &&
              rb::DecodeLeScanAnswer(bytes, &hr) && hr == static_cast<int32_t>(0x800710DFu),
          "a watcher that did not start: its failure crosses");
    hr = 7;
    Check(!rb::EncodeLeScanAnswer(1, &bytes) && bytes.empty() && !rb::DecodeLeScanAnswer(Big32(1), &hr) &&
              !rb::DecodeLeScanAnswer({0, 0, 0}, &hr) && !rb::DecodeLeScanAnswer({0, 0, 0, 0, 0}, &hr) &&
              hr == 7,
          "another success code, or an answer of another size, is neither sent nor taken");
    const int gets = radio.gets, listings = radio.listings;
    Check(rb::Dispatch(radio, rb::kLeScan, {1}, &reply) == rb::kInvalid && reply.empty() &&
              radio.gets == gets && radio.listings == listings,
          "kLeScan is the host loop's, not a request of Dispatch");
  }

  std::printf("bluetooth radio broker wire: %d checks passed\n", checks);
  return 0;
}
