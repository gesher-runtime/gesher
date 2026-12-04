// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <span>
#include <cstddef>
#include <functional>

namespace gesher::usb_storage {
// File-envelope primitive, not a profile export API. Callers retain both regular
// files, provide an empty output, and publish only after success. Decryption's
// output MUST be authority-private staging: a later failed chunk invalidates the
// entire output. Passwords are exact UTF-8 bytes, never command-line arguments.
DWORD EncryptPortableData(HANDLE input, HANDLE output, std::span<const std::byte> password);
DWORD DecryptPortableData(HANDLE input, HANDLE private_staging, std::span<const std::byte> password);
// Trusted authority archive callbacks. A source returns zero bytes only at EOF.
// A sink receives individually verified chunks; it must roll back its entire
// private generation if the final return status is not success.
using PortableDataSource = std::function<DWORD(std::span<std::byte>, size_t*)>;
using PortableDataSink = std::function<DWORD(std::span<const std::byte>)>;
DWORD EncryptPortableDataStream(HANDLE output, std::span<const std::byte> password, const PortableDataSource& source);
DWORD DecryptPortableDataStream(HANDLE input, std::span<const std::byte> password, const PortableDataSink& private_sink);
}
