// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
#include "protected_file_transfer.h"
#include "../posix/include/gesher/file_description.h"
#include "../posix/include/gesher/ofd_shared.h"
#include "../posix/src/binder_wire.h"
#include <winternl.h>
#include <array>
#include <cstring>
#include <string_view>
namespace gesher::binder {
namespace {
struct Owned { HANDLE handle = nullptr; ~Owned() { if (handle) CloseHandle(handle); } };
bool Capability(const char (&name)[33]) {
  if (!name[0]) { for (char c : name) if (c) return false; return true; }
  if (name[32]) return false;
  for (size_t i = 0; i < 32; ++i) if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
  return true;
}
bool NullDevice(HANDLE file) {
  using Query = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  alignas(UNICODE_STRING) std::array<BYTE, 1024> bytes{};
  if (!query || query(file, 1, bytes.data(), static_cast<ULONG>(bytes.size()), nullptr) < 0) return false;
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(bytes.data());
  return name->Buffer && name->Length == 12 * sizeof(wchar_t) && std::wstring_view(name->Buffer, 12) == L"\\Device\\Null";
}
bool CompletedFence(HANDLE file) {
  struct Object { ULONG attributes, access, handles, pointers; ULONG reserved[10]; } object{};
  struct Event { ULONG type; LONG state; } event{};
  using Query = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto object_query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  const auto event_query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryEvent"));
  alignas(UNICODE_STRING) std::array<BYTE, 2048> buffer{};
  if (!object_query || !event_query || object_query(file, 0, &object, sizeof(object), nullptr) < 0 || object.access != (SYNCHRONIZE | 1u) ||
      event_query(file, 0, &event, sizeof(event), nullptr) < 0 || event.type != 0 || event.state == 0 ||
      object_query(file, 1, buffer.data(), static_cast<ULONG>(buffer.size()), nullptr) < 0) return false;
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(buffer.data());
  if (!name->Buffer || name->Length % 2) return false;
  std::wstring_view text(name->Buffer, name->Length / 2); const auto slash = text.rfind(L'\\'); if (slash != text.npos) text.remove_prefix(slash + 1);
  return text.size() == std::wstring_view(L"Gesher.NativeFence.v1.").size() + 32 && text.starts_with(L"Gesher.NativeFence.v1.");
}
}
DWORD ReduceSealedProtectedFile(HANDLE file, HANDLE* reduced) {
  if (!reduced || *reduced) return ERROR_INVALID_PARAMETER;
  if (GetFileType(file) != FILE_TYPE_DISK) return ERROR_SUCCESS;
  FILE_STANDARD_INFO standard{};
  if (!GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard))) return GetLastError();
  if (standard.Directory) return ERROR_SUCCESS;
  using QueryEa = LONG(NTAPI*)(HANDLE, IO_STATUS_BLOCK*, void*, ULONG, BOOLEAN, void*, ULONG, ULONG*, BOOLEAN);
  using QueryObject = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto query = reinterpret_cast<QueryEa>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryEaFile"));
  const auto object_query = reinterpret_cast<QueryObject>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  if (!query || !object_query) return ERROR_NOT_SUPPORTED;
  // Read only the security-relevant EA of the exact pinned file. A write-only
  // Android FD need not itself carry READ_EA; this metadata handle never leaves
  // the authority and is never used to read application data.
  Owned metadata; metadata.handle = ReOpenFile(file, FILE_READ_EA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
  if (metadata.handle == INVALID_HANDLE_VALUE) { metadata.handle = nullptr; return GetLastError(); }
  constexpr char name[] = "GESHER.SEALS";
  struct GetEa { ULONG next = 0; UCHAR length = sizeof(name) - 1; char name[sizeof("GESHER.SEALS")]{}; } selected;
  std::memcpy(selected.name, name, sizeof(name)); alignas(8) std::array<BYTE, 64> out{}; IO_STATUS_BLOCK io{};
  const LONG status = query(metadata.handle, &io, out.data(), static_cast<ULONG>(out.size()), TRUE, &selected, sizeof(selected), nullptr, TRUE);
  // No EAs / unsupported EA filesystem cannot contain a Gesher memfd seal.
  if (status == static_cast<LONG>(0xc0000052u) || status == static_cast<LONG>(0xc000004fu) || status == static_cast<LONG>(0xc00000bbu)) return ERROR_SUCCESS;
  if (status < 0 || io.Information < 8) return ERROR_INVALID_DATA;
  USHORT bytes = 0; std::memcpy(&bytes, out.data() + 6, 2); if (!bytes) return ERROR_SUCCESS;
  const size_t length = out[5], value = 8 + length + 1;
  if (bytes != 4 || length != sizeof(name) - 1 || value + bytes > io.Information || std::memcmp(out.data() + 8, name, sizeof(name))) return ERROR_INVALID_DATA;
  uint32_t seals = 0; std::memcpy(&seals, out.data() + value, 4);
  if (!(seals & (8u | 16u))) return ERROR_SUCCESS; // F_SEAL_WRITE / F_SEAL_FUTURE_WRITE
  struct Object { ULONG attributes, access, handles, pointers; ULONG reserved[10]; } object{};
  if (object_query(file, 0, &object, sizeof(object), nullptr) < 0) return ERROR_INVALID_HANDLE;
  const DWORD rights = object.access & ~(FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | WRITE_DAC | WRITE_OWNER | DELETE);
  if (!DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), reduced, rights, FALSE, 0)) return GetLastError();
  return ERROR_SUCCESS;
}

