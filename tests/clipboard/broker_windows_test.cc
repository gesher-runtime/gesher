// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// The desktop-user host's clipboard service (compat/windows/brokered_clipboard.cc)
// against the real Windows clipboard, over a private duplex pipe, with the
// system server's client (Exchange). Not covered: binderd's relay, the
// authority's launch of gesher-media-host, and the AppContainer system server.
#include "../../compat/windows/brokered_clipboard.h"
#include "../../compat/windows/brokered_clipboard_wire.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace broker = gesher::windows::clipboard_broker;

namespace {

void Check(bool okay, const char* what) {
  if (!okay) {
    std::fprintf(stderr, "FAIL %s (%lu)\n", what, GetLastError());
    std::exit(1);
  }
}

struct Connection {
  HANDLE server = INVALID_HANDLE_VALUE, client = INVALID_HANDLE_VALUE;
};

Connection Connect() {
  wchar_t name[96];
  std::swprintf(name, 96, L"\\\\.\\pipe\\gesher-clipboard-broker-test-%lu-%llu",
                GetCurrentProcessId(), GetTickCount64());
  Connection pipe;
  pipe.server = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
  Check(pipe.server != INVALID_HANDLE_VALUE, "create pipe");
  pipe.client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  Check(pipe.client != INVALID_HANDLE_VALUE, "open pipe");
  DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
  Check(SetNamedPipeHandleState(pipe.client, &mode, nullptr, nullptr), "client nonblocking");
  return pipe;
}

std::vector<uint8_t> Ask(HANDLE client, uint32_t op, const std::vector<uint8_t>& payload, int32_t expected) {
  int32_t status = -1;
  std::vector<uint8_t> reply;
  Check(broker::Exchange(client, op, payload, &status, &reply), "exchange");
  Check(status == expected, "status");
  return reply;
}

std::u16string WindowsText() {
  for (int i = 0; i < 50 && !OpenClipboard(nullptr); ++i) Sleep(10);
  std::u16string text;
  if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
    if (const auto* chars = static_cast<const char16_t*>(GlobalLock(data))) {
      text = chars;
      GlobalUnlock(data);
    }
  }
  CloseClipboard();
  return text;
}

std::vector<uint8_t> TextFrame(const std::u16string& text, bool sensitive = false) {
  broker::Snapshot clip;
  clip.has_text = true;
  clip.text = text;
  std::vector<uint8_t> frame;
  Check(broker::EncodeWrite(clip, sensitive, &frame), "encode");
  return frame;
}

// Windows' documented formats that keep a clip out of clipboard history and
// cloud clipboard, registered by name here independently of the product:
// present (the two DWORDs zero) exactly for a sensitive write.
bool SensitiveFormats(bool expected) {
  const wchar_t* const names[] = {L"ExcludeClipboardContentFromMonitorProcessing",
                                  L"CanIncludeInClipboardHistory", L"CanUploadToCloudClipboard"};
  for (const wchar_t* name : names) {
    const UINT format = RegisterClipboardFormatW(name);
    if (!format || (IsClipboardFormatAvailable(format) != 0) != expected) return false;
    if (!expected || name == names[0]) continue;
    bool opened = false;
    for (int i = 0; i < 50; ++i) {
      opened = OpenClipboard(nullptr) != FALSE;
      if (opened) break;
      Sleep(10);
    }
    if (!opened) return false;
    DWORD flag = 1;
    if (HANDLE data = GetClipboardData(format)) {
      if (GlobalSize(data) >= sizeof(flag)) {
        if (const void* bytes = GlobalLock(data)) {
          std::memcpy(&flag, bytes, sizeof(flag));
          GlobalUnlock(data);
        }
      }
    }
    CloseClipboard();
    if (flag != 0) return false;
  }
  return true;
}

}  // namespace

