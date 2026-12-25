#!/usr/bin/env python3
"""Run the production microphone routing (binder.cc and capture.cc) on the build host.

Compiles binder.cc's UsesBrokeredAudioCapture and OpenAudioCapture, capture.cc's
OpenSource and the capture engine's Info() into
tests/media/audio_capture_broker_routing_host.cc.in, with stand-ins for the
process identity, the record pipe and the WASAPI and brokered backends, and runs
it: a developer device's guests and installed private applications record
through binderd's kAudioCapture broker, other processes open WASAPI. It also
checks that binderd's ServeAudioCapture still asks the system server's capture
policy for every application it serves, and that the private system server
answers the microphone with RECORD_AUDIO. The broker, desktop media host and
AppContainer token run only on Windows.
"""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BINDER = 'compat/posix/src/binder.cc'
CAPTURE = 'compat/media/audio/capture.cc'

# Each reverts one site to the guest-only predicate; the host must reject it.
MUTATIONS = {
    'predicate': (BINDER, 'system server for RECORD_AUDIO.\n  return Current().IsGuest() || IsInstalledApplication();',
                  'system server for RECORD_AUDIO.\n  return Current().IsGuest();'),
    'open-source': (CAPTURE, 'return binder_endpoint::UsesBrokeredAudioCapture() ? OpenBrokeredCapture(error)',
                    'return binder_endpoint::Current().IsGuest() ? OpenBrokeredCapture(error)'),
    'info': (CAPTURE, 'const bool available = binder_endpoint::UsesBrokeredAudioCapture()',
             'const bool available = binder_endpoint::Current().IsGuest()'),
    'connection': (BINDER, '  if (!UsesBrokeredAudioCapture()) return INVALID_HANDLE_VALUE;\n  return ConnectRecordRequest(wire::kAudioCapture',
                   '  if (!Current().IsGuest()) return INVALID_HANDLE_VALUE;\n  return ConnectRecordRequest(wire::kAudioCapture'),
}


def method(source: str, signature: str) -> str:
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def require(text: str, needle: str, what: str) -> None:
    if needle not in text:
        raise SystemExit('Missing ' + what + ': ' + needle)


def broker_policy() -> None:
    binderd = (ROOT / 'compat/binder/binderd.cc').read_text(encoding='utf-8')
    serve = method(binderd, 'void ServeAudioCapture(HANDLE pipe, In in) {')
    require(serve, 'process->role != peer::Role::kApplication', 'ServeAudioCapture application role')
    # Both backends (the desktop media host and the in-process broker) ask the policy.
    if serve.count('CaptureAuthorized(process, gesher::capture_policy::Kind::kMicrophone)') != 2:
        raise SystemExit('ServeAudioCapture must ask the microphone policy on both backends')
    require(binderd, 'gesher::capture_policy::Request request{process->uid, kind, process->installation',
            "the capture policy request's application uid")
    services = (ROOT / 'app/java/com/gesher/server/Services.java').read_text(encoding='utf-8')
    require(services, 'if (kind == Zygote.CapturePolicy.MICROPHONE) {\n'
            '                    return pm.checkUidPermission(android.Manifest.permission.RECORD_AUDIO, uid)',
            "the private system server's RECORD_AUDIO answer")


def generate(sources: dict[str, str]) -> str:
    binder, capture = sources[BINDER], sources[CAPTURE]
    production = {
        '@BINDER@': method(binder, 'bool binder_endpoint::UsesBrokeredAudioCapture() {') + '\n\n' +
                    method(binder, 'HANDLE binder_endpoint::OpenAudioCapture(bool info_only) {'),
        '@OPEN_SOURCE@': method(capture, 'std::unique_ptr<CaptureSource> OpenSource(std::string* error) {'),
        '@INFO@': method(capture, '  InputInfo Info() {'),
    }
    host = (ROOT / 'tests/media/audio_capture_broker_routing_host.cc.in').read_text(encoding='utf-8')
    for marker, body in production.items():
        host = host.replace(marker, body)
    return host


def build_and_run(host: str, cxx: list[str], work: Path, name: str, sanitize: bool) -> int:
    cpp = work / (name + '.cc')
    cpp.write_text(host, encoding='utf-8')
    binary = work / (name + ('.exe' if os.name == 'nt' else ''))
    command = cxx + ['-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fno-exceptions',
                     str(cpp), '-o', str(binary)]
    command += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if sanitize else []
    subprocess.run(command, check=True, timeout=90)
    return subprocess.run([str(binary)], timeout=15).returncode


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--negative-controls', action='store_true',
                        help='Also show that each guest-only revert of a routing site fails')
    args = parser.parse_args()
    broker_policy()
    sources = {path: (ROOT / path).read_text(encoding='utf-8') for path in (BINDER, CAPTURE)}
    host = generate(sources)
    print('audio capture routing SHA256 ' + hashlib.sha256(host.encode()).hexdigest(), flush=True)
    cxx = shlex.split(args.cxx)
    with tempfile.TemporaryDirectory(prefix='gesher-capture-routing-') as temporary:
        work = Path(temporary)
        if build_and_run(host, cxx, work, 'routing', args.sanitize) != 0:
            return 1
        if args.negative_controls:
            for name, (path, before, after) in MUTATIONS.items():
                mutated = dict(sources)
                assert mutated[path].count(before) == 1, name
                mutated[path] = mutated[path].replace(before, after)
                if build_and_run(generate(mutated), cxx, work, 'control-' + name, args.sanitize) == 0:
                    print('negative control passed unexpectedly: ' + name)
                    return 1
                print('negative control rejected: ' + name, flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