bool ValidProtectedFile(HANDLE file, HANDLE shared, uint32_t kind) {
  if (!file || file == INVALID_HANDLE_VALUE) return false;
  if (kind == binder_wire::kNativeFenceFileDescription) return !shared && CompletedFence(file);
  if (kind > 2 || !shared) return false;
  const DWORD type = GetFileType(file);
  if (kind == 0) {
    if (type == FILE_TYPE_DISK) { FILE_STANDARD_INFO info{}; if (!GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info))) return false; }
    else if (type == FILE_TYPE_PIPE) { DWORD flags = 0; if (!GetNamedPipeInfo(file, &flags, nullptr, nullptr, nullptr)) return false; }
    else return false;
  } else if (type != FILE_TYPE_CHAR || !NullDevice(file)) return false;
  // Runtime OFDs are small anonymous committed sections. Reject reserved,
  // image and file-backed mappings before reading attacker-controlled memory.
  struct Section { void* base; ULONG attributes; LARGE_INTEGER size; } section{};
  using QuerySection = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  const auto query = reinterpret_cast<QuerySection>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySection"));
  if (!query || query(shared, 0, &section, sizeof(section), nullptr) < 0 ||
      !(section.attributes & SEC_COMMIT) || (section.attributes & (SEC_RESERVE | SEC_IMAGE | SEC_FILE)) ||
      section.size.QuadPart < static_cast<LONGLONG>(sizeof(OfdShared)) || section.size.QuadPart > 4096) return false;
  void* view = MapViewOfFile(shared, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(OfdShared)); if (!view) return false;
  OfdShared header{}; SIZE_T copied = 0;
  const bool readable = ReadProcessMemory(GetCurrentProcess(), view, &header, sizeof(header), &copied) && copied == sizeof(header);
  UnmapViewOfFile(view); if (!readable) return false;
  return header.magic == ofd_transfer::kMagic && header.version == ofd_transfer::kVersion &&
      Capability(header.pipe_gate) && Capability(header.revocation) &&
      (header.pipe_native == 0 || header.pipe_native == 1) && (header.pipe_transition == 0 || header.pipe_transition == 1);
}
DWORD DuplicateManagedFile(HANDLE sender_process, HANDLE consumer_process, uint64_t file, uint64_t shared,
    uint32_t kind, uint32_t flags, ProtectedFileTransfer* result) {
  if (!sender_process || !consumer_process || !file || file > INTPTR_MAX || shared > INTPTR_MAX || !result || result->file || result->shared ||
      kind == binder_wire::kApplicationSharedMemoryDescription || (kind == binder_wire::kNativeFenceFileDescription ? flags != binder_wire::kCompletedNativeFenceMetadata : flags != 0)) return ERROR_INVALID_PARAMETER;
  Owned source, metadata, sealed;
  if (!DuplicateHandle(sender_process, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(file)), GetCurrentProcess(), &source.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (shared && !DuplicateHandle(sender_process, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared)), GetCurrentProcess(), &metadata.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (!ValidProtectedFile(source.handle, metadata.handle, kind)) return ERROR_INVALID_DATA;
  if (kind == 0) { const auto status = ReduceSealedProtectedFile(source.handle, &sealed.handle); if (status) return status; }
  HANDLE remote_file = nullptr, remote_shared = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), sealed.handle ? sealed.handle : source.handle, consumer_process, &remote_file, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (metadata.handle && !DuplicateHandle(GetCurrentProcess(), metadata.handle, consumer_process, &remote_shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
    const DWORD status = GetLastError(); DuplicateHandle(consumer_process, remote_file, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE); return status;
  }
  *result = {reinterpret_cast<uintptr_t>(remote_file), reinterpret_cast<uintptr_t>(remote_shared), kind}; return ERROR_SUCCESS;
}

DWORD DuplicateProtectedFile(const ProtectedPeers::Peer& sender, const ProtectedPeers::Peer& consumer,
    uint64_t file, uint64_t shared, uint32_t kind, uint32_t flags,
    ProtectedSharedMemory& application_memory, ProtectedFileTransfer* result) {
  if (!sender || !consumer || !sender->live() || !consumer->live() || !result || result->file || result->shared ||
      !file || file > INTPTR_MAX || shared > INTPTR_MAX) return ERROR_ACCESS_DENIED;
  Owned source;
  if (!DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(file)), GetCurrentProcess(), &source.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  bool reduced = false; uint64_t read_only = 0;
  DWORD status = application_memory.TryReducePinned(sender, consumer, source.handle, &read_only, &reduced);
  if (status != ERROR_SUCCESS) return status;
  if (reduced) { *result = {read_only, 0, binder_wire::kApplicationSharedMemoryDescription}; return ERROR_SUCCESS; }
  if (kind == binder_wire::kApplicationSharedMemoryDescription ||
      (kind == binder_wire::kNativeFenceFileDescription ? flags != binder_wire::kCompletedNativeFenceMetadata : flags != 0)) return ERROR_ACCESS_DENIED;
  Owned metadata;
  if (shared && !DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared)), GetCurrentProcess(), &metadata.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (!ValidProtectedFile(source.handle, metadata.handle, kind)) return ERROR_INVALID_DATA;
  Owned sealed;
  if (kind == 0) { status = ReduceSealedProtectedFile(source.handle, &sealed.handle); if (status != ERROR_SUCCESS) return status; }
  HANDLE remote_file = nullptr, remote_shared = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), sealed.handle ? sealed.handle : source.handle, consumer->process(), &remote_file, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  if (metadata.handle && !DuplicateHandle(GetCurrentProcess(), metadata.handle, consumer->process(), &remote_shared, 0, FALSE, DUPLICATE_SAME_ACCESS)) status = GetLastError();
  if (!sender->live() || !consumer->live()) status = ERROR_PROCESS_ABORTED;
  if (status != ERROR_SUCCESS) {
    DuplicateHandle(consumer->process(), remote_file, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    if (remote_shared) DuplicateHandle(consumer->process(), remote_shared, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    return status;
  }
  *result = {reinterpret_cast<uintptr_t>(remote_file), reinterpret_cast<uintptr_t>(remote_shared), kind}; return ERROR_SUCCESS;
}

DWORD CaptureManagedFile(HANDLE sender_process, uint64_t file, uint64_t shared,
    uint32_t kind, uint32_t flags, ProtectedFileTransfer* result) {
  return DuplicateManagedFile(sender_process, GetCurrentProcess(), file, shared, kind, flags, result);
}

DWORD CaptureProtectedFile(const ProtectedPeers::Peer& sender, uint64_t file,
    uint64_t shared, uint32_t kind, uint32_t flags,
    ProtectedSharedMemory& application_memory, ProtectedFileTransfer* result) {
  if (!sender || !sender->live() || !file || file > INTPTR_MAX || shared > INTPTR_MAX ||
      !result || result->file || result->shared) return ERROR_ACCESS_DENIED;
  Owned source, metadata, reduced;
  if (!DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(file)),
      GetCurrentProcess(), &source.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  bool matched = false;
  DWORD status = application_memory.ReduceOwned(sender, source.handle, &reduced.handle, &matched);
  if (status != ERROR_SUCCESS) return status;
  if (matched) {
    *result = {reinterpret_cast<uintptr_t>(reduced.handle), 0, binder_wire::kApplicationSharedMemoryDescription};
    reduced.handle = nullptr; return ERROR_SUCCESS;
  }
  if (shared && !DuplicateHandle(sender->process(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared)),
      GetCurrentProcess(), &metadata.handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) return GetLastError();
  status = CaptureManagedFile(GetCurrentProcess(), reinterpret_cast<uintptr_t>(source.handle),
      reinterpret_cast<uintptr_t>(metadata.handle), kind, flags, result);
  if (!sender->live() && status == ERROR_SUCCESS) {
    CloseHandle(reinterpret_cast<HANDLE>(result->file));
    if (result->shared) CloseHandle(reinterpret_cast<HANDLE>(result->shared));
    *result = {}; return ERROR_PROCESS_ABORTED;
  }
  return status;
}
}
