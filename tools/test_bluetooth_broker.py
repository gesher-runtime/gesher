#!/usr/bin/env python3
"""Run the production BluetoothBroker (service and app-side client) on a host JVM.

android.os's Binder, Parcel and ServiceManager are host boundaries
(tests/bluetooth/broker-host/android): a typed Parcel, and HostProcess, which crosses
a process boundary as binderd does (calling pid and uid, oneway calls in order on the
target's thread, death). The radio is a fake behind BluetoothBroker.Radio; the
production classes (the broker, and WindowsBluetooth's dispatch to it with its natives
unlinked) are compiled unchanged.
"""
from __future__ import annotations
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PRODUCTION = ('app/java/com/gesher/server/BluetoothBroker.java',
              'app/java/com/gesher/server/WindowsBluetooth.java')
CASES = ('adapter', 'scan', 'lifecycle', 'gatt', 'rfcomm', 'listener', 'death', 'limits',
         'concurrent', 'closing', 'interrupts', 'giveup')


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    parser.add_argument('--case', choices=('all',) + CASES, default='all')
    args = parser.parse_args()
    production = [ROOT / p for p in PRODUCTION]
    for path in production:
        print(path.name, 'SHA256', hashlib.sha256(path.read_bytes()).hexdigest(), flush=True)
    sources = [str(p) for p in production] + [str(p) for p in sorted((ROOT / 'tests/bluetooth/broker-host').rglob('*.java'))]
    with tempfile.TemporaryDirectory(prefix='gesher-bluetooth-broker-') as tmp:
        classes = Path(tmp) / 'classes'
        classes.mkdir()
        subprocess.run([str(args.java_home / 'bin/javac'), '-J-XX:-UsePerfData', '-encoding', 'UTF-8',
                        '-Xlint:all,-serial', '-Werror', '-d', str(classes), *sources], check=True, timeout=120)
        for case in (CASES if args.case == 'all' else (args.case,)):
            subprocess.run([str(args.java_home / 'bin/java'), '-XX:-UsePerfData', '-cp', str(classes),
                            'com.gesher.server.BluetoothBrokerHostTest', case], check=True, timeout=120)


if __name__ == '__main__':
    main()
