/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's clipboard bridge (docs/services.md, "The clipboard on
// the installed device"). The private system server runs in an AppContainer
// under the runtime's own identity: Windows lets it neither read the desktop
// user's clipboard in the background nor open an application's process to
// learn who owns the foreground window. binderd therefore starts the
// desktop-user media host (Kind kClipboard) and relays this protocol between
// it and the system server, which keeps every Android policy decision
// (ClipboardService: focus, default IME, AppOps, device lock).
//
// Only the Windows clipboard's own data crosses: its sequence number, the
// session's lock state, the foreground window's process id with the time it
// was sampled, the text and HTML on the clipboard, and what the system server
// writes with whether Android marked it sensitive. This header has no Windows
// dependency, so its framing and dispatch run in host tests
// (tools/test_clipboard_broker.py).
//
// Frames are host-endian headers ({magic, op, bytes} and {magic, status,
// bytes}) around big-endian payloads. The snapshot payload is exactly
// CohostClipboard's (com.gesher.server): {sequence, text units, HTML units,
// image bytes} as 32-bit integers, -1 for an absent part, then UTF-16 units
// and image bytes. The broker carries text and HTML; it never reads images.
// A write puts its flags before the snapshot: kWriteSensitive for a clip whose
// ClipDescription has EXTRA_IS_SENSITIVE, which the host publishes with
// Windows' formats that keep it out of clipboard history and cloud sync.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace gesher::windows::clipboard_broker {

inline constexpr uint32_t kMagic = 0x42434447;  // "GDCB"
// Requests. Each has one reply; nothing is sent unasked.
enum Op : uint32_t {
  // <- {sequence:i32, lock:i32 (0 unlocked, 1 locked, -1 unknown),
  //     foreground pid:i32 (0 unknown), sampled:i64 (FILETIME before sampling)}
  kState = 1,
  // -> {previous sequence:i32}; <- {sequence:i32} while it is unchanged, else
  // the snapshot. A failed or racing read is a nonzero status.
  kRead = 2,
  // -> {flags:u32} then a snapshot (its sequence ignored); <- {sequence:i32}, 0
  // when not proved. A flag other than kWriteSensitive is an invalid request.
  kWrite = 3,
  // <- {sequence:i32}, 0 when not proved.
  kClear = 4,
};
inline constexpr int32_t kOk = 0, kFailed = 1, kInvalid = 2;
// kWrite's flags.
inline constexpr uint32_t kWriteSensitive = 1u;
inline constexpr uint32_t kWriteFlags = kWriteSensitive;
// CohostClipboard's limit exactly (MAX_FRAME_BYTES, and cohost_permission_wire.h's
// kMaxClipboardPayload): the 64 MiB image plus room for text and HTML, 72 MiB in
// all, after the snapshot's four lengths.
inline constexpr uint32_t kMaxImageBytes = 64u * 1024 * 1024;
inline constexpr uint32_t kSnapshotHeaderBytes = 4 * sizeof(uint32_t);
inline constexpr uint32_t kMaxPayload = 72u * 1024 * 1024 + kSnapshotHeaderBytes;
// A request's payload: the largest is a write, its flags and the largest snapshot.
inline constexpr uint32_t kWriteFlagsBytes = sizeof(uint32_t);
inline constexpr uint32_t kMaxRequestPayload = kMaxPayload + kWriteFlagsBytes;
inline constexpr size_t kHeaderBytes = 3 * sizeof(uint32_t);
inline constexpr size_t kStateBytes = 3 * sizeof(int32_t) + sizeof(int64_t);

struct Header {
  uint32_t magic = kMagic, op_or_status = 0, bytes = 0;
};
static_assert(sizeof(Header) == kHeaderBytes);

struct Snapshot {
  uint32_t sequence = 0;
  bool has_text = false, has_html = false, has_image = false;
  std::u16string text, html;
  std::vector<uint8_t> image;
};

inline void PutBig32(std::vector<uint8_t>* out, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) out->push_back(static_cast<uint8_t>(value >> shift));
}
inline void PutBig64(std::vector<uint8_t>* out, uint64_t value) {
  PutBig32(out, static_cast<uint32_t>(value >> 32));
  PutBig32(out, static_cast<uint32_t>(value));
}
inline uint32_t Big32(const uint8_t* in) {
  return (uint32_t{in[0]} << 24) | (uint32_t{in[1]} << 16) | (uint32_t{in[2]} << 8) | in[3];
}

