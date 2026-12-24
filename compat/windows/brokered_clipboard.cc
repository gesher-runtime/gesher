/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
#include "brokered_clipboard.h"
#include "brokered_clipboard_wire.h"
#include "clipboard_publication.h"
#include "../posix/include/gesher/binder_bootstrap.h"
#include <wtsapi32.h>
#include <algorithm>
#include <new>
#include <string>
#include <utility>

namespace gesher::windows::clipboard_broker {
namespace {

using gesher::binder_bootstrap::Transfer;

// Time for one frame: a fixed allowance plus 1 ms per 16 KiB, so the largest
// frame (72 MiB) has about six seconds.
ULONGLONG Deadline(size_t bytes, ULONGLONG base_ms) {
  return GetTickCount64() + base_ms + bytes / 16384;
}

UINT HtmlFormat() {
  static const UINT format = RegisterClipboardFormatW(L"HTML Format");
  return format;
}

bool OpenClipboardRetrying() {
  for (int i = 0; i < 20; ++i) {
    if (OpenClipboard(nullptr)) return true;
    Sleep(10);  // another program has it open
  }
  return false;
}

// Within an open clipboard. Absent formats are not failures.
bool ReadText(Snapshot* clip) {
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return true;
  HANDLE data = GetClipboardData(CF_UNICODETEXT);
  if (!data) return false;
  const auto* chars = static_cast<const wchar_t*>(GlobalLock(data));
  if (!chars) return false;
  const size_t limit = GlobalSize(data) / sizeof(wchar_t);
  size_t length = 0;
  while (length < limit && chars[length] != L'\0') ++length;
  clip->text.assign(reinterpret_cast<const char16_t*>(chars), length);
  clip->has_text = true;
  GlobalUnlock(data);
  return true;
}

bool ReadHtml(Snapshot* clip) {
  const UINT format = HtmlFormat();
  if (!format || !IsClipboardFormatAvailable(format)) return true;
  HANDLE data = GetClipboardData(format);
  if (!data) return false;
  const auto* bytes = static_cast<const char*>(GlobalLock(data));
  if (!bytes) return false;
  const size_t limit = GlobalSize(data);
  size_t length = 0;
  while (length < limit && bytes[length] != '\0') ++length;
  std::string fragment;
  const bool framed = HtmlFragment(std::string(bytes, length), &fragment);
  GlobalUnlock(data);
  // Malformed CF_HTML is left out, as the desktop device's reader does.
  if (!framed || fragment.size() > 0x7fffffff) return true;
  if (fragment.empty()) {
    clip->has_html = true;
    return true;
  }
  const int units = MultiByteToWideChar(CP_UTF8, 0, fragment.data(), static_cast<int>(fragment.size()), nullptr, 0);
  if (units <= 0) return true;
  std::u16string html(static_cast<size_t>(units), u'\0');
  if (MultiByteToWideChar(CP_UTF8, 0, fragment.data(), static_cast<int>(fragment.size()),
                          reinterpret_cast<wchar_t*>(html.data()), units) != units) return true;
  clip->html = std::move(html);
  clip->has_html = true;
  return true;
}

class WindowsBackend final : public Backend {
 public:
  uint32_t Sequence() override { return GetClipboardSequenceNumber(); }

  int32_t LockState() override {
    // This host runs in the desktop user's session, whose lock state the
    // AppContainer system server may not query.
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return -1;
    LPWSTR data = nullptr;
    DWORD size = 0;
    int32_t result = -1;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, &data, &size) &&
        data && size >= sizeof(WTSINFOEXW)) {
      const auto* info = reinterpret_cast<const WTSINFOEXW*>(data);
      if (info->Level == 1 && info->Data.WTSInfoExLevel1.SessionId == session) {
        const LONG flags = info->Data.WTSInfoExLevel1.SessionFlags;
        if (flags == WTS_SESSIONSTATE_LOCK) result = 1;
        if (flags == WTS_SESSIONSTATE_UNLOCK) result = 0;
      }
    }
    if (data) WTSFreeMemory(data);
    return result;
  }

  bool Foreground(uint32_t* pid, uint64_t* sampled) override {
    // The time comes first: the system server accepts only a process created
    // before it, so a process id reused after this sample is never taken for
    // the window's owner.
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const HWND window = GetForegroundWindow();
    if (!window) return false;
    DWORD owner = 0, again = 0;
    const DWORD thread = GetWindowThreadProcessId(window, &owner);
    if (!thread || !owner || GetForegroundWindow() != window ||
        GetWindowThreadProcessId(window, &again) != thread || again != owner) return false;
    *pid = owner;
    *sampled = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    return true;
  }

