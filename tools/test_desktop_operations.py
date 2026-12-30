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

The interactive operations (the document picker, the camera image framing, the
choice dialog) and the file open have natives of their own in services_natives.cc,
which pass the operation as a number: each DesktopFiles_<name> must pass the
number of k<Name> (DesktopFiles_choose and kChoose), and a Java constant of that
name, if any, must have it too (CHOOSE).

IntentChooser.HOST's dialog goes to the desktop-user helper on the installed
device (#987): its available() answers true and its choose(..., ownerPid, ...)
returns DesktopFiles.chooseOrUnavailable(...) when DesktopFiles.enabled(), before
the in-process natives, and its choose without an owner passes 0 to that one.
HOST needs the Android framework, so these guards are checked in the source;
tools/test_camera_image_picker.py runs chooseOrUnavailable itself.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
JAVA = ROOT / 'app/java/com/gesher/server/DesktopFiles.java'
WIRE = ROOT / 'compat/binder/desktop_filesystem_wire.h'
SETTINGS_URIS_HEADER = ROOT / 'compat/binder/desktop_settings_uris.h'
SETTINGS_INTENTS = ROOT / 'app/java/com/gesher/server/SettingsIntents.java'
ATM_SERVICE = ROOT / 'app/java/com/gesher/server/ActivityTaskManagerService.java'
WINDOWS_LOCATION = ROOT / 'app/java/com/gesher/server/WindowsLocation.java'
SERVICES_NATIVES = ROOT / 'compat/framework/services_natives.cc'
INTENT_CHOOSER = ROOT / 'app/java/com/gesher/server/IntentChooser.java'
# services_natives.cc's DesktopFiles natives with an operation number of their own.
NATIVE_OPERATIONS = {'open': 'OPEN', 'pick': 'PICK', 'frame': 'FRAME', 'choose': 'CHOOSE'}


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


def settings_uri_set(text: str, pattern: str) -> set[str]:
    return set(re.findall(pattern, text))


def check_settings_uris(failures: list[str]) -> int:
    source_uris: set[str] = set()
    for path in (SETTINGS_INTENTS, ATM_SERVICE, WINDOWS_LOCATION):
        source_uris |= settings_uri_set(path.read_text(encoding='utf-8'), r'"(ms-settings:[^"]*)"')
    java_text = JAVA.read_text(encoding='utf-8')
    java_block = re.search(r'WINDOWS_SETTINGS_PAGES\s*=\s*java\.util\.Set\.of\((.*?)\);', java_text, re.S)
    java_uris = settings_uri_set(java_block.group(1), r'"(ms-settings:[^"]*)"') if java_block else set()
    header_text = SETTINGS_URIS_HEADER.read_text(encoding='utf-8')
    header_block = re.search(r'kAllowedWindowsSettingsUris\[\]\s*=\s*\{(.*?)\};', header_text, re.S)
    header_uris = settings_uri_set(header_block.group(1), r'L"(ms-settings:[^"]*)"') if header_block else set()
    if not source_uris:
        failures.append('no ms-settings: URIs found in SettingsIntents/ATM/WindowsLocation')
    if java_uris != source_uris:
        missing = sorted(source_uris - java_uris)
        extra = sorted(java_uris - source_uris)
        failures.append(f'DesktopFiles.WINDOWS_SETTINGS_PAGES mismatch: missing={missing} extra={extra}')
    if header_uris != source_uris:
        missing = sorted(source_uris - header_uris)
        extra = sorted(header_uris - source_uris)
        failures.append(f'desktop_settings_uris.h mismatch: missing={missing} extra={extra}')
    return len(source_uris)


def check_native_operations(text: str, wire: dict[str, int], constants: dict[str, int],
                            failures: list[str]) -> int:
    """Each DesktopFiles_<name> native passes k<Name>'s number to DesktopFilesystem."""
    checked = 0
    for name, operation in NATIVE_OPERATIONS.items():
        body = re.search(r'static\s+\w+\s+DesktopFiles_' + name + r'\s*\((.*?)\n\}', text, re.S)
        if not body:
            failures.append(f'services_natives.cc has no DesktopFiles_{name}')
            continue
        numbers = re.findall(r'DesktopFilesystem\(\s*(\d+)\s*,', body.group(1))
        if len(numbers) != 1:
            failures.append(f'DesktopFiles_{name} does not pass exactly one operation number')
        elif operation not in wire:
            failures.append(f'{operation} is not an Operation of the wire header')
        elif int(numbers[0]) != wire[operation]:
            failures.append(f'DesktopFiles_{name} passes {numbers[0]}, the wire header\'s '
                            f'k{operation.title()} is {wire[operation]}')
        elif operation in constants and constants[operation] != wire[operation]:
            failures.append(f'{operation} is {constants[operation]} in Java and {wire[operation]} '
                            f'in the wire header')
        else:
            checked += 1
    return checked


def braced(text: str, start: int) -> str | None:
    """The text inside the braces that open at or after start (no braces in strings)."""
    opening = text.find('{', start)
    if opening < 0:
        return None
    depth = 0
    for index in range(opening, len(text)):
        if text[index] == '{':
            depth += 1
        elif text[index] == '}':
            depth -= 1
            if depth == 0:
                return text[opening + 1:index]
    return None


def statements(body: str) -> str:
    """The body without comments, its whitespace collapsed."""
    body = re.sub(r'/\*.*?\*/', ' ', body, flags=re.S)
    body = re.sub(r'//[^\n]*', ' ', body)
    return ' '.join(body.split())


# IntentChooser.HOST's methods and the statement each must begin with (#987).
CHOICE_ROUTING = {
    'available()': (r'public\s+boolean\s+available\s*\(\s*\)',
                    'if (DesktopFiles.enabled()) return true;', 'nativeAvailable('),
    'choose(..., active)': (
        r'public\s+int\s+choose\s*\(\s*String\s+requester\s*,\s*String\s+title\s*,\s*'
        r'String\[\]\s+labels\s*,\s*boolean\[\]\s+enabled\s*,\s*BooleanSupplier\s+active\s*\)',
        'return choose(requester, title, labels, enabled, 0, active);', None),
    'choose(..., ownerPid, active)': (
        r'public\s+int\s+choose\s*\(\s*String\s+requester\s*,\s*String\s+title\s*,\s*'
        r'String\[\]\s+labels\s*,\s*boolean\[\]\s+enabled\s*,\s*int\s+ownerPid\s*,\s*'
        r'BooleanSupplier\s+active\s*\)',
        'if (DesktopFiles.enabled()) return DesktopFiles.chooseOrUnavailable(requester, title, '
        'labels, enabled, ownerPid, active, SystemServer::log);', 'nativeChoose('),
}


def check_choice_routing(text: str, failures: list[str]) -> int:
    """IntentChooser.HOST asks the desktop-user helper first when DesktopFiles is enabled."""
    host = re.search(r'static\s+final\s+Dialog\s+HOST\s*=\s*new\s+Dialog\s*\(\s*\)', text)
    block = braced(text, host.end()) if host else None
    if block is None:
        failures.append('IntentChooser.java has no HOST dialog')
        return 0
    checked = 0
    for name, (signature, first, native) in CHOICE_ROUTING.items():
        methods = list(re.finditer(signature, block))
        body = braced(block, methods[0].end()) if len(methods) == 1 else None
        if body is None:
            failures.append(f'IntentChooser.HOST has no single {name}')
            continue
        body = statements(body)
        if not body.startswith(first):
            failures.append(f'IntentChooser.HOST.{name} does not begin with "{first}"')
        elif native and native not in body[len(first):]:
            failures.append(f'IntentChooser.HOST.{name} has no {native}...) after the desktop guard')
        else:
            checked += 1
    return checked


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
    settings_count = 0
    native_count = 0
    routing_count = 0
    if args.java == JAVA and args.wire == WIRE:
        settings_count = check_settings_uris(failures)
        native_count = check_native_operations(SERVICES_NATIVES.read_text(encoding='utf-8'),
                                               wire, constants, failures)
        routing_count = check_choice_routing(INTENT_CHOOSER.read_text(encoding='utf-8'), failures)
    for failure in failures:
        print(f'FAIL: {failure}', flush=True)
    if failures or not used:
        print(f'FAIL: desktop operations: {len(failures)} mismatch(es), {len(used)} operations match', flush=True)
        return 1
    if settings_count:
        print(f'desktop operations: {len(used)} operations and {native_count} native operation '
              f'numbers match desktop_filesystem_wire.h; {settings_count} ms-settings URIs match; '
              f'IntentChooser.HOST routes {routing_count} methods through the desktop helper',
              flush=True)
    else:
        print(f'desktop operations: {len(used)} operations match desktop_filesystem_wire.h', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
