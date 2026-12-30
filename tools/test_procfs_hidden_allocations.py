#!/usr/bin/env python3
"""Run gesher-base's table of hidden host allocations on a host boundary.

The production table (compat/posix/src/procfs.cc: gesher_procfs_hide_allocation,
gesher_procfs_set_arm64_private and HiddenAllocation, #1007) is extracted
unchanged; only VirtualAlloc and VirtualFree are modelled. It checks growth
past one chunk, slot reuse, a base hidden or shown twice, a chunk that cannot
be allocated, the translator's query, and writers and readers at once.

procfs.cc's Vmas() and Maps() are extracted unchanged too, over a modelled
VirtualQuery address space: each hidden allocation is one `---p` line from
its base to its end, whatever its runs, and the runs around it keep theirs.
arm64_abi_test and arm64_elf_test read the real /proc/self/maps on Windows.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def section(source: str, first: str, following: str) -> str:
    if source.count(first) != 1:
        raise ValueError('ambiguous production section: ' + first)
    begin = source.index(first)
    return source[begin:source.index(following, begin)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--source', type=Path, default=ROOT / 'compat/posix/src/procfs.cc')
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    source = args.source.read_text(encoding='utf-8')
    start = "// Memory of Gesher's own that is not the app's and that no device has"
    end = '}  // namespace gesher::procfs'
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError('hidden allocation table boundaries changed')
    table = source[source.index(start):source.index(end) + len(end)]
    for name in ('gesher_procfs_hide_allocation', 'gesher_procfs_set_arm64_private',
                 'bool HiddenAllocation('):
        if name not in table:
            raise ValueError('the table has no ' + name)
    maps = '\n'.join((
        section(source, 'std::string Format(const char* format, ...) __attribute__',
                '\nstd::vector<std::string> Split('),
        section(source, 'struct Vma {', '// The file mapping Vmas() would list'),
        section(source, 'std::string Maps() {', "// A /proc/<pid>/map_files entry's name"),
    ))
    if 'HiddenAllocation(info.AllocationBase)' not in maps:
        raise ValueError('Vmas() no longer asks HiddenAllocation')
    fixture = (ROOT / 'tests/mman/hidden_allocations_host.cc.in').read_text(encoding='utf-8')
    if fixture.count('@HIDDEN_TABLE@') != 1 or fixture.count('@MAPS@') != 1:
        raise ValueError('hidden allocation fixture marker changed')
    print('hidden allocation table SHA256 ' + hashlib.sha256(table.encode()).hexdigest(),
          flush=True)
    print('maps SHA256 ' + hashlib.sha256(maps.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix='gesher-hidden-allocations-') as temporary:
        work = Path(temporary)
        generated, binary = work / 'hidden.cc', work / 'hidden'
        generated.write_text(fixture.replace('@HIDDEN_TABLE@', table).replace('@MAPS@', maps),
                             encoding='utf-8')
        command = shlex.split(args.cxx) + [
            '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
            str(generated), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(binary)], check=False, timeout=120).returncode


if __name__ == '__main__':
    raise SystemExit(main())
