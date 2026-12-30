// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
namespace gesher::binder::desktop_filesystem_wire {
constexpr uint32_t kMagic = 0x31534647, kVersion = 1, kMaxArguments = 256,
                   kMaxUnits = 32768, kMaxStrings = 65536,
                   kMaxReplyUnits = 8 * 1024 * 1024;
// The largest piece of a request written to the PIPE_NOWAIT data pipe at once.
constexpr uint32_t kWritePiece = 1024;
// How long the client waits for a location status or fix exchange, in ms
// (desktop_location.h's kFixBudget and the margins it reserves fit a fix
// inside the second).
constexpr uint32_t kLocationStatusWait = 5000, kLocationFixWait = 35000;
enum Operation : uint32_t {
  kStat = 1,
  kList,
  kCreate,
  kMove,
  kDelete,
  kSame,
  kOpen,
  kPick,
  kFrame,
  kOpenUrl,
  kUrlHandler,
  kPcRooted,
  kLocationStatus,
  kLocationFix,
  kFileTypeHandler,   // the user's default app for a file extension (".ics")
  kOpenCalendarEvent, // an iCalendar object opened with that app (calendar_event_win.h)
  kChoose             // the choice dialog in the user's session (desktop_choice_wire.h)
};
struct Request {
  uint32_t magic = kMagic, version = kVersion, operation = 0, flags = 0,
           count = 0;
};
struct Reply {
  uint32_t magic = kMagic, version = kVersion, status = 0, count = 0;
  uint64_t file = 0;
};
struct Ack {
  uint32_t magic = kMagic, version = kVersion;
};
} // namespace gesher::binder::desktop_filesystem_wire
