/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
#include "brokered_wifi_wire.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace wb = gesher::net::wifi_broker;

namespace {

int checks = 0;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    std::exit(1);
  }
  ++checks;
}

struct FakeBackend final : wb::Backend {
  std::string hardware_reply = "hw\t1\ncap\t128\t1\t2\n";
  std::string snapshot_reply = "ok\t1\n";
  bool last_scan = false;
  uint32_t last_poll_ms = 0;
  bool watch_ok = true;
  uint32_t watch_bits = 5;
  int32_t last_if = 0;
  std::u16string last_xml, last_profile, last_remove, last_restore, last_prefix;
  bool last_has_bssid = false, last_has_remove = false, last_has_restore = false, last_has_xml = false;
  std::array<uint8_t, 6> last_bssid{};
  uint32_t last_timeout_ms = 0;
  int32_t connect_result = -1;
  bool disconnect_ok = true, store_ok = true, list_ok = true;
  std::u16string current_name = u"MyNet";
  std::u16string list_reply = u"6\t1\tGesher-1\n";

  std::string Hardware() override { return hardware_reply; }
  std::string Snapshot(bool scan) override {
    last_scan = scan;
    return snapshot_reply;
  }
  bool WatchWait(uint32_t poll_ms, uint32_t* bits) override {
    last_poll_ms = poll_ms;
    *bits = watch_bits;
    return watch_ok;
  }
  int32_t Connect(int32_t if_index, const std::u16string& xml,
                  const std::u16string& profile, bool has_bssid,
                  const uint8_t* bssid, uint32_t timeout_ms) override {
    last_if = if_index;
    last_xml = xml;
    last_profile = profile;
    last_has_bssid = has_bssid;
    if (has_bssid && bssid) {
      for (size_t i = 0; i < 6; ++i) last_bssid[i] = bssid[i];
    }
    last_timeout_ms = timeout_ms;
    return connect_result;
  }
  bool Disconnect(int32_t if_index, bool has_remove,
                  const std::u16string& remove, bool has_restore,
                  const std::u16string& restore) override {
    last_if = if_index;
    last_has_remove = has_remove;
    last_remove = remove;
    last_has_restore = has_restore;
    last_restore = restore;
    return disconnect_ok;
  }
  bool StoreProfile(int32_t if_index, bool has_xml,
                    const std::u16string& xml,
                    const std::u16string& profile) override {
    last_if = if_index;
    last_has_xml = has_xml;
    last_xml = xml;
    last_profile = profile;
    return store_ok;
  }
  std::u16string CurrentProfile(int32_t if_index) override {
    last_if = if_index;
    return current_name;
  }
  bool InterfaceProfiles(const std::u16string& prefix,
                         std::u16string* out) override {
    last_prefix = prefix;
    *out = list_reply;
    return list_ok;
  }
};

std::u16string ReadOptStr(const std::vector<uint8_t>& reply, bool* present) {
  wb::Reader reader(reply.data(), reply.size());
  std::u16string value;
  Check(reader.GetOptStr16(present, &value, 1024) && reader.Done(), "opt str reply framing");
  return value;
}

const std::u16string kTestXml =
    u"<?xml version=\"1.0\"?>\n<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">"
    u"<name>Gesher-test</name><SSIDConfig><SSID><name>Other</name></SSID></SSIDConfig>"
    u"<MSM><security><sharedKey><keyMaterial>a&amp;b</keyMaterial></sharedKey></security></MSM></WLANProfile>";

std::vector<uint8_t> ConnectRequest(const std::u16string& xml, const std::u16string& profile) {
  std::vector<uint8_t> req;
  wb::PutBig32(&req, 6);
  wb::PutStr16(&req, xml, wb::kMaxXmlChars);
  wb::PutStr16(&req, profile, wb::kMaxProfileChars);
  wb::PutU8(&req, 0);
  wb::PutBig32(&req, 1000);
  return req;
}

std::vector<uint8_t> StoreRequest(bool has_xml, const std::u16string& xml, const std::u16string& profile) {
  std::vector<uint8_t> req;
  wb::PutBig32(&req, 6);
  wb::PutOptStr16(&req, has_xml, xml, wb::kMaxXmlChars);
  wb::PutStr16(&req, profile, wb::kMaxProfileChars);
  return req;
}