inline std::vector<uint8_t> EncodeSequence(uint32_t sequence) {
  std::vector<uint8_t> out;
  PutBig32(&out, sequence);
  return out;
}

inline bool DecodeSequence(const std::vector<uint8_t>& in, uint32_t* sequence) {
  if (in.size() != sizeof(uint32_t)) return false;
  *sequence = Big32(in.data());
  return true;
}

inline std::vector<uint8_t> EncodeState(uint32_t sequence, int32_t lock, uint32_t pid, uint64_t sampled) {
  std::vector<uint8_t> out;
  out.reserve(kStateBytes);
  PutBig32(&out, sequence);
  PutBig32(&out, static_cast<uint32_t>(lock));
  PutBig32(&out, pid);
  PutBig64(&out, sampled);
  return out;
}

// Returns false, with *out empty, when the snapshot exceeds the frame limits.
inline bool EncodeSnapshot(const Snapshot& clip, std::vector<uint8_t>* out) {
  out->clear();
  const uint64_t text = clip.has_text ? clip.text.size() : 0, html = clip.has_html ? clip.html.size() : 0;
  const uint64_t image = clip.has_image ? clip.image.size() : 0;
  const uint64_t total = 4 * sizeof(uint32_t) + 2 * (text + html) + image;
  if (text > 0x7fffffffu || html > 0x7fffffffu || image > kMaxImageBytes || total > kMaxPayload) return false;
  out->reserve(static_cast<size_t>(total));
  PutBig32(out, clip.sequence);
  PutBig32(out, clip.has_text ? static_cast<uint32_t>(text) : 0xffffffffu);
  PutBig32(out, clip.has_html ? static_cast<uint32_t>(html) : 0xffffffffu);
  PutBig32(out, clip.has_image ? static_cast<uint32_t>(image) : 0xffffffffu);
  for (const std::u16string* part : {&clip.text, &clip.html}) {
    if ((part == &clip.text && !clip.has_text) || (part == &clip.html && !clip.has_html)) continue;
    for (char16_t unit : *part) {
      out->push_back(static_cast<uint8_t>(unit >> 8));
      out->push_back(static_cast<uint8_t>(unit));
    }
  }
  if (clip.has_image) out->insert(out->end(), clip.image.begin(), clip.image.end());
  return true;
}

// Exactly CohostClipboard.decode's acceptance: every length -1 or in range,
// and the payload exactly the declared parts.
inline bool DecodeSnapshot(const uint8_t* in, size_t size, Snapshot* clip) {
  *clip = Snapshot{};
  if (size < 4 * sizeof(uint32_t) || size > kMaxPayload) return false;
  const uint32_t sequence = Big32(in);
  const auto length = [&](size_t at, int64_t* value) {
    const int32_t raw = static_cast<int32_t>(Big32(in + at));
    *value = raw;
    return raw >= -1;
  };
  int64_t text = 0, html = 0, image = 0;
  if (!length(4, &text) || !length(8, &html) || !length(12, &image) || image > kMaxImageBytes) return false;
  const uint64_t expected = 2 * static_cast<uint64_t>((text > 0 ? text : 0) + (html > 0 ? html : 0)) +
      static_cast<uint64_t>(image > 0 ? image : 0);
  if (size - 4 * sizeof(uint32_t) != expected) return false;
  size_t at = 4 * sizeof(uint32_t);
  const auto units = [&](int64_t count, std::u16string* part) {
    for (int64_t i = 0; i < count; ++i, at += 2) {
      part->push_back(static_cast<char16_t>((in[at] << 8) | in[at + 1]));
    }
  };
  clip->sequence = sequence;
  clip->has_text = text >= 0;
  units(text, &clip->text);
  clip->has_html = html >= 0;
  units(html, &clip->html);
  clip->has_image = image >= 0;
  if (image > 0) clip->image.assign(in + at, in + size);
  return true;
}

inline bool DecodeSnapshot(const std::vector<uint8_t>& in, Snapshot* clip) {
  return DecodeSnapshot(in.data(), in.size(), clip);
}

// A write's payload: its flags, then the snapshot. False, with *out empty, when
// the snapshot exceeds the frame limits.
inline bool EncodeWrite(const Snapshot& clip, bool sensitive, std::vector<uint8_t>* out) {
  std::vector<uint8_t> snapshot;
  out->clear();
  if (!EncodeSnapshot(clip, &snapshot)) return false;
  out->reserve(kWriteFlagsBytes + snapshot.size());
  PutBig32(out, sensitive ? kWriteSensitive : 0u);
  out->insert(out->end(), snapshot.begin(), snapshot.end());
  return true;
}

