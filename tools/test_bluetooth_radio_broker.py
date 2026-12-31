#!/usr/bin/env python3
"""Run the installed device's Bluetooth radio broker wire protocol checks on the build host.

Compiles compat/devices/brokered_bluetooth_radio_wire.h (no Windows dependency)
with tests/bluetooth/radio_broker_wire_test.cc and runs its dispatch, request,
reply, reader-bound and outcome checks, and the classic inquiry's bounds; --sanitize builds them with
AddressSanitizer and UndefinedBehaviorSanitizer. The desktop-user host's
Windows.Devices.Radios calls, binderd's relay, and the AppContainer system
server run only on Windows (tests/bluetooth/radio_broker_windows_test.cc, a
manual target, runs the host there).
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
    output = Path(temporary) / ("radio-broker-wire.exe" if os.name == "nt" else "radio-broker-wire")
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic", *sanitize,
                    *shlex.split(os.environ.get("CXXFLAGS", "")),
                    "-I" + str(ROOT / "compat/devices"),
                    str(ROOT / "tests/bluetooth/radio_broker_wire_test.cc"), "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True, timeout=30)
