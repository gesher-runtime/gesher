// gesher-base: the abstract AF_UNIX namespace (abstract_unix.h).
#include "abstract_unix.h"

#include <bcrypt.h>

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace gesher::abstract_unix {
namespace {

// sun_path is 108 bytes and Winsock wants the path NUL-terminated in it.
constexpr size_t kMaxAddressBytes = 107;

// Eight bytes of SHA-256: a collision within one application's names is
// out of reach, and the file name stays short enough for sun_path.
constexpr size_t kNameHashBytes = 8;

constexpr wchar_t kLeafPrefix[] = L"gu-";
constexpr wchar_t kLockSuffix[] = L".lock";

// A lock file is briefly "delete pending" while its last owner closes it.
constexpr int kDeletePendingRetries = 50;

std::string Utf8(std::wstring_view text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string result(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size,
                      nullptr, nullptr);
  return result;
}

// The scope key and the name, NUL-separated: a key never holds a NUL, so
// no other (key, name) pair hashes the same bytes.
bool HashName(std::string_view key, std::string_view name, std::array<uint8_t, 32>* digest) {
  std::vector<uint8_t> input(key.begin(), key.end());
  input.push_back(0);
  input.insert(input.end(), name.begin(), name.end());
  const NTSTATUS status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, input.data(),
                                     static_cast<ULONG>(input.size()), digest->data(),
                                     static_cast<ULONG>(digest->size()));
  return BCRYPT_SUCCESS(status);
}

std::wstring LeafName(const std::array<uint8_t, 32>& digest) {
  static constexpr wchar_t kDigits[] = L"0123456789abcdef";
  std::wstring leaf = kLeafPrefix;
  for (size_t i = 0; i < kNameHashBytes; ++i) {
    leaf += kDigits[digest[i] >> 4];
    leaf += kDigits[digest[i] & 15];
  }
  return leaf;
}

std::wstring Join(std::wstring directory, const std::wstring& leaf) {
  while (!directory.empty() && (directory.back() == L'\\' || directory.back() == L'/')) directory.pop_back();
  return directory + L"\\" + leaf;
}

// The full path if it fits sun_path; empty otherwise.
Target Fitting(const std::wstring& directory, const std::wstring& leaf) {
  Target target{Join(directory, leaf), {}};
  target.address = Utf8(target.file);
  if (target.address.empty() || target.address.size() > kMaxAddressBytes) return {};
  return target;
}

std::wstring ShortDirectory(const std::wstring& directory) {
  const DWORD needed = GetShortPathNameW(directory.c_str(), nullptr, 0);
  if (needed == 0) return {};
  std::wstring result(needed, L'\0');
  const DWORD length = GetShortPathNameW(directory.c_str(), result.data(), needed);
  if (length == 0 || length >= needed) return {};
  result.resize(length);
  return result;
}

bool IsMissing(DWORD error) {
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

}  // namespace

Scope ScopeFor(std::wstring temporary_directory, std::string_view package,
               std::wstring_view data_root) {
  Scope scope;
  scope.directory = std::move(temporary_directory);
  scope.key.assign(package);
  scope.key += '|';
  scope.key += Utf8(data_root);
  return scope;
}

Status Locate(const Scope& scope, std::string_view name, Target* target, DWORD* error) {
  *error = ERROR_SUCCESS;
  if (scope.directory.empty()) return *error = ERROR_PATH_NOT_FOUND, Status::kFailed;
  std::array<uint8_t, 32> digest{};
  if (!HashName(scope.key, name, &digest)) return *error = ERROR_INTERNAL_ERROR, Status::kFailed;
  const std::wstring leaf = LeafName(digest);
  *target = Fitting(scope.directory, leaf);
  if (!target->file.empty()) return Status::kOk;
  const std::wstring short_directory = ShortDirectory(scope.directory);
  if (!short_directory.empty()) *target = Fitting(short_directory, leaf);
  return target->file.empty() ? Status::kTooLong : Status::kOk;
}

Binding::Binding(std::wstring socket_file, HANDLE lock)
    : socket_file_(std::move(socket_file)), lock_(lock), owner_process_(GetCurrentProcessId()) {}

Binding::~Binding() {
  // A fork copies this object into a child, where neither the file nor the
  // handle value is the child's to release.
  if (owner_process_ != GetCurrentProcessId()) return;
  const DWORD saved = GetLastError();
  // Delete the socket file before freeing the name: whoever takes the name
  // next never finds this binding's file.
  if (bound_) DeleteFileW(socket_file_.c_str());
  CloseHandle(lock_);
  SetLastError(saved);
}

Status Binding::Reserve(const Target& target, std::unique_ptr<Binding>* binding, DWORD* error) {
  *error = ERROR_SUCCESS;
  const std::wstring lock_file = target.file + kLockSuffix;
  HANDLE lock = INVALID_HANDLE_VALUE;
  for (int attempt = 0; attempt <= kDeletePendingRetries; ++attempt) {
    // No sharing: a second opener fails while the owner lives. Windows closes
    // the handle when the owner dies, and the file goes with it.
    lock = CreateFileW(lock_file.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (lock != INVALID_HANDLE_VALUE) break;
    *error = GetLastError();
    if (*error == ERROR_SHARING_VIOLATION) return Status::kInUse;
    if (*error != ERROR_ACCESS_DENIED) return Status::kFailed;
    Sleep(1);
  }
  if (lock == INVALID_HANDLE_VALUE) return Status::kFailed;
  // A socket file left with the name free belongs to a dead owner.
  if (!DeleteFileW(target.file.c_str()) && !IsMissing(GetLastError())) {
    *error = GetLastError();
    CloseHandle(lock);
    return Status::kFailed;
  }
  *error = ERROR_SUCCESS;
  binding->reset(new Binding(target.file, lock));
  return Status::kOk;
}

Status FindListener(const Target& target, DWORD* error) {
  *error = ERROR_SUCCESS;
  if (GetFileAttributesW(target.file.c_str()) != INVALID_FILE_ATTRIBUTES) return Status::kOk;
  *error = GetLastError();
  return IsMissing(*error) ? Status::kNoListener : Status::kFailed;
}

std::string PublicName(std::string_view name) {
  std::string bytes(1, '\0');
  bytes.append(name);
  return bytes;
}

}  // namespace gesher::abstract_unix
