#!/usr/bin/env python3
"""Regenerate the native P0 source receipt after a reviewed change to its sources.

    python3 tools/net-tcp-priority/qualified/regenerate-native-p0-source.py [BASELINE]

BASELINE is the commit on main that the transition starts from (default: the
baseline already recorded in the receipt). The script writes

    native-p0-source.patch   the exact delta of NATIVE_P0_PATHS from BASELINE to the working tree
    native-p0-source.json    BASELINE, the digests of both endpoints and of the patch

and updates NATIVE_P0_RECEIPT_SHA256 in ../test-selected-policy.py. It decides
nothing: review the regenerated patch like any other source change, then run
test-selected-policy.py (and its --selftest). Pass a new BASELINE only when
main itself changed one of these sources and was merged into the branch.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
FOLDER = Path(__file__).resolve().parent
POLICY = FOLDER.parent / 'test-selected-policy.py'
# The patch must hold the committed bytes on every platform.
os.environ.update(GIT_CONFIG_COUNT='1', GIT_CONFIG_KEY_0='core.autocrlf', GIT_CONFIG_VALUE_0='false')


def git(*arguments):
    return subprocess.check_output(['git', '-C', str(ROOT), *arguments])


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def main():
    if len(sys.argv) > 2:
        raise SystemExit(__doc__)
    text = POLICY.read_bytes().decode('utf-8')
    block = text[text.index('NATIVE_P0_PATHS=['):]
    paths = re.findall(r"'([^']+)'", block[:block.index(']')])
    if not paths or paths != sorted(paths):
        raise SystemExit('NATIVE_P0_PATHS must be a sorted, non-empty list')
    receipt_path = FOLDER / 'native-p0-source.json'
    requested = sys.argv[1] if len(sys.argv) == 2 else json.loads(receipt_path.read_bytes())['baseline']
    baseline = git('rev-parse', '--verify', requested + '^{commit}').decode().strip()
    patch = git('-c', 'core.quotepath=false', 'diff', '--no-color', '--no-ext-diff', '--no-renames',
                '--full-index', baseline, '--', *paths)
    changed = [line.decode().split(' b/', 1)[1] for line in patch.splitlines()
               if line.startswith(b'diff --git ')]
    if changed != paths:
        raise SystemExit('these paths do not differ from the baseline, or are not listed: ' +
                         ', '.join(sorted(set(paths) ^ set(changed))))
    receipt = (json.dumps({
        'baseline': baseline,
        'before_sha256': {path: sha256(git('show', baseline + ':' + path)) for path in paths},
        'after_sha256': {path: sha256((ROOT / path).read_bytes()) for path in paths},
        'patch_sha256': sha256(patch),
        'native_runtime_approval': False,
    }, indent=2) + '\n').encode()
    (FOLDER / 'native-p0-source.patch').write_bytes(patch)
    receipt_path.write_bytes(receipt)
    updated, count = re.subn(r"NATIVE_P0_RECEIPT_SHA256='[^']*'",
                             "NATIVE_P0_RECEIPT_SHA256='" + sha256(receipt) + "'", text, count=1)
    if count != 1:
        raise SystemExit('NATIVE_P0_RECEIPT_SHA256 not found in the policy')
    POLICY.write_bytes(updated.encode('utf-8'))
    print('baseline', baseline, 'paths', len(paths), 'patch bytes', len(patch),
          'receipt', sha256(receipt))


if __name__ == '__main__':
    main()
