// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// "Add to calendar" on Windows: an app's new event, written by
// com.gesher.server.CalendarEventIcs as an RFC 5545 iCalendar object, saved as an .ics file
// in the calendar-events folder of the user's Gesher profile and opened with the user's
// default app for .ics (Outlook, Windows Calendar). The app decides nothing more: the user
// saves or discards the event there.
//
// Cleanup: the calendar app reads the file after ShellExecuteExW returns, at a time Gesher
// cannot observe, so the file is kept for a day (kCalendarEventLifetime). Each new event
// first removes the folder's event files written more than a day before; a file no app
// opened is removed at once. Nothing else removes them: the files of the last events stay
// until the next "Add to calendar" a day or more later, or until the profile is removed
// (uninstalling the standard installation removes %LOCALAPPDATA%\Gesher).
#pragma once

#include <cstdint>
#include <string>

namespace dev {

// The size Gesher's desktop bridge carries for one request (desktop_filesystem_wire.h).
constexpr size_t kMaxCalendarEventChars = 32768;

// 24 hours, in FILETIME units (100 ns).
constexpr uint64_t kCalendarEventLifetime = 24ull * 60 * 60 * 10'000'000;

enum class CalendarEventOpen {
  kOpened,        // ShellExecuteExW accepted the file: the calendar app was started with it
  kInvalidEvent,  // not one VCALENDAR object of at most kMaxCalendarEventChars; nothing written
  kNoFolder,      // the user's event folder could not be created; nothing written
  kWriteFailed,   // the file could not be written; nothing opened
  kNotOpened,     // no app opened the file (no default .ics app, or it failed); file removed
};

// Writes `ics` to a new file in CalendarEventFolder() and opens it with the "open" verb.
CalendarEventOpen OpenCalendarEvent(const std::wstring& ics);

// The parts of OpenCalendarEvent, for the Windows host test (they launch nothing).

// Whether `ics` is what CalendarEventIcs writes: one object from "BEGIN:VCALENDAR" to
// "END:VCALENDAR", CRLF line ends, no NUL, at most kMaxCalendarEventChars.
bool IsCalendarObject(const std::wstring& ics);

// <profile>\calendar-events of the current user, created when missing (it inherits the
// profile's ACL); empty when it cannot be created or is not a plain directory. The profile
// is GESHER_PROFILE as a full path when it is set (an explicitly selected profile, or the
// portable package's Data folder: the launcher sets it, and the protected runtime passes
// its selected profile to its filesystem helper), otherwise %LOCALAPPDATA%\Gesher. The
// launcher always sets a full path; a relative GESHER_PROFILE gives no folder.
std::wstring CalendarEventFolder();

// A new "<GUID>.ics" in `folder` holding `ics` as UTF-8; empty on failure, with the
// Win32 error in `error` when it is not null.
std::wstring WriteCalendarEventFile(const std::wstring& folder, const std::wstring& ics,
                                    unsigned long* error);

// Removes the "*.ics" files of `folder` last written more than kCalendarEventLifetime
// before `now` (a FILETIME as uint64_t). Returns how many were removed.
int RemoveStaleCalendarEvents(const std::wstring& folder, uint64_t now);

}  // namespace dev
