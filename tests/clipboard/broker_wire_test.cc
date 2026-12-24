// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Host checks of the installed device's clipboard protocol
// (compat/windows/brokered_clipboard_wire.h): framing, CohostClipboard's
// snapshot layout and the desktop-user host's dispatch over a test backend.
// The Windows backend, binderd's relay and the AppContainer system server are
// exercised only on Windows.
#include "brokered_clipboard_wire.h"

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>

namespace broker = gesher::windows::clipboard_broker;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool okay, const char* what) {
  ++g_checks;
  if (!okay) {
    ++g_failures;
    std::fprintf(stderr, "FAIL %s\n", what);
  }
}

std::vector<uint8_t> Bytes(std::initializer_list<int> values) {
  std::vector<uint8_t> out;
  for (int value : values) out.push_back(static_cast<uint8_t>(value));
  return out;
}

class FakeBackend final : public broker::Backend {
 public:
  std::deque<uint32_t> sequences;  // consumed by each Sequence() call; the last repeats
  int32_t lock = 0;
  bool foreground = true;
  uint32_t pid = 4242;
  uint64_t sampled = 0x01dc000000000000ull;
  bool readable = true;
  broker::Snapshot current;
  broker::Snapshot written;
  bool written_sensitive = false;
  int writes = 0, clears = 0;
  uint32_t write_sequence = 77, clear_sequence = 78;

  uint32_t Sequence() override {
    if (sequences.empty()) return 0;
    const uint32_t value = sequences.front();
    if (sequences.size() > 1) sequences.pop_front();
    return value;
  }
  int32_t LockState() override { return lock; }
  bool Foreground(uint32_t* out_pid, uint64_t* out_sampled) override {
    if (!foreground) return false;
    *out_pid = pid;
    *out_sampled = sampled;
    return true;
  }
  bool Read(broker::Snapshot* clip) override {
    if (!readable) return false;
    *clip = current;
    return true;
  }
  uint32_t Write(const broker::Snapshot& clip, bool sensitive) override {
    written = clip;
    written_sensitive = sensitive;
    ++writes;
    return write_sequence;
  }
  uint32_t Clear() override {
    ++clears;
    return clear_sequence;
  }
};

std::vector<uint8_t> SequencePayload(uint32_t value) { return broker::EncodeSequence(value); }

void SnapshotLayout() {
  // CohostClipboard.encode(new Snapshot(7, "A\u05D0", null, null)): big-endian
  // {sequence, text units, -1, -1}, then UTF-16BE units.
  broker::Snapshot clip;
  clip.sequence = 7;
  clip.has_text = true;
  clip.text = u"A\u05D0";
  std::vector<uint8_t> frame;
  Check(broker::EncodeSnapshot(clip, &frame), "encode text snapshot");
  Check(frame == Bytes({0, 0, 0, 7, 0, 0, 0, 2, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                        0x00, 0x41, 0x05, 0xd0}), "text snapshot is CohostClipboard's layout");

  broker::Snapshot decoded;
  Check(broker::DecodeSnapshot(frame, &decoded), "decode text snapshot");
  Check(decoded.sequence == 7 && decoded.has_text && decoded.text == u"A\u05D0" &&
        !decoded.has_html && !decoded.has_image, "text snapshot round trip");

  // Empty text is present and differs from absent text; HTML and an image too.
  broker::Snapshot rich;
  rich.has_text = true;
  rich.has_html = true;
  rich.html = u"<b>x</b>";
  rich.has_image = true;
  rich.image = {1, 2, 3};
  Check(broker::EncodeSnapshot(rich, &frame), "encode rich snapshot");
  Check(broker::DecodeSnapshot(frame, &decoded) && decoded.has_text && decoded.text.empty() &&
        decoded.has_html && decoded.html == u"<b>x</b>" && decoded.has_image &&
        decoded.image == std::vector<uint8_t>({1, 2, 3}), "empty text, HTML and image round trip");

  // Nothing present: an empty clipboard frame.
  Check(broker::EncodeSnapshot(broker::Snapshot{}, &frame) && frame.size() == 16 &&
        broker::DecodeSnapshot(frame, &decoded) && !decoded.has_text && !decoded.has_html &&
        !decoded.has_image, "absent parts round trip");
}

