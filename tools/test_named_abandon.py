#!/usr/bin/env python3
"""Exercise production unregistered-name cleanup at a stubbed Windows boundary.

Known connections must retain their files, while an authenticated bound socket
without a registered connection can clean up without having a connected peer.
The native Windows socket/pipe path is covered by unix_rights_process_test.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def section(source: str, begin: str, end: str) -> str:
    if source.count(begin) != 1 or source.count(end) != 1:
        raise RuntimeError('Production cleanup boundary is not unique: ' + begin)
    return source[source.index(begin):source.index(end, source.index(begin))]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--negative-control', action='store_true')
    args = parser.parse_args()
    source = (ROOT / 'compat/binder/binderd.cc').read_text()
    production = section(source, 'bool IsHiddenName(', '// Is the broker\'s `copy` the last handle')
    production += section(source, 'int32_t AbandonNamed(', '// kRightsNamed: the slots of the end')
    if args.negative_control:
        guard = 'if (g_named.count(hidden) != 0) return 0;'
        if production.count(guard) != 1:
            raise RuntimeError('Production known-connection guard is not unique')
        production = production.replace(guard, '')
    template = (ROOT / 'tests/native/named_abandon_host_test.cc.in').read_text()
    if template.count('@PRODUCTION_CLEANUP@') != 1:
        raise RuntimeError('Cleanup fixture boundary is not unique')
    with tempfile.TemporaryDirectory(prefix='gesher-named-abandon-') as directory:
        work = Path(directory)
        generated = work / 'abandon.cc'
        executable = work / 'abandon'
        generated.write_text(template.replace('@PRODUCTION_CLEANUP@', production))
        subprocess.run(shlex.split(args.cxx) + ['-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                       '-fno-exceptions', '-pthread', str(generated), '-o', str(executable)],
                       check=True, timeout=60)
        return subprocess.run([str(executable)], check=False, timeout=10).returncode


if __name__ == '__main__':
    raise SystemExit(main())
