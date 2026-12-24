// Trusted process bootstrap for Android external-storage authorization.
#pragma once

#include <string>
#include <string_view>

namespace gesher {

// Call before ART/ELF application code or constructors can change environ.
// The immutable identity is shared by all gesher_posix copies in the process.
void InitializeExternalStoragePolicy();

// What keys a process's abstract AF_UNIX namespace (compat/posix/src/
// abstract_unix.h): the application, its data directory, and the TEMP directory
// its names live in. All three are the frozen launch values, so a later change
// of the process environment cannot move a process into another application's
// namespace. No new authority: a process without an application identity has
// an empty package, as before.
struct AbstractNamespaceIdentity {
  std::string package;
  std::wstring data_root;
  std::wstring temp_directory;
};
AbstractNamespaceIdentity ExternalStorageAbstractNamespaceIdentity();

// App aliases and policy checks use the same frozen launch data directory.
// System tools without an app identity retain their ordinary environment.
std::wstring ExternalStorageDataRoot();

// Windows path of this app's own data directory (`<data root>\data\<package>`),
// from its frozen launch identity. Empty for system processes. Unlike
// ProtectedAppDataDirectory it does not depend on the protected route being
// configured, so it is stable from the first call.
std::wstring ExternalStorageAppDataDirectory();

// Guest path of this protected app's private data directory, from its frozen
// launch identity. Empty for system processes and non-protected launches.
std::string ProtectedAppDataDirectory();

// This protected app's code cache under its whitespace-free name
// (code_cache_alias.h). CodeCacheAliasTarget: for MapPath, `path` under
// code_cache_alias::kPrefix as the same name under the code cache.
// CodeCacheAliasName: for /proc/self/maps, a Linux path in the code cache as
// named under kPrefix. Both are false in system processes, non-protected
// launches, and for names they do not cover.
bool CodeCacheAliasTarget(const char* path, std::string* target);
bool CodeCacheAliasName(const std::string& guest, std::string* alias);

// App aliases and policy checks use the same frozen launch user profile.
// System tools without an app identity retain their ordinary environment.
std::wstring ExternalStorageUserProfile();

// An application's ProcessBuilder/exec environment cannot change the child's
// storage identity. A trusted system process can still launch new identities.
std::wstring ExternalStorageChildEnvironment(const wchar_t* environment);

// True when the PC storage setting is on and `volume` ("USER", or an upper-case
// drive letter listed in pc_drives) is exposed as /storage/PC-<volume>.
bool PcStorageVolumeExposed(std::string_view volume);

// Records that `windows_path` was mapped from a /storage/PC-* path on this
// thread: the next policy check of that name applies the PC storage rules
// (docs/pc-storage.md). Other paths keep the ordinary policy.
void NotePcStorageMapping(const std::wstring& windows_path);
bool HasPcStorageMapping(const std::wstring& windows_path);

// Records that `windows_path` was just mapped from a path other than
// /storage/PC-*: a stale PC mapping of the same name no longer applies.
void ForgetPcStorageMapping(const std::wstring& windows_path);

// Returns true if `canon_path` is a blocked Windows/PC system path or
// internal $ANDROID_DATA path that applications may never access.
bool IsBlockedPcSystemPath(const std::wstring& canon_path, const std::wstring& data_root);
bool IsBlockedPcSystemPath(const std::wstring& canon_path, const std::wstring& data_root,
                           const std::wstring& user_profile);

}  // namespace gesher
