#!/usr/bin/env python3
"""Run the production JNIEnv/JavaVM proxies on a host boundary.

A loaded library is handed the bridge's proxy JNIEnv and JavaVM, never ART's.
Some libraries read the words after JNIEnv's table directly, as on a device:
ART's JNIEnvExt `self_` (the Thread*) and `vm_` (the JavaVMExt*), and then
JavaVMExt's `runtime_` (the Runtime*); AliExpress's libmain.so does (issue
#986). This compiles the proxies' production code with a JNIEnvExt-shaped real
JNIEnv and checks what those words hold, per thread and per side (x86-64 and
arm64). It does not run translated code or ART.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    source = (ROOT / 'compat/bionic/jni_bridge.cc').read_text(encoding='utf-8')
    start = '// --- the proxies ---'
    end = '// --- stubs ---'
    if source.count(start) != 1 or source.count(end) != 1:
        raise ValueError('production proxy boundaries changed')
    implementation = source[source.index(start):source.index(end)]
    for needed in ('struct ProxyEnv', 'struct ProxyVm', 'JNIEnv* Wrap(', 'JNIEnv* WrapGuest(',
                   'void Mirror(', 'void MirrorRuntime('):
        if needed not in implementation:
            raise ValueError('the proxies have no ' + needed)
    detach = 'Mirror(&t_env, nullptr, nullptr);\n    Mirror(&t_env_guest, nullptr, nullptr);'
    if source.count(detach) != 1:
        raise ValueError('DetachCurrentThread no longer clears both proxies')
    # The native entries map ART's JNIEnv to the proxy on every call; their
    # fast path (the thread's own JNIEnv again) must still read its thread.
    entries = []
    for signature in ('JNIEnv* gesher_jni_enter(JNIEnv* env) {',
                      'JNIEnv* gesher_jni_enter_guest(JNIEnv* env) {'):
        if source.count('\n' + signature) != 1:
            raise ValueError('native entry boundary changed: ' + signature)
        begin = source.index('\n' + signature) + 1
        entries.append(source[begin:source.index('\n}\n', begin) + 3])
    implementation += '\n'.join(entries)
    fixture = (ROOT / 'tests/native/jni_proxy_layout_host.cc.in').read_text(encoding='utf-8')
    if fixture.count('@PROXIES@') != 1:
        raise ValueError('proxy fixture marker changed')
    print('proxies production SHA256 ' + hashlib.sha256(implementation.encode()).hexdigest(),
          flush=True)
    with tempfile.TemporaryDirectory(prefix='gesher-jni-proxies-') as temporary:
        work = Path(temporary)
        generated, binary = work / 'proxies.cc', work / 'proxies'
        generated.write_text(fixture.replace('@PROXIES@', implementation), encoding='utf-8')
        command = shlex.split(args.cxx) + [
            '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
            '-pthread', str(generated), '-o', str(binary)]
        if args.sanitize:
            command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-fno-omit-frame-pointer']
        subprocess.run(command, check=True, timeout=120)
        return subprocess.run([str(binary)], check=False, timeout=60).returncode


if __name__ == '__main__':
    raise SystemExit(main())
