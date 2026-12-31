#!/usr/bin/env python3
"""Exercise production watch startup/state methods with a blocked polling boundary,
and the watch's look (poll/pollLocked) over a radio that switches under it.

The background watcher is a real Java thread. Only the Windows device-enumeration
boundary is delayed; production startWatch and state/stateOf are copied unchanged.
pollLocked is copied unchanged too, over a scripted Windows whose radio switches off
(and on) while it lists the paired devices, and the first look's log line (the paired
devices and the listing's HRESULT). Discovery (startDiscovery through isDiscovering) is
copied unchanged over a scripted inquiry: its log line carries the inquiry's HRESULT (#951).
--source-ref proves the caller blocked before the asynchronous-start repair, and that a
look published ON with the list of the radio off before the look was read again.
"""
from __future__ import annotations
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def section(source: str, start: str, end: str) -> str:
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError('production watch method boundary changed')
    return source[source.index(start):source.index(end, source.index(start))]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    parser.add_argument('--source-ref')
    args = parser.parse_args()
    relative = 'app/java/com/gesher/server/BluetoothManagerService.java'
    source = (subprocess.check_output(['git', 'show', args.source_ref + ':' + relative],
                                     cwd=ROOT, text=True) if args.source_ref else (ROOT / relative).read_text())
    methods = section(source, '    public static int stateOf(', '    public boolean setEnabled(')
    methods += section(source, '    private void startWatch()', '    /** Looks at Windows once')
    poll = section(source, '    public static int stateOf(', '    public boolean setEnabled(')
    poll += section(source, '    /** Looks at Windows once', '    /** The paired devices the watch saw last.')
    discovery = section(source, '    // --- discovery ---', '    // --- SDP lookups ---')
    print('Bluetooth watch methods SHA256', hashlib.sha256(methods.encode()).hexdigest(), flush=True)
    print('Bluetooth poll methods SHA256', hashlib.sha256(poll.encode()).hexdigest(), flush=True)
    print('Bluetooth discovery methods SHA256', hashlib.sha256(discovery.encode()).hexdigest(), flush=True)
    failed = []
    for name, marker, copied in (('BluetoothWatchHost', '// PRODUCTION_WATCH_METHODS', methods),
                                 ('BluetoothPollHost', '// PRODUCTION_POLL_METHODS', poll),
                                 ('BluetoothDiscoveryHost', '// PRODUCTION_DISCOVERY_METHODS', discovery)):
        template = (ROOT / 'tests/bluetooth' / (name + '.java.in')).read_text()
        with tempfile.TemporaryDirectory(prefix='gesher-bluetooth-watch-') as tmp:
            work = Path(tmp)
            java = work / (name + '.java')
            java.write_text(template.replace(marker, copied))
            subprocess.run([str(args.java_home / 'bin/javac'), '-d', str(work), str(java)], check=True, timeout=60)
            if subprocess.run([str(args.java_home / 'bin/java'), '-cp', str(work), name],
                              timeout=30).returncode != 0:
                failed.append(name)
    if failed:
        raise SystemExit('failed: ' + ', '.join(failed))


if __name__ == '__main__':
    main()
