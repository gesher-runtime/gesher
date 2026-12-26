/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// Desktop-user host entry point for the private system server's Wi-Fi
// connection (Kind kWifi). Served by gesher-media-host.exe over the
// protocol in brokered_wifi_wire.h.
#pragma once
#include <windows.h>
#include <functional>

namespace gesher::net::wifi_broker {

void ServeBrokeredWifi(HANDLE pipe, const std::function<bool()>& live);

}  // namespace gesher::net::wifi_broker
