#!/usr/bin/env python3
"""Run the installed device's Wi-Fi broker wire protocol checks on the build host.

Compiles compat/net/brokered_wifi_wire.h (no Windows dependency) with
tests/windows-wifi/broker_wire_test.cc and runs all dispatch, framing, bounds,
and validation checks. The desktop-user host's wlanapi.dll backend, binderd's
relay, and the AppContainer system server run only on Windows.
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
with tempfile.TemporaryDirectory(prefix="gesher-wifi-broker-") as temporary:
    output = Path(temporary) / ("broker-wire.exe" if os.name == "nt" else "broker-wire")
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
                    *shlex.split(os.environ.get("CXXFLAGS", "")),
                    "-I" + str(ROOT / "compat/net"),
                    str(ROOT / "tests/windows-wifi/broker_wire_test.cc"), "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True, timeout=10)
