# Bluetooth (bluetooth track)

Design: [0085](decisions/0085-bluetooth-host-radio.md). Tests:
`tests/windows/tracks/61-bluetooth.ps1` with `gesher.services.BluetoothHostTest`
(services-tests.dex), and `.github/workflows/bluetooth.yml` with
`tests/bluetooth/bluetooth_probe.cc` (the backend alone).

## Pieces

| Piece | Where |
|---|---|
| Backend interface | `compat/devices/bluetooth.h` (adapter, paired devices, inquiry, SDP service classes, LE scan, GATT client, RFCOMM client and listener) |
| Windows backend | `compat/devices/bluetooth_win.cc`: Windows.Devices.Bluetooth, .Advertisement, .GenericAttributeProfile, Windows.Devices.Radios and Windows.Devices.Enumeration through their ABI (winrt.h); BluetoothApis.dll (inquiry, loaded at run time); Winsock AF_BTH (RFCOMM, WSASetService) |
| Radio broker (installed device) | `compat/devices/brokered_bluetooth_radio.{h,cc}`, `brokered_bluetooth_radio_wire.h`, `brokered_bluetooth_rfcomm.h` and `brokered_bluetooth_le_scan.h`: the private system server's radio state and switch, its classic inquiries, its paired devices, its RFCOMM sockets and its LE scans' watchers, through `binderd` and the desktop-user media host (`gesher-media-host.exe`, Kind `kBluetoothRadio`) |
| Apps' operations broker (installed device) | `app/java/com/gesher/server/BluetoothBroker.java` (`gesher.bluetooth.broker`, in `Services.create`): the adapter's name and LE features, LE scans, GATT and RFCOMM of the apps, run in the system server; `WindowsBluetooth`'s `native*` methods dispatch to it, its natives are `raw*` |
| Test radio | `compat/devices/bluetooth_test.cc`, chosen by `GESHER_BLUETOOTH_TEST=1` |
| JNI | `compat/devices/bluetooth_jni.cc` (`com.gesher.server.WindowsBluetooth`, registered by `register_gesher_devices`) |
| Java bridge | `app/java/com/gesher/server/WindowsBluetooth.java` |
| System side | `app/java/com/gesher/server/BluetoothManagerService.java` (`gesher.bluetooth`, in `Services.create`) |
| Module API | `app/java/android/bluetooth/` (see its README) |

## What apps get

- **System features**: `FEATURE_BLUETOOTH` when Windows has an adapter (looked at when
  the system server starts), `FEATURE_BLUETOOTH_LE` when it also reports LE support; both
  absent without a radio (the CI runners). `hasSystemFeature`, `getSystemAvailableFeatures`
  and the features cache in shared memory agree.
- **Adapter**: present when Windows has a radio (WinRT `BluetoothAdapter.GetDefaultAsync`).
  `getState()`/`isEnabled()` follow Windows' radio (Settings, Bluetooth on/off).
  `getName()` is the computer name; `getAddress()` is `02:00:00:00:00:00` as on Android.
  `enable()`/`disable()` ask Windows (`Radio.SetStateAsync`, after `RequestAccessAsync`);
  apps targeting API 33+ get false, as on Android. Without a Radio object (Windows.Devices.
  Radios unavailable) the state comes from BluetoothApis (a local radio is listed only
  while it is on). The log's adapter line names where the state came from
  (`radio state N (Windows.Devices.Radios)` or `(BluetoothApis)`), and each switch logs
  RequestAccessAsync's and SetStateAsync's raw RadioAccessStatus (-1: not reached) and
  which process asked Windows (on the installed device, gesher-media-host).
