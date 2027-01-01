// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The window station and desktop rights PrepareRuntimeDesktop
// (protected_identity.cc) grants an isolated app's private identity and the
// runtime capability on the user's interactive desktop. Header-only, so the
// Windows probe that qualifies these rights
// (probes/windows4/hook_isolation_probe.cc) grants exactly the same masks.
#pragma once
#include <windows.h>

namespace gesher::usb_storage {

// GDI initialization for the private AppContainer requires READ_CONTROL on
// the station (docs/research/user32-private-launch-2026-11-27.md).
inline constexpr ACCESS_MASK kRuntimeStationAccess = WINSTA_ACCESSCLIPBOARD | WINSTA_ACCESSGLOBALATOMS |
    WINSTA_ENUMDESKTOPS | WINSTA_ENUMERATE | WINSTA_READATTRIBUTES | WINSTA_READSCREEN | READ_CONTROL;

// Windows' text services (TSF) set window hooks on their own threads, which
// needs DESKTOP_HOOKCONTROL; without TSF, WebView2's browser process crashes
// on mouse clicks (issue #915). The right also lets the holder ask for hooks
// beyond its own threads. Those must not reach other programs' input:
// windows4_hook_isolation_probe asserts on Windows that an isolated app with
// these rights cannot observe another process's input or messages through
// low-level, global or other threads' hooks (docs/webview.md).
inline constexpr ACCESS_MASK kRuntimeDesktopAccess = DESKTOP_CREATEMENU | DESKTOP_CREATEWINDOW |
    DESKTOP_ENUMERATE | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_HOOKCONTROL;

}  // namespace gesher::usb_storage