int main() {
  const std::u16string from_app = u"Gesher broker \u05e9\u05dc\u05d5\u05dd \u2713";
  {
    Connection pipe = Connect();
    std::thread host([&] { broker::ServeBrokeredClipboard(pipe.server, [] { return true; }); });

    // An app's clip reaches Windows' clipboard with the sequence it made.
    uint32_t written = 0;
    Check(broker::DecodeSequence(Ask(pipe.client, broker::kWrite, TextFrame(from_app), broker::kOk), &written) &&
          written != 0 && written == GetClipboardSequenceNumber(), "write receipt");
    Check(WindowsText() == from_app, "app clip on Windows' clipboard");
    Check(SensitiveFormats(false), "an ordinary clip is left to clipboard history and cloud sync");

    // State: the same sequence and a 20-byte sample.
    const auto state = Ask(pipe.client, broker::kState, {}, broker::kOk);
    Check(state.size() == broker::kStateBytes && broker::Big32(state.data()) == written, "state sequence");

    // A read with the current sequence answers only the sequence.
    Check(Ask(pipe.client, broker::kRead, broker::EncodeSequence(written), broker::kOk) ==
          broker::EncodeSequence(written), "unchanged read");

    // Copy in Windows (another writer), then read it through the host.
    const std::wstring from_windows = L"copied in Windows \u05d0";
    bool opened = false;
    for (int i = 0; i < 50; ++i) {
      opened = OpenClipboard(nullptr) != FALSE;
      if (opened) break;
      Sleep(10);
    }
    Check(opened && EmptyClipboard(), "external writer opens");
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (from_windows.size() + 1) * sizeof(wchar_t));
    Check(memory != nullptr, "external allocation");
    std::memcpy(GlobalLock(memory), from_windows.c_str(), (from_windows.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(memory);
    Check(SetClipboardData(CF_UNICODETEXT, memory) != nullptr, "external write");
    CloseClipboard();
    broker::Snapshot read;
    Check(broker::DecodeSnapshot(Ask(pipe.client, broker::kRead, broker::EncodeSequence(written), broker::kOk), &read) &&
          read.has_text && read.text == std::u16string(reinterpret_cast<const char16_t*>(from_windows.c_str()), from_windows.size()) &&
          read.sequence == GetClipboardSequenceNumber() && !read.has_image, "Windows clip read");

    // Clear leaves no text.
    uint32_t cleared = 0;
    Check(broker::DecodeSequence(Ask(pipe.client, broker::kClear, {}, broker::kOk), &cleared) && cleared != 0,
          "clear receipt");
    Check(!IsClipboardFormatAvailable(CF_UNICODETEXT), "cleared");

    // A clip the app marked sensitive keeps out of clipboard history and cloud sync.
    const std::u16string secret = u"one-time code 271828";
    uint32_t sensitive = 0;
    Check(broker::DecodeSequence(Ask(pipe.client, broker::kWrite, TextFrame(secret, true), broker::kOk),
                                 &sensitive) && sensitive != 0 && sensitive == GetClipboardSequenceNumber(),
          "sensitive write receipt");
    Check(WindowsText() == secret && SensitiveFormats(true), "a sensitive clip carries the exclusion formats");

    // The app's clip again, then an unknown request: the host ends the connection.
    Ask(pipe.client, broker::kWrite, TextFrame(from_app), broker::kOk);
    Check(SensitiveFormats(false), "the next ordinary clip drops the exclusion formats");
    Ask(pipe.client, 99, {}, broker::kInvalid);
    host.join();
    CloseHandle(pipe.client);
    CloseHandle(pipe.server);
  }
  // The host's publication was flushed when it ended: the clip outlives it.
  Check(WindowsText() == from_app, "clip kept after the host ended");

  {
    // A sensitive clip flushed at the host's end keeps its exclusion formats; a
    // write with an unknown flag is invalid and leaves the clipboard alone.
    Connection pipe = Connect();
    std::thread host([&] { broker::ServeBrokeredClipboard(pipe.server, [] { return true; }); });
    const std::u16string secret = u"Gesher sensitive \u05e1\u05d5\u05d3";
    Ask(pipe.client, broker::kWrite, TextFrame(secret, true), broker::kOk);
    std::vector<uint8_t> unknown = TextFrame(u"never written", true);
    unknown[3] = 2;
    Ask(pipe.client, broker::kWrite, unknown, broker::kInvalid);
    host.join();
    CloseHandle(pipe.client);
    CloseHandle(pipe.server);
    Check(WindowsText() == secret, "an unknown write flag never reaches Windows' clipboard");
    Check(SensitiveFormats(true), "the flushed sensitive clip keeps its exclusion formats");
  }

  {
    // An idle host whose system server is gone ends within its one-second check,
    // and the connection then answers nothing.
    Connection pipe = Connect();
    const ULONGLONG started = GetTickCount64();
    std::thread host([&] { broker::ServeBrokeredClipboard(pipe.server, [] { return false; }); });
    host.join();
    Check(GetTickCount64() - started < 5000, "idle host ends with its system server");
    CloseHandle(pipe.server);
    int32_t status = 0;
    std::vector<uint8_t> reply;
    Check(!broker::Exchange(pipe.client, broker::kState, {}, &status, &reply), "no answer after the host ended");
    CloseHandle(pipe.client);
  }
  std::puts("brokered clipboard host: write, sensitive write, state, read, clear, invalid request and flush "
            "on Windows' clipboard");
  return 0;
}
