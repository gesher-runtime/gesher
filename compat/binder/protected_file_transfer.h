// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#pragma once
#include "protected_shared_memory.h"
namespace gesher::binder {
struct ProtectedFileTransfer { uint64_t file = 0, shared = 0; uint32_t kind = 0; };
// Capture and validate before taking Binder's registry lock. Filesystem metadata
// operations can block on a delegated network file; the returned handles pin the
// validated objects so publication later needs only DuplicateHandle.
DWORD CaptureManagedFile(HANDLE sender_process, uint64_t file, uint64_t shared,
    uint32_t kind, uint32_t flags, ProtectedFileTransfer* result);
DWORD CaptureProtectedFile(const ProtectedPeers::Peer& sender, uint64_t file,
    uint64_t shared, uint32_t kind, uint32_t flags,
    ProtectedSharedMemory& application_memory, ProtectedFileTransfer* result);
// Duplicates exact owned objects between authenticated live peers. No pathname,
// numeric PID lookup or sender-selected type can turn another object into a file.
DWORD DuplicateProtectedFile(const ProtectedPeers::Peer& sender,
    const ProtectedPeers::Peer& consumer, uint64_t file, uint64_t shared,
    uint32_t kind, uint32_t flags, ProtectedSharedMemory& application_memory,
    ProtectedFileTransfer* result);
DWORD DuplicateManagedFile(HANDLE sender_process, HANDLE consumer_process,
    uint64_t file, uint64_t shared, uint32_t kind, uint32_t flags,
    ProtectedFileTransfer* result);
// Shared by Binder and SCM_RIGHTS after they have captured actual objects.
DWORD ReduceSealedProtectedFile(HANDLE file, HANDLE* read_only);
bool ValidProtectedFile(HANDLE file, HANDLE shared, uint32_t kind);
}
