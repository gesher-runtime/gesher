/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The two ends of brokered_bluetooth_radio_wire.h's protocol over binderd's
// connection (docs/bluetooth.md): the desktop-user media host serves it
// (Kind kBluetoothRadio), the private system server's Windows backend asks it
// for the radio's state and switch, for classic inquiries and for the paired
// devices. Both ends make the same Windows calls, bluetooth_win.cc's
// ReadLocalRadio, SwitchLocalRadio, InquireLocal and ListBondedLocal. RFCOMM
// sockets (#966) are made in the host too (ConnectLocalRfcomm,
// ListenLocalRfcomm) and relayed (brokered_bluetooth_rfcomm.h), and so are LE
// scans' watchers (#1026: ScanLocal, brokered_bluetooth_le_scan.h).
#pragma once
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "bluetooth.h"
#include "brokered_bluetooth_le_scan.h"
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
// Windows' paired devices, classic and LE, listed in this process with
// DeviceInformation (bluetooth_win.cc's own listing, which watches their
// connections for WaitLocalChange).
radio_broker::BondedList ListBondedLocal();
// An LE scan's BluetoothLEAdvertisementWatcher started in this process
// (bluetooth_win.cc's own): null with *hr's failure, else S_OK.
std::shared_ptr<Scan> ScanLocal(bool active, HRESULT* hr);
// Waits up to timeoutMs for a change Windows announces in this process (the
// radio's state, whose StateChanged it listens to from then on, or the connection
// of a device ListBondedLocal listed: bluetooth_win.cc's own signal), looking at
// stop() about every 50 ms: true when one came.
bool WaitLocalChange(int timeoutMs, const std::function<bool()>& stop);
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

// An advertisement and a paired device as they cross the connection, and back.
static_assert(kKindClassic == kClassic && kKindLowEnergy == kLowEnergy);
inline le_scan::Report ReportOf(const Advertisement& a) {
  const auto i16 = [](int v) {
    return static_cast<int16_t>((std::max)(-32768, (std::min)(32767, v)));
  };
  le_scan::Report r;
  r.address = a.address;
  r.address_type = a.addressType == 1 ? 1 : 0;
  r.rssi = i16(a.rssi);
  r.tx_power = i16(a.txPower);
  r.flags = static_cast<uint8_t>((a.connectable ? le_scan::kConnectable : 0) |
                                 (a.scanResponse ? le_scan::kScanResponse : 0) |
                                 (a.legacy ? le_scan::kLegacy : 0));
  r.data = a.data;
  return r;
}
inline Advertisement AdvertisementOf(const le_scan::Report& r) {
  Advertisement a;
  a.address = r.address;
  a.addressType = r.address_type;
  a.rssi = r.rssi;
  a.txPower = r.tx_power;
  a.connectable = (r.flags & le_scan::kConnectable) != 0;
  a.scanResponse = (r.flags & le_scan::kScanResponse) != 0;
  a.legacy = (r.flags & le_scan::kLegacy) != 0;
  a.data = r.data;
  return a;
}
inline Paired PairedOf(const Device& d) {
  Paired p;
  p.address = d.address;
  p.kind = static_cast<uint8_t>(d.kind & (kKindClassic | kKindLowEnergy));
  p.address_type = d.addressType == 1 ? 1 : 0;
  p.class_of_device = d.classOfDevice;
  p.connected = d.connected;
  p.name = d.name;
  for (const GUID& g : d.uuids) p.uuids.push_back(UuidOf(g));
  return p;
}
inline Device DeviceOf(const Paired& p) {
  Device d;
  d.address = p.address;
  d.addressType = p.address_type;
  d.name = p.name;
  d.classOfDevice = p.class_of_device;
  d.kind = p.kind;
  d.bonded = true;
  d.connected = p.connected;
  for (const Uuid& u : p.uuids) d.uuids.push_back(GuidOf(u));
  return d;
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
// The paired devices (#1026), listed in the host on the listing's own kept
// connection, so that a listing (up to 60 s) never holds up the radio's state
// or switch (sent again once on a new connection when the kept one turned out
// dead, as a state query). It ends a RequestChangeWait that holds the connection
// first. Failures as above.
bool RequestBonded(BondedList* out, HRESULT* failure);
// A wait of up to timeoutMs (at most kMaxChangeWaitMs) for a change the host
// hears Windows announce (#1026): the radio's state, or the connection of a device
// its last listing listed. On the listing's connection; it ends early, *changed
// false, when cancel() turns true or a RequestBonded waits for the connection
// (both looked at every 20 ms). Failures as above (the caller then waits itself).
bool RequestChangeWait(int timeoutMs, const std::function<bool()>& cancel, bool* changed,
                       HRESULT* failure);
// An LE scan (#1026): the system server's AppContainer may not run Windows'
// advertisement watcher (it stops, Aborted, as it starts). One connection (a
// host) for each mode, active or passive, runs a watcher there and carries its
// reports to every scan of that mode in this process (brokered_bluetooth_le_scan.h's
// Feed); it closes le_scan::kLingerMs after the last of them stops, and a scan
// of that mode that starts meanwhile takes it up again. A start holds only its
// mode's lock, so a passive scan's start never waits for an active one's
// handshake (up to 20 s), nor the other way round. Null with *hr: the host's
// watcher's failure, or the host's as RequestInquiry's failures. A scan's Error()
// is Windows' when it stopped the watcher, else ERROR_BROKEN_PIPE's HRESULT
// (or E_UNEXPECTED for a frame that breaks the protocol) when the connection ended.
std::shared_ptr<Scan> StartLeScan(bool active, HRESULT* hr);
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