void SnapshotRejections() {
  broker::Snapshot decoded;
  Check(!broker::DecodeSnapshot(Bytes({0, 0, 0, 1}), &decoded), "short frame rejected");
  // A text length of -2.
  Check(!broker::DecodeSnapshot(Bytes({0, 0, 0, 1, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0xff}), &decoded), "negative length rejected");
  // One text unit declared, two sent.
  Check(!broker::DecodeSnapshot(Bytes({0, 0, 0, 1, 0, 0, 0, 1, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0, 0x41, 0, 0x42}), &decoded), "trailing bytes rejected");
  // Two units declared, one sent.
  Check(!broker::DecodeSnapshot(Bytes({0, 0, 0, 1, 0, 0, 0, 2, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0xff, 0, 0x41}), &decoded), "truncated text rejected");
  // An image length over the 64 MiB limit.
  Check(!broker::DecodeSnapshot(Bytes({0, 0, 0, 1, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                       0x04, 0x00, 0x00, 0x01}), &decoded), "oversized image rejected");
  broker::Snapshot huge;
  huge.has_image = true;
  huge.image.resize(broker::kMaxImageBytes + 1);
  std::vector<uint8_t> frame;
  Check(!broker::EncodeSnapshot(huge, &frame) && frame.empty(), "oversized image not encoded");

  // CohostClipboard's MAX_FRAME_BYTES exactly: 72 MiB after the four lengths.
  static_assert(broker::kMaxPayload == 72u * 1024 * 1024 + 16, "CohostClipboard's frame limit");
  broker::Snapshot largest;
  largest.has_image = true;
  largest.image.resize(broker::kMaxImageBytes);
  largest.has_text = true;
  largest.text.resize((broker::kMaxPayload - 16 - broker::kMaxImageBytes) / 2);
  Check(broker::EncodeSnapshot(largest, &frame) && frame.size() == broker::kMaxPayload &&
        broker::DecodeSnapshot(frame, &decoded) && decoded.text.size() == largest.text.size() &&
        decoded.image.size() == broker::kMaxImageBytes, "the largest frame round trips");
  largest.text.push_back(u'x');
  Check(!broker::EncodeSnapshot(largest, &frame) && frame.empty(), "one unit over the frame limit not encoded");
  frame.assign(broker::kMaxPayload + 1, 0);
  Check(!broker::DecodeSnapshot(frame, &decoded), "frame over the limit rejected");
}

void WriteFrames() {
  // BrokeredClipboard.writeFrame("A\u05D0", null, null, sensitive): {flags} then
  // CohostClipboard's snapshot (BrokeredClipboardHost.java checks the same bytes).
  broker::Snapshot clip;
  clip.has_text = true;
  clip.text = u"A\u05D0";
  const std::vector<uint8_t> snapshot = Bytes({0, 0, 0, 0, 0, 0, 0, 2, 0xff, 0xff, 0xff, 0xff,
                                               0xff, 0xff, 0xff, 0xff, 0x00, 0x41, 0x05, 0xd0});
  std::vector<uint8_t> frame;
  Check(broker::EncodeWrite(clip, true, &frame), "encode sensitive write frame");
  std::vector<uint8_t> expected = Bytes({0, 0, 0, 1});
  expected.insert(expected.end(), snapshot.begin(), snapshot.end());
  Check(frame == expected, "sensitive write: flag 1, then the snapshot");
  Check(broker::EncodeWrite(clip, false, &frame), "encode plain write frame");
  expected[3] = 0;
  Check(frame == expected, "plain write: flag 0, then the snapshot");

  broker::Snapshot decoded;
  bool sensitive = true;
  Check(broker::DecodeWrite(expected, &decoded, &sensitive) && !sensitive && decoded.has_text &&
        decoded.text == u"A\u05D0" && !decoded.has_html && !decoded.has_image, "plain write round trip");
  expected[3] = 1;
  Check(broker::DecodeWrite(expected, &decoded, &sensitive) && sensitive && decoded.text == u"A\u05D0",
        "sensitive write round trip");

  // Rejections leave nothing claimed.
  const auto rejected = [&](const std::vector<uint8_t>& in, const char* what) {
    broker::Snapshot out;
    out.has_text = true;
    bool marked = true;
    Check(!broker::DecodeWrite(in, &out, &marked) && !marked && !out.has_text, what);
  };
  rejected({}, "an empty write rejected");
  rejected(Bytes({0, 0, 1}), "a write shorter than its flags rejected");
  rejected(Bytes({0, 0, 0, 1}), "flags with no snapshot rejected");
  rejected(snapshot, "a snapshot without flags rejected");
  std::vector<uint8_t> unknown = expected;
  unknown[3] = 3;
  rejected(unknown, "an unknown flag beside the sensitive one rejected");
  unknown[3] = 0;
  unknown[1] = 1;
  rejected(unknown, "an unknown flag rejected");
  std::vector<uint8_t> trailing = expected;
  trailing.push_back(0);
  rejected(trailing, "a byte after the snapshot rejected");

  // The largest write: its flags and the largest snapshot, exactly the request limit.
  static_assert(broker::kMaxRequestPayload == broker::kMaxPayload + 4, "a write's flags beyond the snapshot");
  broker::Snapshot largest;
  largest.has_image = true;
  largest.image.resize(broker::kMaxImageBytes);
  largest.has_text = true;
  largest.text.resize((broker::kMaxPayload - 16 - broker::kMaxImageBytes) / 2);
  Check(broker::EncodeWrite(largest, true, &frame) && frame.size() == broker::kMaxRequestPayload &&
        broker::DecodeWrite(frame, &decoded, &sensitive) && sensitive &&
        decoded.image.size() == broker::kMaxImageBytes, "the largest write round trips");
  largest.text.push_back(u'x');
  Check(!broker::EncodeWrite(largest, true, &frame) && frame.empty(), "a write over the limit not encoded");
  frame.assign(broker::kMaxRequestPayload + 1, 0);
  rejected(frame, "a write over the request limit rejected");
}

