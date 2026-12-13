# Unix socket lifetime and descriptor contracts

This component builds the production POSIX layer and `binderd` to exercise
[ADR 0088](../../docs/decisions/0088-unix-socket-credentials-and-descriptors.md)
and the receiver-lifetime work following PR #782. It includes public portable
Linux oracles, real Windows multiprocess fixtures, and actual Binder transfers.

## Coverage

| Fixture | Contract |
| --- | --- |
| `native_unix_abort_probe` | Raw Winsock verification of abortive close on one duplicated AF_UNIX handle while two aliases remain live, with one-byte and full nonce input before/after native accept; original relative spellings across renamed/replaced client files. The runner requires the actual abort capability in every no-shutdown case. |
| `last_close` | A duplicated receiver keeps unread rights alive; final close releases them for stream, datagram and sequential-packet pairs. |
| `transferred_close` | A receiver transferred through `SCM_RIGHTS` retains its own queued rights both in transit and after adoption. |
| `socket_identity` | Unix domain/type/protocol and unnamed source addresses survive duplication and transfer; the transferred end carries actual payload. |
| `linger_contract` | Full linger duration and disabled values remain shared, with fresh accepted defaults and named-listener rename behavior. |
| `path_contract` | Actual relative bindings, caller/broker cwd separation, transfer before listen, rename/unlink before listen, replacement generations, original public names, nonblocking-to-blocking changes through an alias, and functional descriptor delivery. On Windows, direct Winsock clients additionally verify native interoperability and connection ordering against a runtime client bound at a replaced native pathname. |
| `unix_rights_process_test` | Concurrent final closes, pre-connect transfer, pending/late accepts, listener destruction, rename/rebind generations, killed holders, byte-only cleanup, bounded backlog, descriptor discard and cycles. |
| `unix_rights_guest_contract` | The public C contracts linked to the production POSIX library, including ordinary I/O, ancillary boundaries, peek, truncation and no-broker failure behavior. Main CI additionally runs the same source through bionic/ELF. |
| `unix_seqpacket_guest_contract` | Existing sequential-packet data, buffer, shutdown, reset and readiness contracts, with and without a broker. Main CI also runs the same source through bionic/ELF. |
| `binder_probe` | Real Binder transfers of files and sockets, including an unconnected named socket, shared linger changes, connect in the recipient, and subsequent rights in both directions. |

A pipe writer queued as a descriptor supplies an observable ownership witness:
its reading end reports `EAGAIN` while a receiver owner exists and EOF after
that receiver's rights are released. Explicit closes and killed processes are
separate cases. Process-death/cycle checks have bounded observation deadlines;
fixtures are never retried to turn a failed race into a passing result.

## Linux oracle

Run from the repository root on a Linux host that permits Unix socket creation.
The default mode includes named sockets and renamed listeners.

```sh
cmake -S tools/unix-rights-retirement -B build/rights-linux
cmake --build build/rights-linux --parallel 4
for probe in last_close transferred_close socket_identity linger_contract path_contract; do
  timeout 30s "build/rights-linux/$probe"
done
```

`linger_contract --pairs-only` is available for a restricted development
executor. CI deliberately uses the full default mode. Linux's timing for
collecting unreachable rights cycles is not asserted to match Gesher's periodic
retirement deadline.

## Windows component

Cross-build with the repository's pinned llvm-mingw and the two pinned AOSP
inputs required by the POSIX component:

```sh
python3 tools/pipe-component/prepare-inputs.py "$PWD/build/rights-aosp"
cmake -S tools/unix-rights-retirement -B build/rights-windows-x64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/toolchain-llvm-mingw.cmake" \
  -DLLVM_MINGW=/path/to/llvm-mingw -DAOSP_DIR="$PWD/build/rights-aosp"
cmake --build build/rights-windows-x64 --parallel 4
```

For ARM64 use `toolchain-llvm-mingw-arm64.cmake` and a separate build directory.
A cross-build proves compilation; runtime coverage requires a matching Windows
machine. For an individual local fixture, `invoke.ps1` starts a fresh broker
and private working directory and propagates the fixture's actual exit code:

```powershell
pwsh -NoProfile -File tools/unix-rights-retirement/invoke.ps1 `
  -Dir build/rights-windows-x64 -Name unix_rights_process_test
```

The `unix-rights-lifetime-component` workflow runs Linux's complete oracle,
cross-builds the production Windows executables, then executes them on
Windows Server 2022 and 2025. `artifact.py` records the exact commit, run and
attempt, source hashes, compiler/input hashes, binary hashes and imports, and
compile commands. `run.ps1` rejects a mismatched or dirty receipt before testing.
It wraps each fixture and its broker in the existing Windows Job Object runner,
qualifies that runner with positive, nonzero, timeout, and surviving-descendant
controls, and verifies that the entire owned process tree has ended. Both broker
and no-broker fixtures must return their own expected result. Logs are retained
on failure as well as success.

The brokerless linger invocation explicitly selects
`--windows-native-peer-name`: its client peer name is the renamed pathname
passed to native Winsock connect. The native probe records that provider
behavior separately. All 70 linger checks still run, including actual bytes,
alias lifetime, and the listener/accepted end's original binding. The ordinary
managed invocation and Linux oracle require the original public bind spelling
for the client peer too. The runner cannot select this test mode for a managed
invocation, and a missing broker never automatically relaxes an expectation.

The raw `native_unix_abort_probe` executable is linked before the POSIX shim
and runs without a broker. Its bounded cases log whether closing one duplicate
with zero-timeout native linger resets the accepted peer while other aliases
remain alive. Both surviving aliases must still report their real socket type,
and restoring disabled linger must succeed before the first peer observation.
The runner requires `all_one_alias_abort_cases_reset_peer=1`; unsupported
behavior fails the component because private bound-connect cancellation uses
this capability. An additional `SD_BOTH` variant is reported separately and is
not accepted as evidence for the no-shutdown production path.
The probe also requires the documented temporary Winsock duplicate to produce
real half-close, peer EOF and reverse bytes after the bind/connect owner closes.
Both pre-bind aliases must preserve the actual connected `WSARecv` timeout and
two-buffer scatter data. Unsupported observations remain in the log and make
the executable fail; characterization completion alone is insufficient.
Separate native name observations bind `./client` and `client` in distinct
file generations, then identify accepted connections through actual first
payload bytes. They record all local/peer spellings after connecting through
the listener's absolute path without relying on a pathname-only match.

## Native-boundary tests

These deterministic tests exercise production code with explicitly declared
native boundaries; they complement rather than replace real Windows execution.

```sh
python3 tools/test_binder_receive_views.py --sanitize
python3 tools/test_unix_rights_delivery.py --sanitize
python3 tools/test_socket_lifetime_graph.py --sanitize
python3 tools/test_socket_shared_lifecycle.py --sanitize
python3 tools/test_socket_partial_acquisition.py --sanitize
python3 tools/test_socket_control_busy.py --sanitize
python3 tools/test_socket_io_broker.py --sanitize
python3 tools/test_socket_bound_connect.py --sanitize
python3 tools/test_socket_pending_lifetime.py --sanitize
python3 tools/test_rights_process_quota.py --sanitize
python3 tools/test_named_stream_slots.py --sanitize
```

They check section-before-native acquisition, full-frame validation, partial
duplication failure, staging acknowledgment, absence of mutating RPC replay,
user-copy failure, ancillary boundaries, and ownership graph reachability.
The main CI invokes them alongside the existing native contracts.
