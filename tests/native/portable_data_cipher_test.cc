// Real Windows CNG envelope checks with synthetic files only. No profile-export,
// private-account migration or credential-dialog qualification is claimed.
#include "../../compat/usb_storage/portable_data_cipher.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
namespace {
using namespace gesher::usb_storage;
int checks = 0;
void Check(bool value, const char* message) { ++checks; if (!value) { std::fprintf(stderr, "FAIL: %s (%lu)\n", message, GetLastError()); std::exit(1); } }
struct File {
  HANDLE handle;
  File(const std::wstring& path, bool create) : handle(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
      nullptr, create ? CREATE_NEW : OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) { Check(handle != INVALID_HANDLE_VALUE, "owned fixture file"); }
  ~File() { CloseHandle(handle); }
};
std::span<const std::byte> Password(const char* value) { return {reinterpret_cast<const std::byte*>(value), std::strlen(value)}; }
const char* password = "Portable test password";
std::vector<BYTE> Bytes(const std::wstring& path) {
  File file(path, false); LARGE_INTEGER length{}; Check(GetFileSizeEx(file.handle, &length) && length.QuadPart < 4 * 1024 * 1024, "fixture size");
  std::vector<BYTE> bytes(static_cast<size_t>(length.QuadPart)); DWORD read = 0;
  Check(ReadFile(file.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size(), "fixture read"); return bytes;
}
void Put(const std::wstring& path, const std::vector<BYTE>& bytes) {
  File file(path, true); DWORD written = 0;
  Check(WriteFile(file.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size(), "fixture write");
}
DWORD Decode(const std::wstring& from, const std::wstring& to, const char* secret = password) {
  File input(from, false), output(to, true); return DecryptPortableData(input.handle, output.handle, Password(secret));
}
}
int wmain(int argc, wchar_t** argv) {
  Check(argc == 2 || argc == 3, "fixture directory argument");
  const std::wstring root = std::wstring(argv[1]) + L"\\";
  std::vector<BYTE> plain(1024 * 1024 + 37);
  for (size_t i = 0; i != plain.size(); ++i) plain[i] = static_cast<BYTE>(i * 131 + 17);
  if (argc == 3) {
    Check(Decode(root + L"java.enc", root + L"java-decoded.bin") == 0, "independent Java AES-GCM envelope accepted");
    Check(Bytes(root + L"java-decoded.bin") == plain, "independent Java plaintext preserved");
  } else {
    Put(root + L"plain.bin", plain);
    for (const auto* name : {L"native.enc", L"second.enc"}) {
      File input(root + L"plain.bin", false), output(root + name, true);
      Check(EncryptPortableData(input.handle, output.handle, Password(password)) == 0, "real CNG encryption");
    }
    const auto cipher = Bytes(root + L"native.enc");
    Check(cipher != Bytes(root + L"second.enc"), "fresh salt and nonce for each envelope");
    Check(Decode(root + L"native.enc", root + L"decoded.bin") == 0 && Bytes(root + L"decoded.bin") == plain, "multi-chunk roundtrip");
    {
      File output(root + L"stream.enc", true); size_t offset = 0;
      const PortableDataSource source = [&](std::span<std::byte> destination, size_t* count) {
        *count = std::min({destination.size(), size_t(137), plain.size() - offset});
        std::memcpy(destination.data(), plain.data() + offset, *count); offset += *count; return DWORD(ERROR_SUCCESS);
      };
      Check(EncryptPortableDataStream(output.handle, Password(password), source) == 0 && offset == plain.size(), "fragmented archive source encrypted without plaintext staging");
    }
    {
      File input(root + L"stream.enc", false); std::vector<BYTE> result;
      const PortableDataSink sink = [&](std::span<const std::byte> block) {
        const auto* bytes = reinterpret_cast<const BYTE*>(block.data()); result.insert(result.end(), bytes, bytes + block.size()); return DWORD(ERROR_SUCCESS);
      };
      Check(DecryptPortableDataStream(input.handle, Password(password), sink) == 0 && result == plain, "archive sink receives exact verified stream");
    }
    Check(Decode(root + L"native.enc", root + L"wrong.bin", "wrong password") != 0, "wrong password rejected");
    Check(Bytes(root + L"wrong.bin").empty(), "first authentication failure releases no plaintext");
    auto corrupt = cipher; corrupt[64 + 12 + 1024 * 1024 + 16 + 12] ^= 1;
    Put(root + L"corrupt.enc", corrupt);
    Check(Decode(root + L"corrupt.enc", root + L"corrupt.bin") != 0, "later chunk tamper rejected");
    auto truncated = cipher; truncated.resize(truncated.size() - 28);
    Put(root + L"truncated.enc", truncated);
    Check(Decode(root + L"truncated.enc", root + L"truncated.bin") != 0, "missing authenticated end rejected");
    {
      File input(root + L"truncated.enc", false); size_t received = 0;
      Check(DecryptPortableDataStream(input.handle, Password(password), [&](std::span<const std::byte> block) {
        received += block.size(); return DWORD(ERROR_SUCCESS);
      }) != 0 && received == plain.size(), "verified prefix cannot qualify a missing final archive tag");
    }
    {
      File input(root + L"stream.enc", false);
      Check(DecryptPortableDataStream(input.handle, Password(password), [](std::span<const std::byte>) {
        return DWORD(ERROR_DISK_FULL);
      }) == ERROR_DISK_FULL, "private archive sink failure remains authoritative");
    }
    auto trailing = cipher; trailing.push_back(1); Put(root + L"trailing.enc", trailing);
    Check(Decode(root + L"trailing.enc", root + L"trailing.bin") != 0, "trailing bytes rejected");
    auto reordered = cipher; reordered[64] = 1; Put(root + L"reordered.enc", reordered);
    Check(Decode(root + L"reordered.enc", root + L"reordered.bin") != 0, "wrong sequence rejected");
    auto header = cipher; header[12] ^= 1; Put(root + L"header.enc", header);
    Check(Decode(root + L"header.enc", root + L"header.bin") != 0, "unsupported KDF work factor rejected before derivation");
    Put(root + L"empty.bin", {});
    { File input(root + L"empty.bin", false), output(root + L"empty.enc", true);
      Check(EncryptPortableData(input.handle, output.handle, Password(password)) == 0, "authenticated empty envelope"); }
    Check(Decode(root + L"empty.enc", root + L"empty-decoded.bin") == 0 && Bytes(root + L"empty-decoded.bin").empty(), "empty envelope verified");
  }
  std::printf("PASS: %d real Windows portable envelope checks\n", checks); return 0;
}
