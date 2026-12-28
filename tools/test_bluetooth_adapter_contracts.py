#!/usr/bin/env python3
"""Exercise the Windows backend's production adapter reading with COM stand-ins.

AdapterCache, RefreshAdapterLocked, RadioStateLocked, GetAdapter (with the system
server's radio broker client compiled in) and ReadLocalRadio are extracted unchanged
from compat/devices/bluetooth_win.cc. Only Windows activation, the clock, BluetoothApis'
radio listing and the media host's answers are supplied by
tests/bluetooth/adapter_contracts_host.cc.in.

The checks prove that the installed device's system server, whose AppContainer may not
activate the radio's broker (DCOM event 10016 at every look, #991), never asks
Windows.Devices.Radios for the radio, with or without the media host, while the
developer device and portable runs still read and watch it themselves.
--source-ref runs the same checks against an earlier revision.
"""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def between(source, start, end):
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError(f"Bluetooth source boundary changed: {start}")
    return source[source.index(start):source.index(end)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-ref")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()

    def read(path):
        if args.source_ref:
            return subprocess.check_output(
                ["git", "show", f"{args.source_ref}:{path}"], cwd=ROOT, text=True)
        return (ROOT / path).read_text()

    source = read("compat/devices/bluetooth_win.cc")
    api = read("compat/devices/bluetooth.h")
    winrt = read("compat/devices/winrt.h")
    fixture = (ROOT / "tests/bluetooth/adapter_contracts_host.cc.in").read_text()
    replacements = {
        "@WINRT_API@": between(winrt, "// IInspectable's methods", "// Joins this thread"),
        "@BLUETOOTH_API@": between(api, "// The local radio.", "}  // namespace gesher::devices::bluetooth"),
        "@ABI@": between(source, "// --- ABI declarations", "// --- helpers"),
        "@HELPERS@": between(source, "// A delegate's vtable", "// The UUIDs of the ServiceClassIDList"),
        "@ADAPTER@": between(source, "struct AdapterCache {", "std::string ComputerName() {"),
        "@RADIO_STATE@": between(source, "// The radio's state from the cached adapter",
                                 "// The last SetEnabled's answers"),
        # The backend's GetAdapter, as a member of a stand-in class.
        "@GET_ADAPTER@": between(source, "  Adapter GetAdapter() override {",
                                 "  HRESULT SetEnabled(bool on) override {")
        .replace(" override {", " {", 1),
        "@READ_LOCAL@": between(source, "radio_broker::State ReadLocalRadio() {",
                                "radio_broker::Switch SwitchLocalRadio(bool on) {"),
    }
    for marker, content in replacements.items():
        if fixture.count(marker) != 1:
            raise ValueError(f"Bluetooth fixture boundary changed: {marker}")
        fixture = fixture.replace(marker, content)
    with tempfile.TemporaryDirectory(prefix="gesher-bluetooth-adapter-") as temp:
        src, exe = Path(temp) / "test.cc", Path(temp) / "test"
        src.write_text(fixture)
        command = shlex.split(os.environ.get("CXX", "c++")) + [
            "-std=c++20", "-O1", "-g", "-pthread", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-non-virtual-dtor",
            "-DGESHER_BLUETOOTH_RADIO_BROKER_CLIENT=1",
            "-I" + str(ROOT / "compat/devices"), str(src), "-o", str(exe)]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-fno-omit-frame-pointer", "-fno-pie", "-no-pie"]
        subprocess.run(command, check=True, timeout=90)
        subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    main()
