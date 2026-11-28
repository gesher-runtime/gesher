# N46: NSD resolution, service-info callbacks and registration on Windows

Issue #56 item N46. Builds on the browse/cancel transport of #147
([nsd-windows-browse-2026-11-18.md](nsd-windows-browse-2026-11-18.md)). Earlier
unmerged attempts (#149, #158, #164) imported Android's whole mDNS responder;
this design uses Windows' own responder for registration and keeps only a small
codec for resolution.

## What Windows provides, measured on Windows Server 2025

Measured with the documented `dnsapi.dll` functions from a separate process and a
raw multicast observer on UDP 5353:

| Behaviour | Observation |
| --- | --- |
| `DnsServiceRegister` | Probes (ANY questions with authority), announces PTR/SRV/TXT/A/AAAA, answers queries. Returns `DNS_REQUEST_PENDING`; the completion reports the selected instance name. |
| Name conflict | With another responder (an independent raw-wire peer, or a second local registration) answering for the name, Windows registers `name(1)` and reports it in the completion. |
| `DnsServiceDeRegister` | Sends goodbyes (PTR/SRV/TXT with TTL 0); completes with status 0. It must name the instance Windows selected. |
| Process ends without deregistering (killed) | Windows sends the goodbyes immediately; a later resolve finds nothing. |
| `DnsServiceRegisterCancel` | Before completion: completion arrives with `ERROR_CANCELLED` and nothing is published. After completion: returns 0 but the service stays published, so a completed registration is deregistered instead. |
| TXT from properties | Each string is `key` or `key=` + UTF-8 of the value: `text=שלום=1` exact, an empty value is written as the bare `key`. |
| Instance names | Split at every dot, even an escaped one. A label containing non-ASCII characters is advertised in lower case (`Reg שלום` goes out as `reg שלום`); ASCII names keep their case. |
| `DnsServiceResolve` / `DnsStartMulticastQuery` TXT | TXT strings come back as UTF-16 text: bytes that are not UTF-8 or contain NUL cannot be recovered. |

## Design

**Registration** (`WindowsNsdRegistration`, natives in `compat/net/windows_nsd.cc`):
`DnsServiceRegister` with the computer's DNS host name, the app's port and TXT as
Windows properties. The listener gets `onServiceRegistered` with the name Windows
selected (a conflict rename is visible), `onServiceUnregistered` after the
deregistration completes, and exactly one terminal callback. Registration storage
is freed only after Windows completed every request that refers to it. Client
death and package removal (which force-stops the package's processes) end the
process; Windows then withdraws the service itself.

A request Windows cannot publish exactly fails with `FAILURE_INTERNAL_ERROR`
before reaching Windows, never advertising something else: subtypes (including
legacy subtype syntax and subtype updates), a custom hostname, host addresses or
public key, a custom TTL, offload-only, a TXT value that is empty (`key=`), not
UTF-8 or contains NUL, an instance name containing `.` or `\`, or a non-ASCII
name that is not lower case. Names longer than 63 UTF-8 bytes are cut at a code
point, as Android does. `FLAG_SKIP_PROBING` is accepted; Windows still probes.

**Resolution and subscriptions** (`WindowsNsdResolver`, `MdnsMessage`): one worker
per request opens an IPv4 and an IPv6 socket per selected interface on UDP 5353
(`SO_REUSEADDR`, shared with Windows' responder; `IP_IFLIST` confines each socket
to its interface so responses are attributed to it). It sends standard multicast
questions for SRV and TXT, then A/AAAA of the SRV target, with back-off up to 60 s
while incomplete and refresh at 80% of the record lifetimes once complete. Only
responses from port 5353 with opcode QUERY and NOERROR are decoded; malformed
messages change nothing. A result needs an unexpired SRV, a TXT record and at least
one address of the SRV target on the same interface. TXT RDATA is kept byte-exact;
cache-flush replaces an address set; TTL 0 removes a record.

- `resolveService`: first complete result, then the request ends (no timeout, as
  on Android: it runs until stopped). Type `.` + type, hostname without `.local`,
  IPv4 then IPv6 addresses (link-local scoped to the interface), Network, SRV
  expiration in seconds, attributes parsed as NsdService does (first non-null
  value of a case-insensitive key, invalid keys skipped).
- `registerServiceInfoCallback`: every change (SRV, TXT, addresses, interface) is
  an `onServiceUpdated`; loss of a complete record set (goodbye, expiry, interface
  loss) is `onServiceLost`; the service may return. Interfaces are rescanned every
  second; a Network-bound request never falls back to another interface.
- Stop/unregister: one `onResolutionStopped` / `onServiceInfoCallbackUnregistered`
  after the worker closed its sockets; a result racing with stop is the only
  terminal callback; nothing reaches the listener after its terminal callback.

**Manager**: listener identity is shared by discovery, resolution, registration
and service-info callbacks (`IllegalArgumentException` on reuse, and when stopping
an unknown or finished listener), and one limit of 200 active requests per manager
covers all of them (`FAILURE_MAX_LIMIT`). Permissions are unchanged: the
constructor and every native entry point enforce INTERNET; NetworkRequest
discovery enforces ACCESS_NETWORK_STATE. Android 16 NSD requires no other
permission (NEARBY_WIFI_DEVICES and local-network rules on main do not apply to it).

## Validation

| Evidence | Scope |
| --- | --- |
| `NsdResolveTransportTest` (88 checks, host JDK and Windows ART) | Production codec, resolver worker and registration worker over explicit fixtures: binary TXT, compression, malformed packets, incomplete results, cache flush, goodbye, expiry, interface loss/return, failure, stop, cancellation races. |
| `NsdResolveContractTest` (Windows ART) | Production NsdManager with explicit backends: values, attribute parsing, terminal ordering, listener identity, limits, unpublishable registrations. |
| `NsdLoopbackWindowsTest` (Windows CI, IPv4 and IPv6 peer) | Real Windows: two registrar processes register through NsdManager; another process browses, resolves and subscribes; a conflict rename; loss after unregistration and after the registrar process halts (client death); an independent raw-wire peer's binary TXT with NUL resolved byte-exact and its goodbye ending a subscription; all sockets and registrations released. |
| Local probes on Windows Server 2025 | The table above; the resolver worker against Windows' responder through a JDK socket transport (update and goodbye loss). |

Not exercised: a second physical machine on the network, real adapter loss and
return on CI (the interface-change path is covered by fixtures only), Wi-Fi
networks, and ordinary-APK permission enforcement on Windows. Windows does not
report a conflict that arises after registration completed.
