#!/usr/bin/env python3
"""Exercise the protected broker's socket-handle swap against the fd table.

After the protected broker binds or connects an application's AF_UNIX socket,
socket.cc AdoptBrokeredSocket gives every fd of the description a new native
handle (fd.cc CurrentNativeSocket, ReplaceNativeSocket) and ws::Close closes
the earlier ones (winsock.cc CloseSupersededSockets). The production table
and these functions execute; Winsock's handles, the executable's descriptor
transaction and dup/close's publication are modeled as fd.cc runs them, and
the source checks below hold the production callers to that model. A
negative control runs the same fixture with the adopt's DescriptorGuard
removed and must see a dup publish the superseded handle.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GUARD = "  gesher::record_locks::DescriptorGuard descriptor_guard;\n"
RACE = "an fd dup published during the adopt holds the current handle"


def function(source: str, signature: str) -> str:
    if source.count(signature) != 1:
        raise ValueError("ambiguous production function: " + signature)
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def ordered(body: str, name: str, *needles: str) -> None:
    position = -1
    for needle in needles:
        found = body.find(needle, position + 1)
        if found < 0:
            raise ValueError(f"{name}: {needle!r} missing or out of order")
        position = found


def source_contracts(fd: str, socket: str, system: str, locks: str) -> None:
    # dup and dup2 read the source fd's handle and publish the copy in one
    # descriptor transaction, as the fixture's Dup does.
    ordered(function(fd, "int dup(int fd) {"), "dup", "DescriptorGuard", "LookupSocket(fd, &state)",
            "RegisterSocket(state)")
    ordered(function(fd, "static int DupTo("), "dup2", "DescriptorGuard", "LookupSocket(fd, &source)",
            "ReplaceSocket(fd2")
    # close removes the fd inside ClosingDescriptor, which holds the guard.
    ordered(function(fd, "int CloseDescriptor(int fd) {"), "close", "ClosingDescriptor transaction",
            "CloseFdBody(")
    if not re.search(r"class ClosingDescriptor \{.*?DescriptorGuard guard_;", locks, re.S):
        raise ValueError("ClosingDescriptor no longer holds the descriptor transaction")
    adopt = function(socket, "int AdoptBrokeredSocket(")
    ordered(adopt, "AdoptBrokeredSocket", GUARD.strip(), "status(description.status_mutex);", "CurrentNativeSocket(",
            "ws::Refresh(current", "ReplaceNativeSocket(")
    # The mode and timeout setters write the handle the fd holds under the
    # status_mutex the adopt holds, so the latest setting reaches the new one.
    for name, needle in (("FIONBIO", "if (request == FIONBIO) {"), ("F_SETFL", "case F_SETFL:")):
        start = system.index(needle)
        body = system[start:system.index("return 0;" if name == "F_SETFL" else "\n    }\n", start)]
        ordered(body, name, "std::lock_guard<std::mutex> lock(state.description->status_mutex);", "LookupSocket(fd, &current)", "SetLogicalNonblocking(current.socket")
    for name, signature, call in (("setsockopt", "int setsockopt(", "ws::SetOption(current.socket"),
                                  ("getsockopt", "int getsockopt(", "ws::GetOption(current.socket")):
        body = function(socket, signature)
        start = body.index("name == SO_RCVTIMEO || name == SO_SNDTIMEO)) {\n    if (")
        ordered(body[start:], name + " timeouts", "std::lock_guard<std::mutex> status(state.description->status_mutex);", "LookupSocket(fd, &current)", call)


def build(cxx: str, sanitize: bool, text: str, folder: Path, name: str) -> Path:
    source, executable = folder / (name + ".cc"), folder / name
    source.write_text(text)
    command = shlex.split(cxx) + ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fno-exceptions",
                                  "-pthread", "-I" + str(ROOT / "compat/posix/src")]
    if sanitize:
        command += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
    subprocess.run(command + [str(source), "-o", str(executable)], check=True, timeout=180)
    return executable


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    fd = (ROOT / "compat/posix/src/fd.cc").read_text()
    socket = (ROOT / "compat/posix/src/socket.cc").read_text()
    native = (ROOT / "compat/posix/src/winsock.cc").read_text()
    system = (ROOT / "compat/posix/src/system.cc").read_text()
    locks = (ROOT / "compat/posix/src/record_lock_descriptors.h").read_text()
    source_contracts(fd, socket, system, locks)
    print("source contracts: dup, dup2, close, adopt, mode and timeout setters: ok", flush=True)
    first, after = "namespace gesher {\nnamespace {\n\n", "// Stateless logical devices"
    if fd.count(first) != 1 or fd.count(after) != 1:
        raise ValueError("ambiguous socket registry boundary")
    adopt = function(socket, "int AdoptBrokeredSocket(")
    if adopt.count(GUARD) != 1:
        raise ValueError("ambiguous adopt descriptor transaction")
    replacements = {
        "@SUPERSEDED@": function(native, "void CloseSupersededSockets("),
        "@REGISTRY@": fd[fd.index(first) + len(first):fd.index(after)],
        "@LOOKUP@": function(fd, "bool LookupSocket(") + function(fd, "bool CurrentNativeSocket(") +
                    function(fd, "bool ReplaceNativeSocket("),
        "@ADOPT@": adopt,
    }
    template = (ROOT / "tests/native/socket_brokered_adopt_host.cc.in").read_text()
    control = template
    for marker, body in replacements.items():
        if template.count(marker) != 1:
            raise ValueError("ambiguous fixture marker: " + marker)
        template = template.replace(marker, body)
        control = control.replace(marker, body.replace(GUARD, "") if marker == "@ADOPT@" else body)
        print(marker.strip("@") + " SHA256 " + hashlib.sha256(body.encode()).hexdigest(), flush=True)
    with tempfile.TemporaryDirectory(prefix="gesher-socket-adopt-") as temporary:
        folder = Path(temporary)
        production = build(args.cxx, args.sanitize, template, folder, "production")
        negative = build(args.cxx, args.sanitize, control, folder, "control")
        result = subprocess.run([str(production)], check=False, timeout=60).returncode
        if result != 0:
            return result
        control_run = subprocess.run([str(negative)], check=False, timeout=60, capture_output=True, text=True)
        if control_run.returncode == 0 or RACE not in control_run.stderr:
            print("FAIL negative control: an adopt outside the descriptor transaction was not caught", flush=True)
            print(control_run.stdout + control_run.stderr, flush=True)
            return 1
        print(control_run.stderr.strip(), flush=True)
        print("negative control (adopt without DescriptorGuard): dup race detected as expected", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
