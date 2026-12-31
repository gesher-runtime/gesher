/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The two ends of brokered_bluetooth_radio_wire.h's protocol over binderd's
// connection (docs/bluetooth.md): the desktop-user media host serves it
// (Kind kBluetoothRadio), the private system server's Windows backend asks it
// for the radio's state and switch, and for classic inquiries. Both ends make
// the same Windows calls, bluetooth_win.cc's ReadLocalRadio, SwitchLocalRadio
// and InquireLocal.
#pragma once
#include <windows.h>

#include <atomic>
#include <functional>

#include "brokered_bluetooth_radio_wire.h"

namespace gesher::devices::bluetooth {

// The radio's state and switch, read and made in this process with
// Windows.Devices.Radios (bluetooth_win.cc). SwitchLocalRadio asks
// RequestAccessAsync first and switches only when it answers Allowed.
radio_broker::State ReadLocalRadio();
radio_broker::Switch SwitchLocalRadio(bool on);
// A classic inquiry of about `seconds` in this process with BluetoothApis'
// BluetoothFindFirstDevice (bluetooth_win.cc).
radio_broker::Inquiry InquireLocal(int seconds);

namespace radio_broker {

// Desktop-user host (gesher-media-host.exe): answers requests until the pipe
// breaks, live() (binderd's answer for the system server that asked) is false,
// a request is invalid, or 30 s pass with no request.
void ServeBrokeredBluetoothRadio(HANDLE pipe, const std::function<bool()>& live);

// Private system server (built with GESHER_BLUETOOTH_RADIO_BROKER_CLIENT):
// whether this process asks the host, and the two requests. False with
// *failure when the host could not be asked: ERROR_PIPE_NOT_CONNECTED (no
// connection) or ERROR_BROKEN_PIPE (it broke) as HRESULTs, ERROR_TIMEOUT's
// when it did not answer in time, E_UNEXPECTED for an answer that is not a
// valid one. Apart from the host's kFailed, the connection is then closed and
// opened again on the next call.
bool Brokered();
bool QueryState(State* out, HRESULT* failure);
bool RequestSwitch(bool on, Switch* out, HRESULT* failure);
// A classic inquiry of `seconds` (1..kMaxInquirySeconds) in the host, on a
// connection of its own (a second host process) that closes when it answers,
// so that the radio's state is still read meanwhile. One at a time in this
// process. *cancel ends the wait early: true with S_OK and no devices; that
// host's inquiry still runs to its end, and the next request waits for it
// (or for its deadline) first, so no two run at once. Failures as above.
bool RequestInquiry(int seconds, const std::atomic<bool>* cancel, Inquiry* out, HRESULT* failure);
// Whether this process is one of the installed device's other processes (its
// apps): their AppContainer has no bluetooth capability, so the radio's state
// and switch come from the system server's gesher.bluetooth instead
// (bluetooth.h's RadioFromSystemServer).
bool FromSystemServer();

}  // namespace radio_broker
}  // namespace gesher::devices::bluetooth