- **Radio on the installed device**: there `system_server` runs in an AppContainer with
  the `bluetooth` capability but no radio control, where Windows answers
  `RequestAccessAsync`/`SetStateAsync` with `E_ACCESSDENIED` and the radio's state cannot
  be read, so apps saw the radio off and `ACTION_REQUEST_ENABLE` always failed after the
  user allowed it (#966). The Windows backend therefore takes only the radio's on/off
  state and its switch from the desktop-user media host (`gesher-media-host.exe`, Kind
  `kBluetoothRadio`): `binderd` admits only the system server (`wire::kBluetoothRadio`)
  and relays `compat/devices/brokered_bluetooth_radio_wire.h`, whose two requests are
  the state (`{present, on, path, RadioState, HRESULT}`) and a switch on or off
  (`{RequestAccessAsync's and SetStateAsync's RadioAccessStatus, HRESULT}`). The host
  runs the backend's own calls (`ReadLocalRadio`, `SwitchLocalRadio`) as the desktop
  user and checks every request and its own answers strictly; the system server checks
  each reply again. Every Android permission check, the API 33 rule and the user's
  consent stay in `BluetoothManagerService` and `BluetoothRequests`. The system server
  never asks Windows.Devices.Radios for the radio itself, not even through
  `BluetoothAdapter.GetRadioAsync` when it reads the adapter: its AppContainer may not
  activate the radio's broker (`PerAppRuntimeBroker`), and Windows logged each refusal
  as DCOM event 10016 in the System log, about every 10 s while the watch polled (#991).
  The connection opens on first use and is kept while the service polls; the host ends
  after 30 s without a request. A state query is sent again once, on a new connection, only when
  the kept one turned out dead; a timeout or a malformed answer is not retried, and a
  switch never is. When the host cannot be asked, a state read falls back to the system
  server's own reading through BluetoothApis (a local radio is listed only while it is
  on; from the AppContainer it may see none, and so the radio off), and a switch's log
  line says that the host could not be reached, did not answer in time or gave no valid answer. In the
  system server the adapter's other properties are still its own calls; classic inquiry
  (discovery), the paired devices and the LE scans' watchers are the host's too, below.
- **Classic inquiry on the installed device** (#951): every discovery in the system
  server found nothing, not even paired earbuds that Windows had connected and played
  to, which BluetoothApis' `BluetoothFindFirstDevice` lists with its
  `fReturnConnected`/`fReturnAuthenticated` flags without an inquiry: it evidently lists
  no local radio from the AppContainer (as for the radio's state, above), and the log
  could not tell that from an empty room. The backend therefore asks the media host for
  the inquiry (`kInquiry`): `binderd` admits the same caller as for the radio (the
  system server, `wire::kBluetoothRadio`), and the host runs the backend's own call
  (`InquireLocal`, the same `BluetoothFindFirstDevice` as elsewhere) as the desktop user.
  The request is the inquiry's length only (1 to 30 s; discovery asks 10); the reply is
  `{HRESULT, count, count x {address, class of device, bonded and connected flags, UTF-8
  name}}`, at most 128 devices, names of at most 744 bytes (BLUETOOTH_DEVICE_INFO's 248
  UTF-16 units) and 64 KiB in all. The host leaves out what breaks them (an address of 0
  or past 48 bits, a class past 24 bits, a repeated address, the devices past either
  bound; a name that is not UTF-8 goes as none) and never sends a success code other than
  S_OK, or a failure with devices; the system server refuses a reply that breaks any of
  these rules, whole. Each inquiry has a connection, and so a host process, of its own,
  closed when it answers, so that the radio's state is still read on the kept connection
  meanwhile; one runs at a time. `cancelDiscovery()` ends the wait at once; that host's
  inquiry still runs to its end (Windows' call cannot be cut short), and the next
  inquiry waits for it, or for its deadline, before it starts, so that two never run at
  once. The wait for an answer is the inquiry's length and 20 s; a host that cannot be
  asked is the inquiry's failure (no fallback to the AppContainer's own call, which finds
  nothing): `HRESULT_FROM_WIN32(ERROR_PIPE_NOT_CONNECTED)`, `ERROR_BROKEN_PIPE`'s,
  `ERROR_TIMEOUT`'s, or `E_UNEXPECTED` for an invalid answer. Android's checks
  (BLUETOOTH_SCAN, or BLUETOOTH_ADMIN below 31, and the radio on) stay in
  `BluetoothManagerService`. The host learns no more than the inquiry's length, and gives
  the system server the devices around the PC that answer an inquiry and those Windows
  lists as paired, connected or remembered, as Windows gives them to any desktop program.
- **Paired devices and LE scans on the installed device** (#1026): from the system
  server's AppContainer, Windows' `BluetoothLEAdvertisementWatcher` stopped (status
  Aborted) as it started, so every app's LE scan failed with `HRESULT 0x800710DF`
  (`ERROR_DEVICE_NOT_AVAILABLE`, the backend's answer to a watcher that is Aborted right
  after `Start()`), although the host read the radio on; and apps got no paired devices
  from its `DeviceInformation` listing, while the same listing as the desktop user found
  them (a listing that failed read as S_OK with none, so the log could not tell which).
  Both now run in the media host, as discovery does, and apps still get no Windows
  Bluetooth permission of their own.
  - *Paired devices*: `kBonded` on a kept connection of its own, not the radio state's,
    so that a listing (up to 60 s) never holds up a state query or a switch (sent again
    once, on a new connection, when the kept one turned out dead, as a state query). The
    host runs the backend's own listing (`ListBondedLocal`: classic and LE selectors,
    merged by address, with the SDP service classes of classic records) and answers
    `{HRESULT, count, count x {address, kind (classic, LE or both), address type, class
    of device, connected, UTF-8 name, count x service class UUID}}`: at most 1024 devices
    and 256 service classes each (`BluetoothManagerService`'s `MAX_BONDED_DEVICES` and
    `MAX_DEVICE_UUIDS`), names of at most 744 bytes, and 256 KiB in all. The host leaves
    out what it cannot send (an address of 0 or past 48 bits, a kind or address type or
    class out of range, a repeated address or service class, service classes past 256,
    as the service's answer to apps does; a name that is not UTF-8 goes as none), and
    never sends a success code other than S_OK, or a failure with devices; a listing
    that the count or the size would cut goes as `HRESULT_FROM_WIN32(ERROR_MORE_DATA)`
    with none, never as a part of it. The system server refuses a reply that breaks any
    rule, whole. A host that cannot be asked is the listing's failure (its HRESULT as for
    an inquiry).
  - *A listing that fails*, everywhere (the developer device and portable runs too):
    the backend's listing is a failure, with no devices, when either of its two
    listings could not be made (the selector's statics, the selector or `FindAllAsync`
    failed); before, it read as S_OK with what the other found, or with none. A device
    that is listed but cannot be opened is still left out, as before. The watch then
    keeps the paired devices of its last look while the radio stays on (no BOND_NONE or
    ACL_DISCONNECTED for a listing that could not be made, then BONDED again); when there
    is no such look (the watch's first, or the one that saw the radio come on), the
    paired devices are unknown until a listing works, and that listing is the baseline,
    as a first look is: no BOND_STATE_CHANGED for the devices paired all along (only for
    one that `createBond()` was pairing), and after a failed first look no ACL_CONNECTED
    either. Apps get no paired devices while they are unknown.
  - *Connections and the radio, promptly*: the system server's AppContainer does not
    list the paired devices, and does not read the radio, so it hears neither's changes.
    The host that lists them (the listing's connection) watches their
    `ConnectionStatusChanged`, as the backend's own listing does, and the radio's
    `StateChanged`, and the watch's wait between looks is the host's: `kWaitChange`
    (`{timeout ms}` -> `{changed}`, at most 15 s) answers at a change, at the time-out,
    or at once after the system server's `kWaitCancel`, which it sends when a listing is
    asked meanwhile or the system server itself signals a change (a pairing made through
    `createBond()`); a cancel that crosses the wait's answer is dropped, and any other
    frame during a wait ends the connection. So a device's connection or disconnection
    (ACL, the A2DP and headset proxies' CONNECTION_STATE_CHANGED) and a switch made in
    Windows Settings reach apps as on the developer device. A host that cannot be asked
    leaves the system server's own wait: the watch still looks every 10 s.
  - *LE scans*: `kLeScan` (`{active}` -> `{HRESULT}`) on a connection, and so a host
    process, of its own, which runs the backend's own watcher (`ScanLocal`, the same
    `BluetoothLEAdvertisementWatcher` and report rebuilding as elsewhere) and, after
    S_OK, carries its reports in the frames of `brokered_bluetooth_le_scan.h`: each
    report `{address, address type, RSSI, TX power, connectable/scan response/legacy,
    AD structures of at most 1650 bytes}` (the host leaves out a larger one, as
    `BluetoothBroker` does), and Windows' stop of the watcher (its `BluetoothError` as
    the backend's scans report it) as the last frame; a second stop, or anything after
    it, ends the connection. The system server keeps one such connection for each mode
    (active, passive; apps' scans are all active) and hands each report to every scan of
    that mode in the system server, as each would have had from a watcher of its own;
    each scan holds at most 2048 reports, the oldest dropped, as before. The connection
    closes, which stops the host's watcher, 5 s after the last of its scans stops, and a
    scan of that mode that starts meanwhile takes it up again (apps' scans cycle, and the
    app-side scanner stops its native scan whenever its last scan stops); the next scan
    after that opens a new one. Windows' stop ends every scan of the connection with
    Windows' error; a connection that breaks ends them with
    `HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE)` (`E_UNEXPECTED` for a frame that breaks the
    protocol). A scan's start waits for the host's answer (up to 20 s), holding only its
    own mode's lock; one that cannot be asked is the start's failure (as for an
    inquiry). The host writes its reports as the pipe takes them, at most 32 KiB at a
    time; its watcher's queue (2048, the oldest dropped) holds them meanwhile, and the
    host ends the scan when the system server takes nothing for 10 s, when it sends
    anything, or when `binderd` answers that it is no longer live. Neither the host nor
    the system server filters: the reports reach `BluetoothBroker` and from it the apps'
    processes, whose `BluetoothLeScanner` applies each scan's filters, as before; the
    system server keeps every Android check (BLUETOOTH_SCAN, the location rule, offload
    settings). When the radio goes off under a scan, Windows stops the watcher with
    `BluetoothError.RadioNotAvailable` (`HRESULT 0x80040201`), and the app-side scanner
    ends its scans silently, as Android does, although the installed device's apps may
    still read the radio on (the system server's look): other stops still fail them with
    `SCAN_FAILED_INTERNAL_ERROR`.
  - *Costs*: two host processes kept while the watch runs (the radio state's and the
    listing's), and for LE scans one host per mode while any scan of that mode runs and
    for 5 s after, so at most two, plus, for a moment, one that is closing while a new
    one for the same mode starts (after the linger, or after Windows stopped the last
    watcher). The host's watcher scans those 5 s more.
- **RFCOMM on the installed device** (#966): Winsock refuses AF_BTH sockets in the
  system server's AppContainer, even with the `bluetooth` capability: every
  `listenUsingRfcommWithServiceRecord` failed with HRESULT 0x8007271D (WSAEACCES), and a
  connect would have too. As for discovery, the system goes through the media host and
  apps get no Windows Bluetooth permission of their own. Each client socket, and each
  listener with the connections it accepts, has a `kBluetoothRadio` connection, and so a
  host process, of its own: its first request, `kRfcommConnect` (`{address, UUID,
  channel (0: by UUID), secure}`) or `kRfcommListen` (`{secure, UUID, UTF-8 name of at
  most 768 bytes}`), makes the socket as the desktop user with the backend's own calls
  (`ConnectLocalRfcomm`, `ListenLocalRfcomm`: the same socket, security options, bind,
  listen and `WSASetService` as elsewhere), and the answer is `{HRESULT, step, channel}`.
  After S_OK the connection carries that socket's bytes in the frames of
  `brokered_bluetooth_rfcomm.h` until the system server closes it: data of at most 16 KiB
  a frame, credits, the host's end of a stream (0 at the remote's end, else Winsock's
  error), its accepted connections (`{stream, remote address}`), and the system server's
  close of a stream or of the listener. Each direction of each stream has a 64 KiB
  window: neither side sends a stream's bytes past what the other has credited back, so
  neither holds more than 64 KiB of it, a slow remote blocks the app's write as a full
  socket would, and a stream the app does not read stops only its own socket's reads. A
  listener's host holds at most 32 open sockets (the broker's per-process socket limit,
  counting those still writing a closed stream's last bytes) and does not call `accept`
  past it, so further connections stay in Windows' listen queue (and Windows refuses
  those past its backlog) until one ends. The system server holds at most 32 accepted
  connections the app has not taken yet (ended ones too, each with at most 64 KiB): it
  closes one more at once, so its remote sees the connection close. When the app closes a
  stream, the host sends nothing more of it and discards what its socket still reads, but
  writes the app's bytes it still holds (a write returns once its bytes are on their way,
  so a write then close, as a printer's job, leaves up to 64 KiB there), then shuts the
  socket's sending side down and closes it; once the connection itself ends, every
  stream does the same. A socket that has not taken its bytes within 10 s is closed as it
  is. A listener's `accept` that fails for one connection does not end the listener: the
  host tries again after a pause (50 ms, doubling up to 1 s while it recurs); only an
  error of the listener itself (WSAENETDOWN, WSAENOTSOCK, WSAEINVAL, WSAEFAULT,
  WSAEOPNOTSUPP) ends it. A connect whose channel Windows does not tell (`getpeername`
  failed) stays connected with the channel asked for, 0 for one by UUID, as the Winsock
  backend's own sockets. The host reads the system server's frames even while its own
  wait for room, so neither side's writes can wait on the other's. Both ends check every
  frame (types, sizes, streams announced in order, windows, nothing after a stream's
  end) and end the connection on any break; frames for a stream already finished on the
  receiving side are dropped. Reads, writes, `Available`, accepts and their time-outs,
  and closes behave as the Winsock backend's: a read gives what arrived, then 0 at the
  end of the stream or Winsock's error (WSAECONNABORTED once the connection itself
  broke); a write after the remote's end fails (WSAECONNRESET); `Close()` ends a blocked
  read (0), write (WSAENOTCONN), accept or connect (E_ABORT), and closing a listener
  closes the connections it accepted that the app did not take, while those it took go
  on. The host ends when the system server closes the connection or dies, or when the system server
  takes nothing for 10 s, once its streams have written what they hold (at most 10 s
  more); a connect gives up after 60 s. The system server holds at most 32 such
  connections at once, for all apps together (then
  `HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES)`). Costs: each connection is a
  `gesher-media-host.exe` process of its own (one of the 128 media-host processes the
  runtime session runs at once, so RFCOMM may take up to 32 of them, and a closed
  connection's host stays up to 10 s more while it writes its last bytes), with one
  thread there and a reader thread in the system server; both sides poll their pipe,
  backing off to 16 ms when idle, so a byte that arrives after a quiet spell may wait up
  to about 32 ms for the round trip.
  `BluetoothBroker` keeps every Android check (BLUETOOTH_CONNECT, its handle limits) and
  the app-facing API is unchanged; portable runs, the developer device and the test
  radio keep their own Winsock sockets. The log names the step that failed:
  `bluetooth: RFCOMM listen (uuid ..., secure): HRESULT 0x8007271D, ch 0; bind failed:
  10013` (with ` (in the media host)` when the host made the call, `HRESULT 0x...` in
  place of Winsock's number when the host's failure is no Winsock error, such as E_ABORT,
  or `media host not reached: HRESULT ...` when it could not be asked), and the same tail
  after an open's or a connect's line.
- **Apps on the installed device**: an isolated app's AppContainer has no `bluetooth`
  capability at all, so apps do not ask Windows for the radio either. An app run
  unisolated (`GESHER_ISOLATION_APPROVED`) runs as the desktop user without an
  AppContainer and could ask Windows, but takes the radio from the system server too, so
  that every app on the device sees it as the system's broadcasts report it. `WindowsBluetooth.
  radioFromSystemServer()` (natively `binder_endpoint::ReadsBluetoothRadioFromSystemServer`:
  a protected endpoint that is not the system server) makes `BluetoothHost` take the
  adapter's presence and the radio's state from `gesher.bluetooth` (`STATE`: the watch's
  last look, the same one its `ACTION_STATE_CHANGED` broadcasts follow, so
  `isEnabled()` agrees with them) and the paired devices too (`BONDED`: the watch's
  list, BLUETOOTH_CONNECT or BLUETOOTH below API 31, as the module's
  `getBondedDevices`). The watch publishes a state together with its paired devices,
  before it broadcasts the change (it reads the radio again after Windows lists them, and
  a radio switched off meanwhile is looked at again, at most 3 times; a switch off and on
  again between the two readings is caught by the watch's next look, which Windows'
  change signal starts at once; `tools/test_bluetooth_watch_contracts.py`),
  and `BONDED` before the watch's first look lists
  Windows' paired devices itself, so an app that reads the radio on never gets an empty
  list only because the watch has not looked yet. The app's process keeps the service's
  binder, and `STATE`'s answer for 100 ms: there is no hook in the app's broadcast
  delivery to drop it on `ACTION_STATE_CHANGED`, so a receiver reads the new state unless
  the process read it less than 100 ms before; the app's own `enable()`/`disable()` drops
  it at once. `enable()`/`disable()` and `ACTION_REQUEST_ENABLE` already go
  through the system server (its consent and the host), and an app never switches the
  radio itself there. A change made in Windows Settings reaches apps when the watch next
  looks (at once when Windows signals it, as the media host hears it, else within its
  10 s poll). The developer device, portable
  runs and the test radio are unchanged: there apps read Windows themselves.
- **Apps' Bluetooth operations on the installed device**: the adapter's name and LE
  features, LE scans (`BluetoothLeScanner`), GATT (`BluetoothGatt`) and RFCOMM sockets
  and listeners (`BluetoothSocket`, `BluetoothServerSocket`) run in the system server,
  whose AppContainer has the `bluetooth` capability, through `gesher.bluetooth.broker`
  (`BluetoothBroker`); the system server's own scan watchers and RFCOMM sockets are the
  media host's (above). Apps are not given the capability. With `radioFromSystemServer()`,
  `WindowsBluetooth`'s `native*` calls go to the broker, which makes the same native
  calls (`raw*`) and answers with the natives' own values (HRESULTs, GATT statuses,
  bytes, the negated Winsock error at a stream's end), so the android.bluetooth classes
  are unchanged. Classic discovery, bonding and SDP refreshes already ran in the system
  server (`gesher.bluetooth`); `fetchUuidsWithSdp()` without that service answers false
  there instead of asking Windows. Elsewhere apps call their natives, as before.
  - *Handles* are the broker's, owned by the calling process (pid and uid): another
    process's PULL, SUBMIT, QUERY or CLOSE treats them as unknown. A process attaches a
    sink binder once (`ATTACH`); its death closes all its handles. A process holds at
    most 4 scans, 32 GATT connections, 32 RFCOMM sockets (connected or accepted) and 8
    listeners; an app (a uid, all its processes) at most 128 handles, so that a
    multi-process app cannot take them all; and 512 handles exist at most. One more is
    refused (`HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES)`); a connection a listener
    would accept past them is closed. A closed handle counts against all three until its
    native close (and an opening or request still running on its worker) has finished.
    When only such closing handles hold the place, `OPEN` answers "ask again"
    (`E_PENDING`, never passed to the app): the app's process asks again every 10 ms for
    up to 1 s, then answers `ERROR_TOO_MANY_OPEN_FILES`; a listener's pump waits for the
    place before it adds a connection, for up to 30 s, then closes that connection as one
    past the limits. So a scan stopped at the limit frees its place for the next start
    once its watcher has stopped.
  - *No transaction calls the radio*, since the system server's binder threads serve
    every service: an opening and each GATT request, RFCOMM connect and write run on the
    handle's own worker, in order, and the call answers a ticket (`OPEN`/`SUBMIT`, then
    `COLLECT`). A handle holds at most 16 operations waiting, running, or done and not
    collected yet, so an app that never collects cannot pile results up; one more is
    refused (`SUBMIT`'s ticket 0) until it collects. `CLOSE` answers at once and the
    native close runs on one of 4 closing threads (WinRT's GATT `Close()` under the
    connection's lock, a watcher's stop, a listener's SDP record); it still ends a
    waiting connect or read. A new GATT connection to a device (its opening and its
    connect) and a new listener of a UUID wait on their worker until a closing handle of
    the same device or UUID has closed, so that its GATT session or SDP record goes
    first; after 30 s they give up and answer `E_ABORT`, as on a busy radio, so that a
    close the radio never ends does not hold them for good. `ADAPTER` answers from a
    reading a worker takes: a reading is fresh for a second; an older one still answers
    at once while a worker reads the adapter again; a failed reading is tried again a
    second later, not at every ask. Only before the first reading does `ADAPTER` answer
    "ask again", and the app's thread asks every 10 ms (up to 5 s, then it reads its own
    adapter, as without the service). `QUERY` answers what the broker knows: a GATT
    connection's MTU, the newest its connect and its MTU events reported (23 until it
    connects; an MTU event taken while the connect ran is newer than the connect's; a
    failed connect's is never kept; an MTU event the native queue dropped is missed),
    and a socket's bytes read ahead (`available()`). Binder threads still take the
    broker's own lock and ask the package manager for permissions.
  - *What the radio reports by itself* is read by the handle's pump thread into a
    bounded queue that the app pulls (`PULL`): advertisements (2048, the oldest
    dropped), GATT events (4096, the oldest dropped), each pull at most 64 of them and
    64 KiB (a report's data and 48 bytes), a socket's bytes (read ahead up to 64 KiB,
    then the pump waits for the app, so the peer's flow control holds), and a listener's
    connections. A listener's pump accepts up to 4 connections in the service; the
    app's process pulls them all at its `accept()`, so up to 3 more wait in its own
    queue (7 accepted before `accept()` takes them), and Winsock's `listen` backlog of 4
    holds those not accepted yet; the connections the app never took close with the
    listener. When something arrives after the app's last look, the broker rings the
    app's sink (`RING`, oneway, once per look); the app waits on its own thread and
    looks again every second regardless, so a lost ring or a dead system server costs at
    most that (the latter ends the app's handles). `close()` from another thread still
    ends a waiting connect or a blocked read. As the natives' waits, the app's do not
    end for a Java interrupt (`BluetoothGatt.close()` interrupts its connect's thread):
    a waiting call still looks once a second (one that asks again, every 10 ms), and
    the interrupt stays set when it returns.
  - *Failures*: only the system server's death ends all of an app's handles: a failed
    transaction on a binder that is no longer alive, or a `DeadObjectException` when the
    service does not answer a ping either. Another failed transaction
    (`TransactionTooLargeException`, a full buffer, a `DeadObjectException` while the
    service still answers) fails that call alone, and a `PULL` without a valid answer
    ends that handle in the app and closes it at the broker. A lost reply can leave what
    the call made at the broker: an `OPEN`'s handle the app never learnt (it counts
    against the limits) or a `SUBMIT`'s result never collected (it counts against the
    handle's 16); both go when the app's process dies or attaches again (or the handle
    closes). When a `COLLECT` of an opening fails, the app closes that handle. A ring
    that fails without the app's death is lost. RFCOMM connect on a socket already
    connected or accepted answers `S_OK` and its channel, as Windows' `Connect()` does,
    and starts nothing; a UUID the natives cannot parse (and a listener without one) is
    `E_INVALIDARG`, as there.
  - *Permissions* are checked at the broker too, by package and target SDK: a scan
    needs BLUETOOTH_SCAN (BLUETOOTH_ADMIN below 31), and its results reach the app only
    with ACCESS_FINE_LOCATION (either location permission below 29) or BLUETOOTH_SCAN
    `neverForLocation` (31+; read from the package's requested-permission flags);
    connecting GATT, each GATT request, opening a socket and listening need
    BLUETOOTH_CONNECT (BLUETOOTH below 31); a socket's own reads and writes need none, as
    an Android socket's descriptor. The adapter's name needs BLUETOOTH_CONNECT
    (BLUETOOTH below 31); its address is not passed on.
  - Values are bounded on both ends: GATT values 4096 bytes, discovery 4096
    attributes and 64 KiB of lines as the reply lays them out (UTF-16 with each line's
    length and terminator; about 700 attributes of the usual 45-character lines; the
    attributes past either bound are cut), advertisements 1650 bytes, one transaction's
    bytes 64 KiB, a PULL's reports 64 KiB.
  - The system server's AppContainer is not enough for Winsock AF_BTH RFCOMM (#966:
    WSAEACCES; Microsoft documents the `bluetooth` capability for WinRT's GATT,
    advertisement and RFCOMM (StreamSocket) APIs, not for Winsock's AF_BTH), so the
    broker's RFCOMM sockets are made in the media host (above).
- **Permissions**: BLUETOOTH_CONNECT / BLUETOOTH_SCAN for apps targeting API 31+,
  BLUETOOTH / BLUETOOTH_ADMIN below, else SecurityException. Scan results need
  ACCESS_FINE_LOCATION (API 29+, either location permission below) unless BLUETOOTH_SCAN
  is declared `neverForLocation`; without it the scan runs silently, as on Android.
  `gesher.bluetooth` checks its Binder callers itself, by package and target SDK, as the
  module's service does: switching the radio needs BLUETOOTH_CONNECT (API 31+) or
  BLUETOOTH_ADMIN and is refused to apps targeting API 33+; since it is the PC's radio the
  user also confirms it (the runtime-permission consent dialog). Discovery needs
  BLUETOOTH_SCAN / BLUETOOTH_ADMIN, SDP refresh BLUETOOTH_CONNECT / BLUETOOTH.
- **Paired devices**: Windows' pairings, classic and LE (`DeviceInformation.FindAllAsync`
  with the paired selectors; on the installed device in the media host, above), with
  name, class of device, connection state and the SDP service classes of their records
  (`BluetoothDevice.SdpRecords`, parsed for ServiceClassIDList). Empty while the radio is
  off. `fetchUuidsWithSdp()` asks the device
  again (an uncached RFCOMM service query) and broadcasts ACTION_UUID. Lookups run on two
  daemon threads; calls for a device whose lookup is already queued or running share it
  and each still gets its broadcast, and the call is refused (false) while 64 other devices
  are waiting.
- **Pairing**: `createBond()` asks the system server, which pairs through Windows' basic
  pairing (`DeviceInformation.Pairing.PairAsync`): Windows shows its own pairing UI and the
  user confirms there. ACTION_BOND_STATE_CHANGED goes NONE>BONDING, then BONDING>BONDED
  when Windows lists the device, or back to NONE. False while the radio is off, for a
  bonded device or with its pairing running. ACTION_PAIRING_REQUEST is not sent: Windows'
  UI takes its place. The hidden `removeBond()` removes Windows' pairing
  (`UnpairAsync`) after the user confirms (Gesher's consent dialog); the watch broadcasts
  BONDED>NONE.
- **Discovery**: `startDiscovery()` runs a classic inquiry (BluetoothFindFirstDevice,
  about 10 s) in the system server, on the installed device in the media host (above):
  ACTION_DISCOVERY_STARTED, ACTION_FOUND (device, name, class) and
  ACTION_DISCOVERY_FINISHED. Windows lists the paired and connected classic devices
  with the devices that answer, so these are found too. LE devices are found by LE
  scans. The log line names the inquiry's HRESULT, so that a failed inquiry reads apart
  from one that found nothing: `bluetooth: discovery found N device(s) (HRESULT 0x…)`.
  The watch's first look names the paired devices Windows listed and that listing's
  HRESULT the same way (`…; N paired device(s) (HRESULT 0x…)`, with the radio on).
- **LE scan**: one active BluetoothLEAdvertisementWatcher per process for all scans (on
  the installed device the system server's run in the media host, one for all scans of a
  mode, above). A watcher that Windows stops because the radio went off
  (RadioNotAvailable) ends the scans silently, as Android's do at radio off; other
  stops fail them with SCAN_FAILED_INTERNAL_ERROR.
  Reports are rebuilt as AD structures from the advertisement's data sections and parsed
  by AOSP's ScanRecord; a scan response is merged with the advertisement it follows.
  Software filters, immediate ALL_MATCHES, PendingIntent scans and legacy `startLeScan`
  use this watcher. Controller-offloaded filtering is unavailable, so delayed scans,
  FIRST_MATCH, MATCH_LOST and auto-batch settings return
  `SCAN_FAILED_FEATURE_UNSUPPORTED`, as required by Android 16's scanner policy.
  Callback requests receive the error on the main thread; PendingIntent requests
  return the error code without registering a scan or sending the intent.
- **GATT client**: `connectGatt` opens the device (`FromBluetoothAddressAsync`, with the
  address type) and a GattSession with MaintainConnection; Windows connects. When
  Windows has no LE device of that address and type (a dual-mode device it knows over
  BR/EDR, or the other address type), Gesher asks again with the other type, then
  without one; the `connect` log line names the lookup that found it. Discovery reads
  services, characteristics and descriptors uncached, and included services
  (`GetIncludedServicesAsync`): those that are not primary services are listed as
  SERVICE_TYPE_SECONDARY; reads and writes (with and
  without response) map to Windows' calls with their ATT error as the status (an
  unreachable device is 133, as on Android). One request at a time, as the module.
  Writing a CCCD subscribes through `WriteClientCharacteristicConfigurationDescriptor`;
  notifications and indications arrive as `onCharacteristicChanged`. `requestMtu` reports
  Windows' negotiated MaxPduSize (never above the request). `autoConnect` retries until
  the device is there. `readRemoteRssi` answers the last advertisement's RSSI. The hidden
  `readUsingCharacteristicUuid` reads the first discovered characteristic of the UUID in
  the handle range (false when there is none). `readPhy` reports the PHY Windows 11
  gives (`GetConnectionPhy`), else 1M with GATT_REQUEST_NOT_SUPPORTED; `setPreferredPhy`
  is declined (GATT_REQUEST_NOT_SUPPORTED, the PHY unchanged): Windows chooses it. Several
  clients of the process may connect to one device; it stays connected until the last
  one closes.
- **RFCOMM**: `createRfcommSocketToServiceRecord` / `createInsecure...` connect AF_BTH
  sockets by service UUID (Windows looks it up in SDP); the hidden `createRfcommSocket(int)`
  that SPP apps call by reflection connects to a channel. Streams, `available()`, and
  end-of-stream handling: local close, orderly peer close and a dropped connection
  read as -1 for apps targeting Android 17 (API 37) and up and throw IOException
  for older targets. Other native failures still throw IOException. Writes keep
  throwing on failure; a write-detected disconnect also marks later reads as EOF.
  Reconnection retires the prior native handle and starts a fresh stream.
  `connect()` is a non-blocking
  connect and a wait, so `close()` from another thread cancels it. Secure sockets require
  authentication and encryption (SO_BTH_AUTHENTICATE, SO_BTH_ENCRYPT); the hidden
  `isEncrypted()` is true only while such a socket of the process is connected to the
  device, since Windows reports no encryption of other links (it answers false then). `listenUsingRfcommWithServiceRecord`
  binds a channel and registers an SDP record (WSASetService).
- **Profiles**: `getProfileProxy` gives BluetoothA2dp and BluetoothHeadset proxies listing
  the paired devices Windows has connected that offer an A2DP sink / hands-free service.
- **Broadcasts** (BluetoothManagerService, from the first app call on): the watch looks at
  Windows when Windows announces a change (Radio.StateChanged, the paired devices'
  ConnectionStatusChanged, a pairing made here; on the installed device the first two as
  the media host hears them, above) and at least every 10 s (pairings made in
  Settings):
  ACTION_STATE_CHANGED (TURNING_ON/ON, TURNING_OFF/OFF), ACL_CONNECTED/DISCONNECTED,
  BOND_STATE_CHANGED (pairings made or removed while the radio is on), the A2DP and
  headset profiles' CONNECTION_STATE_CHANGED and the adapter's.

## Adapter request intents

Contracts: the [BluetoothAdapter request actions](https://developer.android.com/reference/android/bluetooth/BluetoothAdapter#ACTION_REQUEST_ENABLE)
and Settings' [RequestPermissionActivity](https://android.googlesource.com/platform/packages/apps/Settings/+/refs/heads/main/src/com/android/settings/bluetooth/RequestPermissionActivity.java).

`BluetoothAdapter.ACTION_REQUEST_ENABLE` and `ACTION_REQUEST_DISABLE` use the
system activity path, including for applications targeting API 33 or newer. They
require the caller's `BLUETOOTH_CONNECT` grant on API 31+, or its declared
`BLUETOOTH` permission below that target. Standalone applications retain their
admitted APK identity and permissions even when services share their process.
A desktop consent prompt runs outside
the activity/Binder thread. Success is returned only after an existing adapter is
observed in the requested state; a rejected prompt, missing adapter, failed
operation or transition timeout returns `Activity.RESULT_CANCELED`. A radio that
was already in the requested state needs no mutation or confirmation.

`ACTION_REQUEST_DISCOVERABLE` requires `BLUETOOTH_ADVERTISE` for modern callers
(`BLUETOOTH` for legacy callers). The backend currently cannot make the local
radio discoverable. It completes with `RESULT_CANCELED` without changing radio
power or reporting an invented discoverable duration.

`BluetoothRequests` admits at most sixteen pending requests and one per package.
Queued work rechecks installed package identity, enabled/removal state, caller
lifetime and grants before changing the adapter. Explicit foreign components,
foreign packages, data/MIME types and unsupported categories are not intercepted.
An intent selector selects the handler; the delivered outer action determines
the operation. A native consent request covers its source activity and keeps the
runtime alive until completion. Results retain their original recipient and
request code, including forwarded results and `NEW_TASK` cancellation.

`BluetoothRequestIntentTest` runs the production helper and activity route with
isolated server-local radio, executor and clock boundaries in the Windows ART
track. `tools/test_bluetooth_requests.py` runs the same fixture on a host JVM,
including separate fixture/service class loaders. Both use constructed package
and permission metadata; they do not test real Windows consent/radio hardware or
persistent permission metadata parsing.

## Scan settings without controller offload

The contract follows `isSettingsConfigAllowedForScan` and
`postCallbackErrorOrReturn` in the pinned
[Android 16 r4 BluetoothLeScanner](https://android.googlesource.com/platform/packages/modules/Bluetooth/+/refs/tags/android-16.0.0_r4/framework/java/android/bluetooth/le/BluetoothLeScanner.java).
When offloaded filtering is unavailable, only `CALLBACK_TYPE_ALL_MATCHES` with
zero report delay is accepted. A callback receives one posted
`SCAN_FAILED_FEATURE_UNSUPPORTED`; the PendingIntent overload returns that code
synchronously without sending the intent. Neither request creates a registration.
An already registered callback still receives `SCAN_FAILED_ALREADY_STARTED`
before its new settings are considered, and a rejected new callback can be
retried with supported settings. As in Android, radio state, duplicate callbacks
and unsupported settings are checked before registration enforces scan permission.
An admitted scan still throws `SecurityException` if the caller lacks that permission.

`tools/test_bluetooth_scan_contracts.py` compiles the complete production scanner
with explicit scheduling/value-type/native boundaries. It checks these failure
paths, permission/error precedence, retry, immediate results, PendingIntent payload
and cancellation, and stop/cleanup suppressing queued delivery. `--source-ref` is a
regression negative control: the original scanner compiles, then fails the rejection assertions.
The public API assertions in `BluetoothHostTest.scan` also run in the existing
Windows ART track with its isolated test radio. These tests do not demonstrate
physical controller offload, GATT on real devices, or completion of issue #56 B03.

## Not there

- LE advertising (`getBluetoothLeAdvertiser()` returns null and extended advertising
  capability and data length are false/zero; Windows'
  BluetoothLEAdvertisementPublisher could back it), GATT server (`openGattServer` is null;
  GattServiceProvider could back it), L2CAP channels, LE Audio, HID, PAN, PBAP/MAP.
- Custom pairing (PIN entry by the app, ACTION_PAIRING_REQUEST, setPin,
  setPairingConfirmation): Windows' own UI does it. ACTION_REQUEST_ENABLE /
  REQUEST_DISCOVERABLE have no activity.
- Reliable writes, PHY selection (declined), connection priority (accepted only).
- On the developer device and in portable runs each app process has its own scan
  watcher and GATT sessions (on the installed device the system server holds them for
  all apps); Windows
  shares the radio between them.

## The Soundcore app (com.oceanwing.soundcore)

Anker's earbuds talk to the app over RFCOMM (SPP or a vendor UUID
`0cf12d31-fac3-4553-bd80-d6832e7xxxxx`, OpenSCQ30's notes), on the classic link Windows
already holds for A2DP; some devices use BLE GATT. With this track the app finds the
paired earbuds (getBondedDevices, the A2DP proxy, getUuids), and can open the RFCOMM
channel and exchange packets. Still needed for the app itself: it now gets past its
packer's native code (ADR 0084) but stops before its UI, when ART verifies its
application class.

## Status

- Verified on CI (both Windows runners): the backend probe (all 27 checks of the test
  radio; Windows' real calls answer "no adapter", HRESULT 0x8007048F, on runners without
  a radio); see the bluetooth track's runs.
- The installed device's radio broker: `tools/test_bluetooth_radio_broker.py` (the
  protocol's dispatch, request, reply and reader-bound checks, the switch's outcome, and
  the inquiry's: its seconds, the host's dropping of what breaks the bounds, and the
  system server's refusal of malformed, contradictory or oversized replies, on the build
  host; the paired devices' the same way (1024 devices whole, a listing that either bound
  would cut sent as `ERROR_MORE_DATA` with none, 1025 devices refused), the wait for a
  change's request and answer, and the LE scan's request and answer (#1026);
  `--sanitize` under AddressSanitizer and UBSan), run by
  framework.yml; the same tool runs `tests/bluetooth/le_scan_relay_test.cc` (#1026): the
  report and stop frames and their bounds, the system server's parser and feed (every
  scan of a mode gets every report, the last scan's stop lets the connection go at once or
  after its linger, a scan that starts meanwhile takes it up, Windows' stop or a broken
  connection ends every scan, a second stop is refused, each scan's bound of 2048) and the host's
  relay over a scripted watcher and a connection that takes a few bytes at a time, stalls,
  closes or breaks, then both halves joined over an in-memory 4 KiB pipe with threads
  (also under ThreadSanitizer by hand); `tools/test_bluetooth_watch_contracts.py` (ci.yml) runs discovery and
  the watch's look, copied unchanged, over a scripted Windows and checks that their log
  lines carry the inquiry's and the listing's HRESULT;
  `tests/bluetooth/radio_broker_windows_test.cc` runs the production host's state query,
  a one-second inquiry, the paired devices' listing, a wait for a change ended by its
  time-out and by `kWaitCancel`, a one-second active LE scan (its answer and well-formed
  frames) and its refusal of an invalid switch on Windows, without
  switching the radio, but only by hand: its target
  `bluetooth_radio_broker_windows_test` is EXCLUDE_FROM_ALL, and CI neither builds nor
  runs it;
  `tests/native/desktop_media_host_test.cc` checks that the host does nothing before
  binderd's live answer. RFCOMM (#966): the same tool checks the connect, listen and
  answer encodings and their refusals, and `tests/bluetooth/rfcomm_relay_test.cc` joins
  the relay's two halves (the host's over fake sockets, the system server's with its
  blocking calls) in memory: 1 MiB each way, each direction's window, the end of a stream
  and its errors, Close and StopListening ending blocked calls, a write then close (also
  their two frames in one read, and the connection ending right after) reaching the
  remote before the socket is shut down and closed, the 10 s bound, a listener's
  accepts, both limits (open sockets in the host, connections not taken in the system
  server) and failure, a broken connection, and each side's refusal of frames that break
  the protocol (also under ThreadSanitizer by hand).
  `tests/bluetooth/rfcomm_relay_windows_test.cc` runs the system server's client code
  (its sockets, listener and reader threads) against the production host loop over
  scripted sockets (`rfcomm_relay_windows_host.cc`), a host process per connection over
  real Windows pipes, without a radio, including a 200 KiB printer job and a 100-byte one
  written and closed at once through a slow socket, which the host must deliver whole
  before it shuts the socket down; then, over the same scripted host (#1026), the
  paired devices' listing and the wait for a change on the listing's own connection (a
  change ends it, a listing asked meanwhile or the caller's cancel ends it at once and
  the connection stays in step, a state query never waits behind it, the host drops a
  cancel that crossed its answer and ends on any other frame during a wait), and LE
  scans' connections (one host per mode, taken up again by a scan that starts within
  5 s of the last stop, closed after); `radio_broker_windows_test.cc` also makes a real
  listener in the production host, closes it and listens again on its UUID, and checks
  that an invalid connect is refused. Both targets are EXCLUDE_FROM_ALL and run by hand
  (they ran under Wine, where Winsock has no AF_BTH: the listen answers its `socket`
  step's failure). A real RFCOMM connection through the installed device (binderd, the
  AppContainer system server and a radio) is not verified. `tools/test_bluetooth_adapter_contracts.py` (ci.yml,
  `--sanitize`) runs the backend's production adapter reading (`RefreshAdapterLocked`,
  `GetAdapter` with the broker's client, `ReadLocalRadio`) over COM stand-ins: the
  system server never asks Windows.Devices.Radios for the radio, with the host or
  without it (then BluetoothApis), while other processes still read and watch it
  (#991). The end-to-end path (binderd, the authority's launch, the AppContainer system
  server and a real radio) still needs a PC with a radio, and so does the inquiry's: that
  the media host's `BluetoothFindFirstDevice` lists the paired buds on the installed
  device (#951) is not verified, nor that the media host's watcher and listing give the
  installed device's apps their LE reports and paired devices (#1026).
  `tools/test_bluetooth_watch_contracts.py` also checks that a failed listing keeps the
  paired devices of the last look with the radio on, and that with no such look the
  first listing that works is the baseline; `tools/test_bluetooth_scan_contracts.py`
  that a watcher stopped by the radio going off ends its scans silently.
- Built and run by ci.yml's tests: BluetoothHostTest (61-bluetooth.ps1), which also
  checks `gesher.bluetooth`'s `STATE` and `BONDED` answers that the installed device's
  apps use (`BONDED` before the watch's first look, and as each OFF/ON broadcast is
  sent), and runs the installed device's app-side path with
  `WindowsBluetooth.radioFromSystemServer()` set by reflection: state, presence and paired
  devices from the service through the radio off and on, none without BLUETOOTH_CONNECT
  at the service, and no switch of the app's own without the service. It then runs its
  LE scan, GATT and RFCOMM sections again with that path set and
  `gesher.bluetooth.broker` installed in the process over the test radio.
- The broker: `tools/test_bluetooth_broker.py` (ci.yml) runs the production
  `BluetoothBroker` and `WindowsBluetooth` on a host JVM over a fake radio, across a
  simulated binder process boundary (calling pid and uid, oneway calls, death, a
  transaction limit of 192 KiB, unlinkToDeath after death throwing as Android's): the
  adapter, scans, GATT, RFCOMM sockets and listeners as the natives answer them, rings,
  permissions and location filtering at their API boundaries, another process's use of a
  handle (another app's process, another process of the same app, or the same pid with
  another uid), the per-process, per-app and global limits, the queues' bounds, CLOSE
  and ADAPTER while the radio waits, process death, a lost system server, a transaction
  too large, close() during a connect or a read, and concurrent first use. With the
  radio's closes held: each limit still counts the closing handles, the closes run on 4
  threads, an app's start at its limit waits for the close (and is refused after 1 s),
  and a reopened listener UUID or GATT device (and a connect to it) waits for the close
  of the same; with the service's 30 s shortened, those give up with `E_ABORT` and a
  listener's connection at its process's limit is closed (one log line each), and the
  pump goes on. A thread whose interrupt is set: an opening, `scanNext`, a GATT connect
  and `gattNext`, an RFCOMM read and accept still wait, at a few transactions a second
  (the harness counts each process's), the adapter's first reading and a place held by a
  closing scan are asked for every 10 ms, and the interrupt stays set. Also: results
  never collected hold a handle's bound; ADAPTER's fresh second, an older reading
  served while it is read again, a failing read tried again once a second, an Error in
  a read, and the app's 5 s deadline; an MTU event taken during the connect, and a
  failed connect's MTU; the app's own checks of PULL's bytes and discovery's bytes; a
  `DeadObjectException` answered by a ping (the call fails alone) or not (the handles
  end), and another failure of a binder no longer alive; a listener's connection that
  arrives while its process is being dropped; and death recipients that throw (the
  harness rethrows them). Not verified: the broker in the real installed device (binderd
  between AppContainers) and a real radio there.
- Verified once on a PC with a real radio and paired Soundcore Liberty 4 Pro earbuds:
  `bluetooth_probe.exe --hw "<name>"` finds the adapter and the paired device and its
  services (read-only), and `--query-state` opens RFCOMM to the vendor service, sends
  one request-state query and decodes the state update (battery and firmware levels).
- Not verified: GATT on real devices, Windows' GATT cache and protected services, and
  an app driving the real radio end to end. Without options the probe prints what a PC
  with a radio answers (adapter, paired devices, a 4 s scan; `--inquiry`: an inquiry)
  and never connects to a device.
