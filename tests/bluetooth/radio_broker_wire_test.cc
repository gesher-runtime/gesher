/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's Bluetooth radio broker protocol
// (compat/devices/brokered_bluetooth_radio_wire.h) on the build host: the
// host's dispatch and request checks, its refusal to send a malformed
// answer, the system server's checks of each reply, and the switch's
// outcome. Run by tools/test_bluetooth_radio_broker.py.
#include "brokered_bluetooth_radio_wire.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
  int gets = 0, sets = 0;
  bool last_on = false;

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
  Check(rb::Dispatch(radio, 3, {}, &reply) == rb::kInvalid, "op 3 rejected");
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
  Check(rb::kStateReplyBytes <= rb::kMaxReplyPayload && rb::kSwitchReplyBytes <= rb::kMaxReplyPayload,
        "replies fit the limit");
  Check(rb::kMaxRequestPayload == 1, "requests carry at most the switch's flag");

  std::printf("bluetooth radio broker wire: %d checks passed\n", checks);
  return 0;
}
