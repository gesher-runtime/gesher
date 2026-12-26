#!/usr/bin/env python3
"""Run the installed device's Bluetooth radio broker wire protocol checks on the build host.

Compiles compat/devices/brokered_bluetooth_radio_wire.h (no Windows dependency)
with tests/bluetooth/radio_broker_wire_test.cc and runs its dispatch, request,
reply and outcome checks. The desktop-user host's Windows.Devices.Radios calls,
binderd's relay, and the AppContainer system server run only on Windows
(tests/bluetooth/radio_broker_windows_test.cc runs the host there).
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
compiler = shutil.which(os.environ.get("CXX", "c++"))
if compiler is None:
    raise SystemExit("A C++ compiler is required")
with tempfile.TemporaryDirectory(prefix="gesher-bluetooth-radio-broker-") as temporary:
    output = Path(temporary) / ("radio-broker-wire.exe" if os.name == "nt" else "radio-broker-wire")
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
                    *shlex.split(os.environ.get("CXXFLAGS", "")),
                    "-I" + str(ROOT / "compat/devices"),
                    str(ROOT / "tests/bluetooth/radio_broker_wire_test.cc"), "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True, timeout=10)