  bool Read(Snapshot* clip) override {
    if (!OpenClipboardRetrying()) return false;
    const bool read = ReadText(clip) && ReadHtml(clip);
    CloseClipboard();
    return read;
  }

  uint32_t Write(const Snapshot& clip, bool sensitive) override {
    uint32_t sequence = 0;
    const uint8_t* image = clip.has_image && !clip.image.empty() ? clip.image.data() : nullptr;
    const size_t image_size = image ? clip.image.size() : 0;
    return PublishClipboard(clip.text, clip.has_text, clip.has_html ? clip.html : std::u16string(),
                            image, image_size, sensitive ? ClipSensitivity::kSensitive : ClipSensitivity::kNormal,
                            &sequence) ? sequence : 0;
  }

  uint32_t Clear() override {
    uint32_t sequence = 0;
    return ClearClipboardPublication(&sequence) ? sequence : 0;
  }
};

}  // namespace

namespace {
void Serve(HANDLE pipe, const std::function<bool()>& live) {
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) return;
  WindowsBackend backend;
  ULONGLONG checked = GetTickCount64();
  // The pipe is polled: right after a request every millisecond or two (a paste
  // asks STATE, then READ), backing off to kIdlePauseMs while idle. The system
  // server closes a connection it has not used for 30 s, which ends this host.
  constexpr DWORD kIdlePauseMs = 32;
  DWORD pause = 1;
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) break;
    if (available < kHeaderBytes) {
      // An idle connection still ends with the system server that opened it.
      if (GetTickCount64() - checked >= 1000) {
        if (!live()) break;
        checked = GetTickCount64();
      }
      Sleep(pause);
      pause = (std::min)(pause * 2, kIdlePauseMs);
      continue;
    }
    pause = 1;
    Header request;
    if (!Transfer(pipe, &request, sizeof(request), false, Deadline(0, 1500)) ||
        request.magic != kMagic || request.bytes > kMaxRequestPayload) break;
    std::vector<uint8_t> payload(request.bytes);
    if (request.bytes && !Transfer(pipe, payload.data(), request.bytes, false, Deadline(request.bytes, 1500))) break;
    // Every answer is for the live system server that asked.
    if (!live()) break;
    checked = GetTickCount64();
    std::vector<uint8_t> reply;
    const int32_t status = Dispatch(backend, request.op_or_status, payload, &reply);
    Header answer{kMagic, static_cast<uint32_t>(status), static_cast<uint32_t>(reply.size())};
    if (!Transfer(pipe, &answer, sizeof(answer), true, Deadline(0, 1500)) ||
        (!reply.empty() && !Transfer(pipe, reply.data(), static_cast<DWORD>(reply.size()), true,
                                     Deadline(reply.size(), 1500)))) break;
    // A malformed request means the two ends disagree: end the connection.
    if (status == kInvalid) break;
  }
}
}  // namespace

void ServeBrokeredClipboard(HANDLE pipe, const std::function<bool()>& live) {
  // The lease keeps one publisher for this host's life; releasing it flushes
  // the clip this host wrote, so it stays on the clipboard after the host ends.
  if (!RetainClipboardPublisher()) return;
  // A frame that cannot be allocated ends the connection, not the process
  // before its publication is flushed.
  try { Serve(pipe, live); } catch (const std::bad_alloc&) {}
  ReleaseClipboardPublisher();
}

bool Exchange(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& payload,
              int32_t* status, std::vector<uint8_t>* reply) try {
  reply->clear();
  if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE || payload.size() > kMaxRequestPayload) return false;
  Header request{kMagic, op, static_cast<uint32_t>(payload.size())};
  if (!Transfer(pipe, &request, sizeof(request), true, Deadline(0, 1500)) ||
      (!payload.empty() && !Transfer(pipe, const_cast<uint8_t*>(payload.data()),
                                     static_cast<DWORD>(payload.size()), true, Deadline(payload.size(), 1500))))
    return false;
  // binderd starts the host for the first request of a connection: allow for it.
  Header answer;
  if (!Transfer(pipe, &answer, sizeof(answer), false, Deadline(0, 10000)) ||
      answer.magic != kMagic || answer.bytes > kMaxPayload) return false;
  reply->resize(answer.bytes);
  if (answer.bytes && !Transfer(pipe, reply->data(), answer.bytes, false, Deadline(answer.bytes, 1500))) return false;
  *status = static_cast<int32_t>(answer.op_or_status);
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

}  // namespace gesher::windows::clipboard_broker
