#!/usr/bin/env python3
"""Run the installed device's clipboard protocol checks on the build host.

Compiles compat/windows/brokered_clipboard_wire.h (no Windows dependency) with
tests/clipboard/broker_wire_test.cc, then the production BrokeredClipboard.java
with stand-ins for its boundaries (tests/clipboard/brokered-host) and
tests/clipboard/BrokeredClipboardHost.java on a JVM (JAVA_HOME's, else PATH's):
which foreground process counts, one STATE exchange per read access and the
idle close of the connection. The desktop-user host's Windows backend,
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
java_home = os.environ.get("JAVA_HOME")
javac = str(Path(java_home) / "bin/javac") if java_home else shutil.which("javac")
java = str(Path(java_home) / "bin/java") if java_home else shutil.which("java")
if not javac or not java or not Path(javac).exists():
    raise SystemExit("A JDK (javac and java) is required")
with tempfile.TemporaryDirectory(prefix="gesher-clipboard-broker-") as temporary:
    output = Path(temporary) / ("broker-wire.exe" if os.name == "nt" else "broker-wire")
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
                    *shlex.split(os.environ.get("CXXFLAGS", "")),
                    "-I" + str(ROOT / "compat/windows"),
                    str(ROOT / "tests/clipboard/broker_wire_test.cc"), "-o", str(output)], check=True)
    subprocess.run([str(output)], check=True, timeout=10)

    classes = Path(temporary) / "classes"
    classes.mkdir()
    sources = [ROOT / "app/java/com/gesher/server/BrokeredClipboard.java",
               ROOT / "tests/clipboard/BrokeredClipboardHost.java",
               *sorted((ROOT / "tests/clipboard/brokered-host").rglob("*.java"))]
    subprocess.run([javac, "-J-XX:-UsePerfData", "-encoding", "UTF-8", "-Xlint:all", "-Werror",
                    "-d", str(classes), *map(str, sources)], check=True, timeout=120)
    subprocess.run([java, "-XX:-UsePerfData", "-Xmx64m", "-cp", str(classes),
                    "com.gesher.server.BrokeredClipboardHost"], check=True, timeout=60)