uint32_t ReadU32(const std::vector<uint8_t>& reply) {
  wb::Reader reader(reply.data(), reply.size());
  uint32_t value = 0;
  Check(reader.GetBig32(&value) && reader.Done(), "u32 reply framing");
  return value;
}

}  // namespace

int main() {
  FakeBackend backend;
  std::vector<uint8_t> req, reply;

  // kHardware
  Check(wb::Dispatch(backend, wb::kHardware, {}, &reply) == wb::kOk, "hardware ok");
  Check(std::string(reply.begin(), reply.end()) == backend.hardware_reply, "hardware body");
  Check(wb::Dispatch(backend, wb::kHardware, {0}, &reply) == wb::kInvalid, "hardware trailing rejected");
  backend.hardware_reply.clear();
  Check(wb::Dispatch(backend, wb::kHardware, {}, &reply) == wb::kOk && reply.empty(), "hardware empty ok");

  // kSnapshot
  Check(wb::Dispatch(backend, wb::kSnapshot, {0}, &reply) == wb::kOk && !backend.last_scan, "snapshot scan=0");
  Check(wb::Dispatch(backend, wb::kSnapshot, {1}, &reply) == wb::kOk && backend.last_scan, "snapshot scan=1");
  Check(std::string(reply.begin(), reply.end()) == backend.snapshot_reply, "snapshot body");
  Check(wb::Dispatch(backend, wb::kSnapshot, {2}, &reply) == wb::kInvalid, "snapshot bad flag");
  Check(wb::Dispatch(backend, wb::kSnapshot, {}, &reply) == wb::kInvalid, "snapshot short");
  Check(wb::Dispatch(backend, wb::kSnapshot, {0, 0}, &reply) == wb::kInvalid, "snapshot trailing");

  // kWatchWait
  req.clear();
  wb::PutBig32(&req, 30000);
  Check(wb::Dispatch(backend, wb::kWatchWait, req, &reply) == wb::kOk, "watch ok");
  Check(backend.last_poll_ms == 30000 && ReadU32(reply) == 5, "watch payload");
  backend.watch_ok = false;
  Check(wb::Dispatch(backend, wb::kWatchWait, req, &reply) == wb::kFailed, "watch ended fails");
  req.clear();
  wb::PutBig32(&req, 0);
  Check(wb::Dispatch(backend, wb::kWatchWait, req, &reply) == wb::kInvalid, "watch zero poll");
  req.clear();
  wb::PutBig32(&req, wb::kMaxPollMs + 1);
  Check(wb::Dispatch(backend, wb::kWatchWait, req, &reply) == wb::kInvalid, "watch oversized poll");

  // kConnect (with and without BSSID)
  req.clear();
  wb::PutBig32(&req, 6);
  Check(wb::PutStr16(&req, kTestXml, wb::kMaxXmlChars), "encode xml");
  Check(wb::PutStr16(&req, u"Gesher-test", wb::kMaxProfileChars), "encode profile");
  wb::PutU8(&req, 1);
  for (uint8_t b : {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff}) req.push_back(b);
  wb::PutBig32(&req, 30000);
  Check(wb::Dispatch(backend, wb::kConnect, req, &reply) == wb::kOk, "connect ok");
  Check(static_cast<int32_t>(ReadU32(reply)) == -1 && backend.last_if == 6 &&
            backend.last_xml == kTestXml && backend.last_profile == u"Gesher-test" &&
            backend.last_has_bssid && backend.last_bssid[0] == 0xaa &&
            backend.last_bssid[5] == 0xff && backend.last_timeout_ms == 30000,
        "connect fields");
  req.clear();
  wb::PutBig32(&req, 0);
  wb::PutStr16(&req, u"<x/>", wb::kMaxXmlChars);
  wb::PutStr16(&req, u"p", wb::kMaxProfileChars);
  wb::PutU8(&req, 0);
  wb::PutBig32(&req, 1000);
  Check(wb::Dispatch(backend, wb::kConnect, req, &reply) == wb::kInvalid, "connect invalid if_index");

  // Embedded NUL rejection
  req.clear();
  wb::PutBig32(&req, 6);
  wb::PutBig32(&req, 2);
  req.insert(req.end(), {0, 'a', 0, 0});
  wb::PutStr16(&req, u"p", wb::kMaxProfileChars);
  wb::PutU8(&req, 0);
  wb::PutBig32(&req, 1000);
  Check(wb::Dispatch(backend, wb::kConnect, req, &reply) == wb::kInvalid, "connect rejects embedded NUL");

  // kDisconnect
  req.clear();
  wb::PutBig32(&req, 6);
  Check(wb::PutOptStr16(&req, true, u"Gesher-tmp", wb::kMaxProfileChars), "encode remove");
  Check(wb::PutOptStr16(&req, false, u"", wb::kMaxProfileChars), "encode null restore");
  Check(wb::Dispatch(backend, wb::kDisconnect, req, &reply) == wb::kOk &&
            reply.size() == 1 && reply[0] == 1 &&
            backend.last_has_remove && backend.last_remove == u"Gesher-tmp" &&
            !backend.last_has_restore,
        "disconnect fields");
  req.clear();
  wb::PutBig32(&req, 6);
  Check(wb::PutOptStr16(&req, true, u"", wb::kMaxProfileChars), "encode empty remove");
  Check(wb::PutOptStr16(&req, false, u"", wb::kMaxProfileChars), "encode null restore");
  Check(wb::Dispatch(backend, wb::kDisconnect, req, &reply) == wb::kInvalid, "disconnect empty remove rejected");

  // kStoreProfile (store and delete)
  req.clear();
  wb::PutBig32(&req, 6);
  Check(wb::PutOptStr16(&req, true, u"<WLANProfile><name>Gesher-s1</name></WLANProfile>",
                        wb::kMaxXmlChars), "encode xml");
  Check(wb::PutStr16(&req, u"Gesher-s1", wb::kMaxProfileChars), "encode profile");
  Check(wb::Dispatch(backend, wb::kStoreProfile, req, &reply) == wb::kOk &&
            reply.size() == 1 && reply[0] == 1 && backend.last_has_xml,
        "store profile");
  req.clear();
  wb::PutBig32(&req, 6);
  Check(wb::PutOptStr16(&req, false, u"", wb::kMaxXmlChars), "encode delete");
  Check(wb::PutStr16(&req, u"Gesher-s1", wb::kMaxProfileChars), "encode profile");
  Check(wb::Dispatch(backend, wb::kStoreProfile, req, &reply) == wb::kOk &&
            reply.size() == 1 && reply[0] == 1 && !backend.last_has_xml,
        "delete profile");

  // The host only touches Gesher's own profiles, named as their XML says.
  std::vector<uint8_t> refused = {0xfe};
  backend.last_profile.clear();
  const std::u16string user_xml = u"<WLANProfile><name>HomeNet</name></WLANProfile>";
  reply = refused;
  Check(wb::Dispatch(backend, wb::kConnect, ConnectRequest(user_xml, u"HomeNet"), &reply) == wb::kInvalid &&
            reply.empty() && backend.last_profile.empty(), "connect refuses a non-Gesher profile");
  Check(wb::Dispatch(backend, wb::kConnect, ConnectRequest(u"<WLANProfile><name>Gesher-</name></WLANProfile>", u"Gesher-"), &reply) == wb::kInvalid,
        "connect refuses the bare prefix");
  Check(wb::Dispatch(backend, wb::kStoreProfile, StoreRequest(true, user_xml, u"HomeNet"), &reply) == wb::kInvalid &&
            backend.last_profile.empty(), "store refuses a non-Gesher profile");
  Check(wb::Dispatch(backend, wb::kStoreProfile, StoreRequest(false, u"", u"HomeNet"), &reply) == wb::kInvalid &&
            backend.last_profile.empty(), "delete refuses a non-Gesher profile");
  req.clear();
  wb::PutBig32(&req, 6);
  wb::PutOptStr16(&req, true, u"HomeNet", wb::kMaxProfileChars);
  wb::PutOptStr16(&req, true, u"HomeNet", wb::kMaxProfileChars);
  backend.last_remove.clear();
  Check(wb::Dispatch(backend, wb::kDisconnect, req, &reply) == wb::kInvalid && backend.last_remove.empty(),
        "disconnect refuses removing a non-Gesher profile");
  req.clear();
  wb::PutBig32(&req, 6);
  wb::PutOptStr16(&req, false, u"", wb::kMaxProfileChars);
  wb::PutOptStr16(&req, true, u"HomeNet", wb::kMaxProfileChars);
  Check(wb::Dispatch(backend, wb::kDisconnect, req, &reply) == wb::kOk && backend.last_restore == u"HomeNet",
        "disconnect still restores the user's own profile");
  const char16_t* const mismatched[] = {
      u"<WLANProfile><name>HomeNet</name></WLANProfile>",
      u"<WLANProfile><name>Gesher-test </name></WLANProfile>",
      u"<WLANProfile/>",
      u"<WLANProfile><SSIDConfig><name>Gesher-test</name></SSIDConfig></WLANProfile>",
      u"<WLANProfile><name>Gesher-test</name><name>HomeNet</name></WLANProfile>",
      u"<WLANProfile><name>HomeNet</name><name>Gesher-test</name></WLANProfile>",
      u"<WLANProfile><name><![CDATA[Gesher-test]]></name></WLANProfile>",
      u"<WLANProfile><name>Gesher&#45;test</name></WLANProfile>",
      u"<!DOCTYPE p [<!ENTITY n \"HomeNet\">]><WLANProfile><name>Gesher-test</name></WLANProfile>",
      u"<WLANProfile xmlns:w=\"x\"><w:name>HomeNet</w:name><name>Gesher-test</name></WLANProfile>",
      u"<WLANProfile><name>Gesher-<!--x-->test</name></WLANProfile>",
      u"<WLANProfile><name>Gesher-test</name></WLANProfile><WLANProfile><name>HomeNet</name></WLANProfile>",
      u"<Other><name>Gesher-test</name></Other>",
      u"<WLANProfile><name>Gesher-test</name>",
      u"<WLANProfile><name>Gesher-test</WLANProfile></name>",
      u"x<WLANProfile><name>Gesher-test</name></WLANProfile>",
  };
  for (const char16_t* xml : mismatched) {
    backend.last_profile.clear();
    Check(wb::Dispatch(backend, wb::kConnect, ConnectRequest(xml, u"Gesher-test"), &reply) == wb::kInvalid &&
              backend.last_profile.empty(), "connect refuses XML not named as the profile");
    Check(wb::Dispatch(backend, wb::kStoreProfile, StoreRequest(true, xml, u"Gesher-test"), &reply) == wb::kInvalid &&
              backend.last_profile.empty(), "store refuses XML not named as the profile");
  }
  Check(wb::Dispatch(backend, wb::kConnect, ConnectRequest(kTestXml, u"Gesher-test"), &reply) == wb::kOk,
        "connect accepts XML named as the profile");

  // kCurrentProfile
  req.clear();
  wb::PutBig32(&req, 6);
  bool present = false;
  Check(wb::Dispatch(backend, wb::kCurrentProfile, req, &reply) == wb::kOk, "current profile ok");
  Check(ReadOptStr(reply, &present) == u"MyNet" && present, "current profile value");
  backend.current_name.clear();
  Check(wb::Dispatch(backend, wb::kCurrentProfile, req, &reply) == wb::kOk, "current profile empty ok");
  ReadOptStr(reply, &present);
  Check(!present, "current profile absent");

  // kInterfaceProfiles
  req.clear();
  Check(wb::PutStr16(&req, u"Gesher-", wb::kMaxPrefixChars), "encode prefix");
  Check(wb::Dispatch(backend, wb::kInterfaceProfiles, req, &reply) == wb::kOk, "list profiles ok");
  Check(ReadOptStr(reply, &present) == u"6\t1\tGesher-1\n" && present, "list profiles value");
  backend.list_ok = false;
  Check(wb::Dispatch(backend, wb::kInterfaceProfiles, req, &reply) == wb::kOk, "list profiles unavailable ok");
  ReadOptStr(reply, &present);
  Check(!present, "list profiles absent on failure");

  // Oversized reply
  backend.hardware_reply.assign(wb::kMaxReplyPayload + 1, 'x');
  Check(wb::Dispatch(backend, wb::kHardware, {}, &reply) == wb::kFailed, "oversized reply fails");

  // Unknown op
  Check(wb::Dispatch(backend, 99, {}, &reply) == wb::kInvalid, "unknown op invalid");

  // Wipe
  std::vector<uint8_t> secret = {1, 2, 3, 4};
  wb::Wipe(&secret);
  Check(secret.empty(), "wipe vector clears");
  std::u16string s16 = u"passphrase";
  wb::Wipe(&s16);
  Check(s16.empty(), "wipe string clears");

  std::printf("brokered wifi wire protocol all passed: %d checks\n", checks);
  return 0;
}