// Exactly EncodeWrite's output: known flags only, then a snapshot DecodeSnapshot
// accepts. The flags field is read before any of the snapshot.
inline bool DecodeWrite(const std::vector<uint8_t>& in, Snapshot* clip, bool* sensitive) {
  *clip = Snapshot{};
  *sensitive = false;
  if (in.size() < kWriteFlagsBytes || in.size() > kMaxRequestPayload) return false;
  const uint32_t flags = Big32(in.data());
  if ((flags & ~kWriteFlags) != 0) return false;
  if (!DecodeSnapshot(in.data() + kWriteFlagsBytes, in.size() - kWriteFlagsBytes, clip)) return false;
  *sensitive = (flags & kWriteSensitive) != 0;
  return true;
}

// The UTF-8 fragment of CF_HTML ("HTML Format"): StartFragment and
// EndFragment count bytes from the start of the data, as devsvc reads it.
inline bool HtmlFragment(const std::string& data, std::string* fragment) {
  const auto number = [&data](const char* name, long long* value) {
    const size_t at = data.find(name);
    if (at == std::string::npos) return false;
    size_t digit = at + std::strlen(name);
    long long result = 0;
    bool any = false;
    while (digit < data.size() && data[digit] >= '0' && data[digit] <= '9') {
      if (result > (std::numeric_limits<long long>::max)() / 10 - 10) return false;
      result = result * 10 + (data[digit++] - '0');
      any = true;
    }
    *value = result;
    return any;
  };
  long long start = 0, end = 0;
  if (!number("StartFragment:", &start) || !number("EndFragment:", &end) || end < start ||
      static_cast<unsigned long long>(end) > data.size()) return false;
  fragment->assign(data, static_cast<size_t>(start), static_cast<size_t>(end - start));
  return true;
}

// What the desktop-user host asks of Windows. The production backend is
// brokered_clipboard.cc's; tests substitute their own.
class Backend {
 public:
  virtual ~Backend() = default;
  virtual uint32_t Sequence() = 0;
  virtual int32_t LockState() = 0;
  // The foreground window's process, sampled twice around the window; the
  // FILETIME read before the first sample. False when it changed or is unknown.
  virtual bool Foreground(uint32_t* pid, uint64_t* sampled) = 0;
  virtual bool Read(Snapshot* clip) = 0;
  // A sensitive clip carries Windows' exclusion from history and cloud sync.
  virtual uint32_t Write(const Snapshot& clip, bool sensitive) = 0;
  virtual uint32_t Clear() = 0;
};

// One request's reply. A read is consistent only when the sequence number is
// the same before and after it, as WindowsClipboard.sample requires.
inline int32_t Dispatch(Backend& backend, uint32_t op, const std::vector<uint8_t>& payload,
                        std::vector<uint8_t>* reply) {
  reply->clear();
  switch (op) {
    case kState: {
      if (!payload.empty()) return kInvalid;
      uint32_t pid = 0;
      uint64_t sampled = 0;
      if (!backend.Foreground(&pid, &sampled)) pid = 0, sampled = 0;
      const uint32_t sequence = backend.Sequence();
      *reply = EncodeState(sequence, backend.LockState(), pid, sampled);
      return kOk;
    }
    case kRead: {
      uint32_t previous = 0;
      if (!DecodeSequence(payload, &previous)) return kInvalid;
      for (int attempt = 0; attempt < 2; ++attempt) {
        const uint32_t sequence = backend.Sequence();
        if (sequence == 0) return kFailed;
        if (sequence == previous) {
          *reply = EncodeSequence(sequence);
          return kOk;
        }
        Snapshot clip;
        if (!backend.Read(&clip)) continue;
        if (backend.Sequence() != sequence) continue;
        clip.sequence = sequence;
        // Images stay on the Windows side: the broker carries text and HTML.
        clip.has_image = false;
        clip.image.clear();
        if (!EncodeSnapshot(clip, reply)) return kFailed;
        return kOk;
      }
      return kFailed;
    }
    case kWrite: {
      Snapshot clip;
      bool sensitive = false;
      if (!DecodeWrite(payload, &clip, &sensitive)) return kInvalid;
      *reply = EncodeSequence(backend.Write(clip, sensitive));
      return kOk;
    }
    case kClear:
      if (!payload.empty()) return kInvalid;
      *reply = EncodeSequence(backend.Clear());
      return kOk;
    default:
      return kInvalid;
  }
}

}  // namespace gesher::windows::clipboard_broker