void HtmlFragments() {
  const std::string header =
      "Version:0.9\r\nStartHTML:0000000105\r\nEndHTML:0000000163\r\n"
      "StartFragment:0000000141\r\nEndFragment:0000000149\r\n";
  std::string data = header + "<html><body>\r\n<!--StartFragment-->";
  const size_t start = data.size();
  data += "<b>\xd7\x90</b>";
  const size_t end = data.size();
  data += "<!--EndFragment-->\r\n</body>\r\n</html>";
  char numbers[128];
  std::snprintf(numbers, sizeof(numbers), "StartFragment:%010zu\r\nEndFragment:%010zu\r\n", start, end);
  data.replace(data.find("StartFragment:"), std::string(numbers).size(), numbers);
  std::string fragment;
  Check(broker::HtmlFragment(data, &fragment) && fragment == "<b>\xd7\x90</b>", "CF_HTML fragment");
  Check(!broker::HtmlFragment("Version:0.9\r\nStartFragment:10\r\n", &fragment), "no EndFragment");
  Check(!broker::HtmlFragment("StartFragment:10\r\nEndFragment:5\r\n", &fragment), "end before start");
  Check(!broker::HtmlFragment("StartFragment:0\r\nEndFragment:999\r\n", &fragment), "end past the data");
  Check(!broker::HtmlFragment("StartFragment:\r\nEndFragment:3\r\n", &fragment), "no digits");
}

void State() {
  FakeBackend backend;
  backend.sequences = {9};
  backend.lock = 1;
  std::vector<uint8_t> reply;
  Check(broker::Dispatch(backend, broker::kState, {}, &reply) == broker::kOk, "state answered");
  Check(reply == Bytes({0, 0, 0, 9, 0, 0, 0, 1, 0, 0, 0x10, 0x92, 0x01, 0xdc, 0, 0, 0, 0, 0, 0}),
        "state layout: sequence, lock, pid, FILETIME");
  backend.foreground = false;
  backend.lock = -1;
  Check(broker::Dispatch(backend, broker::kState, {}, &reply) == broker::kOk &&
        reply == Bytes({0, 0, 0, 9, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}),
        "unknown foreground and lock state");
  Check(broker::Dispatch(backend, broker::kState, Bytes({1}), &reply) == broker::kInvalid,
        "state takes no payload");
}

void Reads() {
  FakeBackend backend;
  std::vector<uint8_t> reply;
  backend.current.has_text = true;
  backend.current.text = u"copied in Windows";
  backend.current.has_image = true;
  backend.current.image = {9, 9};

  backend.sequences = {5};
  Check(broker::Dispatch(backend, broker::kRead, SequencePayload(5), &reply) == broker::kOk &&
        reply == SequencePayload(5), "unchanged sequence answers the sequence only");

  backend.sequences = {6};
  broker::Snapshot clip;
  Check(broker::Dispatch(backend, broker::kRead, SequencePayload(5), &reply) == broker::kOk &&
        broker::DecodeSnapshot(reply, &clip) && clip.sequence == 6 && clip.has_text &&
        clip.text == u"copied in Windows", "changed clipboard read with its sequence");
  Check(!clip.has_image && clip.image.empty(), "images are not carried from Windows");

  // The sequence moves during each read: no snapshot is claimed.
  backend.sequences = {6, 7, 7, 8, 8};
  Check(broker::Dispatch(backend, broker::kRead, SequencePayload(0), &reply) == broker::kFailed &&
        reply.empty(), "racing reads fail");
  // It moved once: the second attempt is consistent.
  backend.sequences = {6, 7, 7};
  Check(broker::Dispatch(backend, broker::kRead, SequencePayload(0), &reply) == broker::kOk &&
        broker::DecodeSnapshot(reply, &clip) && clip.sequence == 7, "a read retried once is consistent");

  backend.sequences = {0};
  Check(broker::Dispatch(backend, broker::kRead, SequencePayload(0), &reply) == broker::kFailed,
        "no clipboard sequence fails");
  backend.sequences = {3};
  backend.readable = false;
  Check(broker::Dispatch(backend, broker::kRead, SequencePayload(0), &reply) == broker::kFailed,
        "an unreadable clipboard fails");
  Check(broker::Dispatch(backend, broker::kRead, Bytes({0, 0, 1}), &reply) == broker::kInvalid,
        "a malformed read request is invalid");
}

