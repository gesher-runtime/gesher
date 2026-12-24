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

std::vector<uint8_t> TextFrame(const std::u16string& text) {
  broker::Snapshot clip;
  clip.has_text = true;
  clip.text = text;
  std::vector<uint8_t> frame;
  Check(broker::EncodeSnapshot(clip, &frame), "encode");
  return frame;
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

    // The app's clip again, then an unknown request: the host ends the connection.
    Ask(pipe.client, broker::kWrite, TextFrame(from_app), broker::kOk);
    Ask(pipe.client, 99, {}, broker::kInvalid);
    host.join();
    CloseHandle(pipe.client);
    CloseHandle(pipe.server);
  }
  // The host's publication was flushed when it ended: the clip outlives it.
  Check(WindowsText() == from_app, "clip kept after the host ended");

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
  std::puts("brokered clipboard host: write, state, read, clear, invalid request and flush on Windows' clipboard");
  return 0;
}
