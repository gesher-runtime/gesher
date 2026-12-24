#!/usr/bin/env python3
"""Run the installed device's clipboard protocol checks on the build host.

Compiles compat/windows/brokered_clipboard_wire.h (no Windows dependency) with
tests/clipboard/broker_wire_test.cc. The desktop-user host's Windows backend,
binderd's relay and the AppContainer system server run only on Windows.
"""
from pathlib import Path
import os
import shlex
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
compiler = shutil.which(os.environ.get("CXX", "c++"))
if compiler is None:
    raise SystemExit("A C++ compiler is required")
with tempfile.TemporaryDirectory(prefix="gesher-clipboard-broker-") as temporary:
    output = Path(temporary) / ("broker-wire.exe" if os.name == "nt" else "broker-wire")
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
                    *shlex.split(os.environ.get("CXXFLAGS", "")),
                    "-I" + str(ROOT / "compat/windows"),
                    str(ROOT / "tests/clipboard/broker_wire_test.cc"), "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True, timeout=10)
