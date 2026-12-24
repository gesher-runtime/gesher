/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The two ends of brokered_clipboard_wire.h's protocol over binderd's
// connection: the desktop-user media host serves it (Kind kClipboard), the
// private system server's WindowsHost natives ask it.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include <functional>
#include <vector>

namespace gesher::windows::clipboard_broker {

// Desktop-user host: answers requests until the pipe breaks or live() is
// false (binderd's answer for the system server that asked). The host keeps
// one publisher lease, so the clip it last wrote is flushed when it ends.
void ServeBrokeredClipboard(HANDLE pipe, const std::function<bool()>& live);

// Private system server: one request and its reply over an open connection.
// False when the connection failed and must be reopened.
bool Exchange(HANDLE pipe, uint32_t op, const std::vector<uint8_t>& payload,
              int32_t* status, std::vector<uint8_t>* reply);

}  // namespace gesher::windows::clipboard_broker
