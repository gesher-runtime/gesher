/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The two ends of brokered_bluetooth_radio_wire.h's protocol over binderd's
// connection (docs/bluetooth.md): the desktop-user media host serves it
// (Kind kBluetoothRadio), the private system server's Windows backend asks it
// for the radio's state and switch, and for classic inquiries. Both ends make
// the same Windows calls, bluetooth_win.cc's ReadLocalRadio, SwitchLocalRadio
// and InquireLocal. RFCOMM sockets (#966) are made in the host too
// (ConnectLocalRfcomm, ListenLocalRfcomm) and relayed (brokered_bluetooth_rfcomm.h).
#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "bluetooth.h"
#include "brokered_bluetooth_radio_wire.h"
#include "brokered_bluetooth_rfcomm.h"

namespace gesher::devices::bluetooth {

// The radio's state and switch, read and made in this process with
// Windows.Devices.Radios (bluetooth_win.cc). SwitchLocalRadio asks
// RequestAccessAsync first and switches only when it answers Allowed.
radio_broker::State ReadLocalRadio();
radio_broker::Switch SwitchLocalRadio(bool on);
// A classic inquiry of about `seconds` in this process with BluetoothApis'
// BluetoothFindFirstDevice (bluetooth_win.cc).
radio_broker::Inquiry InquireLocal(int seconds);
// An RFCOMM socket connected, or a listener registered in SDP, in this process
// with Winsock (bluetooth_win.cc), as the host's relay's sockets: null with
// *answer's failure and step, else *answer S_OK and the channel. A connect
// gives up after 60 s (WSAETIMEDOUT), or with E_ABORT once keep_going answers false.
std::unique_ptr<radio_broker::rfcomm::HostSockets> ConnectLocalRfcomm(
    const radio_broker::RfcommConnect& request, const std::function<bool()>& keep_going,
    radio_broker::RfcommAnswer* answer);
std::unique_ptr<radio_broker::rfcomm::HostSockets> ListenLocalRfcomm(
    const radio_broker::RfcommListen& request, radio_broker::RfcommAnswer* answer);

namespace radio_broker {

inline Uuid UuidOf(const GUID& g) {
  Uuid u{};
  for (int i = 0; i < 4; ++i) u[i] = static_cast<uint8_t>(g.Data1 >> (24 - 8 * i));
  u[4] = static_cast<uint8_t>(g.Data2 >> 8);
  u[5] = static_cast<uint8_t>(g.Data2);
  u[6] = static_cast<uint8_t>(g.Data3 >> 8);
  u[7] = static_cast<uint8_t>(g.Data3);
  for (int i = 0; i < 8; ++i) u[8 + i] = g.Data4[i];
  return u;
}
inline GUID GuidOf(const Uuid& u) {
  GUID g{};
  g.Data1 = (static_cast<unsigned long>(u[0]) << 24) | (static_cast<unsigned long>(u[1]) << 16) |
            (static_cast<unsigned long>(u[2]) << 8) | u[3];
  g.Data2 = static_cast<unsigned short>((u[4] << 8) | u[5]);
  g.Data3 = static_cast<unsigned short>((u[6] << 8) | u[7]);
  for (int i = 0; i < 8; ++i) g.Data4[i] = u[8 + i];
  return g;
}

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
// RFCOMM in the host (#966): the installed device's system server may not make
// AF_BTH sockets (Winsock answers WSAEACCES in its AppContainer). Each client
// socket, and each listener with the connections it accepts, has a connection
// (a host) of its own, at most 32 at once in this process (then
// HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES)). OpenRfcomm's socket asks
// the host on Connect(), which Close() ends with E_ABORT; reads, writes,
// accepts and closes behave as the Winsock backend's. A failure's step is
// bluetooth.h's LastRfcommFailure.
std::shared_ptr<Socket> OpenRfcomm(uint64_t address, const GUID& uuid, int channel, bool secure,
                                   HRESULT* hr);
std::shared_ptr<Server> ListenRfcomm(const std::wstring& name, const GUID& uuid, bool secure,
                                     HRESULT* hr);
// Whether this process is one of the installed device's other processes (its
// apps): their AppContainer has no bluetooth capability, so the radio's state
// and switch come from the system server's gesher.bluetooth instead
// (bluetooth.h's RadioFromSystemServer).
bool FromSystemServer();

}  // namespace radio_broker
}  // namespace gesher::devices::bluetooth