void Writes() {
  FakeBackend backend;
  std::vector<uint8_t> reply, frame;
  broker::Snapshot clip;
  clip.sequence = 1234;  // ignored by the host
  clip.has_text = true;
  clip.text = u"copied in an app";
  clip.has_html = true;
  clip.html = u"<i>copied</i>";
  Check(broker::EncodeWrite(clip, false, &frame), "encode write");
  Check(broker::Dispatch(backend, broker::kWrite, frame, &reply) == broker::kOk &&
        reply == SequencePayload(77), "write answers the written sequence");
  Check(backend.writes == 1 && backend.written.has_text && backend.written.text == u"copied in an app" &&
        backend.written.has_html && backend.written.html == u"<i>copied</i>" && !backend.written_sensitive,
        "write reaches Windows as sent, not sensitive");
  std::vector<uint8_t> sensitive;
  Check(broker::EncodeWrite(clip, true, &sensitive), "encode sensitive write");
  Check(broker::Dispatch(backend, broker::kWrite, sensitive, &reply) == broker::kOk &&
        backend.writes == 2 && backend.written_sensitive && backend.written.text == u"copied in an app",
        "a sensitive write reaches Windows marked sensitive");
  Check(broker::Dispatch(backend, broker::kWrite, frame, &reply) == broker::kOk &&
        backend.writes == 3 && !backend.written_sensitive, "the next plain write is not sensitive");
  backend.write_sequence = 0;
  Check(broker::Dispatch(backend, broker::kWrite, frame, &reply) == broker::kOk &&
        reply == SequencePayload(0), "an unproved write answers zero");
  Check(broker::Dispatch(backend, broker::kWrite, Bytes({0, 0, 0}), &reply) == broker::kInvalid &&
        backend.writes == 4, "a malformed write never reaches Windows");
  // A bare snapshot (the protocol before its flags) is not a write.
  std::vector<uint8_t> bare;
  Check(broker::EncodeSnapshot(clip, &bare) &&
        broker::Dispatch(backend, broker::kWrite, bare, &reply) == broker::kInvalid && backend.writes == 4,
        "a snapshot without flags is invalid");
  // An unknown flag is invalid, with or without the sensitive one.
  for (const uint8_t flag : {uint8_t{2}, uint8_t{3}}) {
    std::vector<uint8_t> unknown = frame;
    unknown[3] = flag;
    Check(broker::Dispatch(backend, broker::kWrite, unknown, &reply) == broker::kInvalid &&
          backend.writes == 4, "an unknown write flag never reaches Windows");
  }
  std::vector<uint8_t> high = frame;
  high[0] = 0x80;
  Check(broker::Dispatch(backend, broker::kWrite, high, &reply) == broker::kInvalid && backend.writes == 4,
        "a high write flag never reaches Windows");

  Check(broker::Dispatch(backend, broker::kClear, {}, &reply) == broker::kOk &&
        reply == SequencePayload(78) && backend.clears == 1, "clear answers its sequence");
  Check(broker::Dispatch(backend, broker::kClear, Bytes({0}), &reply) == broker::kInvalid &&
        backend.clears == 1, "clear takes no payload");
  Check(broker::Dispatch(backend, 99, {}, &reply) == broker::kInvalid, "unknown request");
}

}  // namespace

int main() {
  static_assert(sizeof(broker::Header) == 12, "header is three 32-bit fields");
  SnapshotLayout();
  SnapshotRejections();
  WriteFrames();
  HtmlFragments();
  State();
  Reads();
  Writes();
  if (g_failures) {
    std::fprintf(stderr, "%d of %d clipboard broker checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("%d clipboard broker checks passed\n", g_checks);
  return 0;
}
