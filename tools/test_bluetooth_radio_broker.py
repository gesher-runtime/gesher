#!/usr/bin/env python3
"""Run the installed device's Bluetooth radio broker wire protocol checks on the build host.

Compiles compat/devices/brokered_bluetooth_radio_wire.h (no Windows dependency)
with tests/bluetooth/radio_broker_wire_test.cc and runs its dispatch, request,
reply, reader-bound and outcome checks, the classic inquiry's bounds, the
RFCOMM requests' (#966), the paired devices' bounds, the wait for a change and
the LE scan's request (#1026); then compat/devices/brokered_bluetooth_rfcomm.h with
tests/bluetooth/rfcomm_relay_test.cc, the RFCOMM relay's two halves joined in
memory over fake sockets, and compat/devices/brokered_bluetooth_le_scan.h with
tests/bluetooth/le_scan_relay_test.cc, the LE scan's frames, the system
server's feed of its scans (with its linger) and the host's relay, also joined
over an in-memory pipe (#1026). --sanitize builds them with AddressSanitizer and
UndefinedBehaviorSanitizer. The desktop-user host's Windows calls, binderd's
relay, and the AppContainer system server run only on Windows
(tests/bluetooth/radio_broker_windows_test.cc and
rfcomm_relay_windows_test.cc, manual targets, run the host there).
"""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--sanitize", action="store_true",
                    help="build with -fsanitize=address,undefined")
args = parser.parse_args()
compiler = shutil.which(os.environ.get("CXX", "c++"))
if compiler is None:
    raise SystemExit("A C++ compiler is required")
sanitize = (["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-fno-omit-frame-pointer"] if args.sanitize else [])
with tempfile.TemporaryDirectory(prefix="gesher-bluetooth-radio-broker-") as temporary:
    for name in ("radio_broker_wire_test", "rfcomm_relay_test", "le_scan_relay_test"):
        output = Path(temporary) / (name + (".exe" if os.name == "nt" else ""))
        subprocess.run([compiler, "-std=c++17", "-pthread", "-Wall", "-Wextra", "-Werror", "-pedantic",
                        *sanitize, *shlex.split(os.environ.get("CXXFLAGS", "")),
                        "-I" + str(ROOT / "compat/devices"),
                        str(ROOT / "tests/bluetooth" / (name + ".cc")), "-o", str(output)], check=True)
        subprocess.run([str(output)], check=True, timeout=60)
