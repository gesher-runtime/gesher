#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors
# SPDX-License-Identifier: Apache-2.0
"""DesktopFiles.java and desktop_filesystem_wire.h agree on operation numbers.

DesktopFiles.nativeQuery passes an operation number to the desktop bridge, which
reads it as desktop_filesystem_wire.h's Operation enum. The two sides are numbered
separately: Java by constants, C++ by the order of the enum. Two branches that
each append an operation to the enum conflict in the header, but not in Java, so
a merge can leave both new Java calls on the same number. A request then reaches
the other operation's handler (the calendar insert branch and #854's location
operations both took 13 and 14).

Checks that every nativeQuery call names its operation by a constant, that each
constant has the value of the enum entry of the same name (STAT and kStat,
OPEN_CALENDAR_EVENT and kOpenCalendarEvent), and that no two share a value.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
JAVA = ROOT / 'app/java/com/gesher/server/DesktopFiles.java'
WIRE = ROOT / 'compat/binder/desktop_filesystem_wire.h'


def wire_operations(text: str) -> dict[str, int]:
    """Operation enum entries as Java constant names (kOpenUrl -> OPEN_URL)."""
    body = re.search(r'enum\s+Operation\s*:\s*uint32_t\s*\{(.*?)\};', text, re.S)
    if not body:
        raise SystemExit('FAIL: no Operation enum in the wire header')
    values: dict[str, int] = {}
    value = 0
    for entry in re.sub(r'//[^\n]*', '', body.group(1)).split(','):
        name, _, explicit = (part.strip() for part in entry.partition('='))
        if not name:
            continue
        value = int(explicit, 0) if explicit else value
        values[re.sub(r'(?<!^)(?=[A-Z])', '_', name[1:]).upper()] = value
        value += 1
    return values


def java_constants(text: str) -> dict[str, int]:
    constants: dict[str, int] = {}
    for declaration in re.findall(r'static\s+final\s+int\s+([^;]+);', text):
        for part in declaration.split(','):
            match = re.fullmatch(r'\s*([A-Z][A-Z0-9_]*)\s*=\s*(\d+)\s*', part)
            if match:
                constants[match.group(1)] = int(match.group(2))
    return constants


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--java', type=Path, default=JAVA)
    parser.add_argument('--wire', type=Path, default=WIRE)
    args = parser.parse_args()
    java = args.java.read_text(encoding='utf-8')
    wire = wire_operations(args.wire.read_text(encoding='utf-8'))
    constants = java_constants(java)
    failures = []
    used: dict[int, str] = {}
    for line_number, line in enumerate(java.splitlines(), 1):
        for operation in re.findall(r'\bnativeQuery\(\s*([^,\s]+)\s*,', line):
            if operation == 'int':
                continue  # the native declaration
            if not re.fullmatch(r'[A-Z][A-Z0-9_]*', operation):
                failures.append(f'line {line_number}: nativeQuery({operation}, ...) does not name '
                                f'its desktop_filesystem_wire.h operation')
            elif operation not in wire:
                failures.append(f'line {line_number}: {operation} is not an Operation of the wire header')
            elif constants.get(operation) != wire[operation]:
                failures.append(f'line {line_number}: {operation} is {constants.get(operation)} in Java '
                                f'and {wire[operation]} in the wire header')
            elif used.setdefault(wire[operation], operation) != operation:
                failures.append(f'line {line_number}: {operation} and {used[wire[operation]]} '
                                f'share operation {wire[operation]}')
    for failure in failures:
        print(f'FAIL: {failure}', flush=True)
    if failures or not used:
        print(f'FAIL: desktop operations: {len(failures)} mismatch(es), {len(used)} operations match', flush=True)
        return 1
    print(f'desktop operations: {len(used)} operations match desktop_filesystem_wire.h', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
