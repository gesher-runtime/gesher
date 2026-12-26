#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Execute AppShell's real public-shell registration against an upgraded profile's shortcuts.

Issue 902: Start menu shortcuts that Gesher 0.3 and earlier made keep their records in the
sealed device data, so the public shell finds `<label>.lnk` with no record. The extracted
method bodies are unchanged; the Start menu is an in-memory folder of shortcuts as
Shell.readShortcut reads them (tests/shortcuts/LegacyShortcutHost.java.in), and the public
shell cache uses real files. The Win32 reading itself is checked on Windows
(tests/native/shortcut_read_test.cc and the package job's installed checks).
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from test_install_metadata_comparison import method

ROOT = Path(__file__).resolve().parents[1]
METHODS = (
    'private static boolean portableMode(', 'public static String appUserModelId(',
    'static void registerPublic(', 'private static File shellDir(',
    'public static Properties shortcutOf(', 'private static void writeLauncherRecord(',
    'private static void removeShortcut(', 'static String publicLinkPath(',
    'static boolean gesherAppShortcut(', 'static String linkPath(', 'static String fileName(',
)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path,
                        default=Path(os.environ['JAVA_HOME']) if os.environ.get('JAVA_HOME') else None)
    args = parser.parse_args()
    source = (ROOT / 'app/java/com/gesher/app/shell/AppShell.java').read_text(encoding='utf-8')
    exact = '\n'.join(method(source, signature) for signature in METHODS)
    template = (ROOT / 'tests/shortcuts/LegacyShortcutHost.java.in').read_text(encoding='utf-8')
    with tempfile.TemporaryDirectory(prefix='gesher-legacy-shortcuts-') as temporary:
        work = Path(temporary)
        generated = work / 'LegacyShortcutHost.java'
        generated.write_text(template.replace('@PRODUCTION_METHODS@', exact), encoding='utf-8')
        javac = str(args.java_home / 'bin/javac') if args.java_home else 'javac'
        java = str(args.java_home / 'bin/java') if args.java_home else 'java'
        subprocess.run([javac, '-encoding', 'UTF-8', '-d', str(work / 'classes'), str(generated)],
                       check=True, timeout=60)
        for mode, environment in (('enabled', {'GESHER_PORTABLE': '0', 'GESHER_SHORTCUTS': '1'}),
                                  ('portable', {'GESHER_PORTABLE': '1', 'GESHER_SHORTCUTS': '1'}),
                                  ('no-shortcuts', {'GESHER_PORTABLE': '0', 'GESHER_SHORTCUTS': '0'})):
            subprocess.run([java, '-cp', str(work / 'classes'), 'LegacyShortcutHost',
                            str(work / ('cache-' + mode)), mode],
                           env=dict(os.environ, **environment), check=True, timeout=30)


if __name__ == '__main__':
    main()
