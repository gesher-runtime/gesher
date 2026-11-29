// gesher bionic shim: libraries stored in an APK, opened by a
// "base.apk!/lib/x86_64/libfoo.so" path, as bionic's linker opens them
// (linker.cpp open_library_in_zipfile, android-16.0.0_r4). An app that does
// not extract its native libraries, or code that loads one from its assets
// (LSPatch's System.load of base.apk!/assets/lspatch/so/<abi>/liblspatch.so),
// passes such a path to System.load or dlopen. docs/native-libs.md.
#include "extra_bionic.h"

#include <gesher/elf_loader.h>

#include <ziparchive/zip_archive.h>

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <string>

namespace gesher::bionic {
namespace {

constexpr char kZipFileSeparator[] = "!/";
// bionic's buffer for the path (open_library_in_zipfile): a longer one is ignored.
constexpr size_t kMaxZipLibraryPath = 512;
// bionic requires the entry's offset to be a multiple of the page size.
constexpr uint64_t kPageSize = 4096;

// bionic's normalize_path (linker_utils.cpp): removes "/./", "//" and
// "<dir>/..". The path must be absolute; on Windows a drive ("D:/...") is
// absolute too, and is kept as it is.
bool NormalizePath(const char* path, std::string* normalized) {
  std::string prefix;
  if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
      path[1] == ':' && path[2] == '/') {
    prefix.assign(path, 2);
    path += 2;
  }
  if (path[0] != '/') return false;
  std::string out;
  const char* in = path;
  while (*in != 0) {
    if (*in == '/') {
      const char c1 = in[1];
      if (c1 == '.') {
        const char c2 = in[2];
        if (c2 == '/') {
          in += 2;
          continue;
        } else if (c2 == '.' && (in[3] == '/' || in[3] == 0)) {
          in += 3;
          while (!out.empty()) {
            const char last = out.back();
            out.pop_back();
            if (last == '/') break;
          }
          if (in[0] == 0) out += '/';  // keep '/' (or write the first one for "/..")
          continue;
        }
      } else if (c1 == '/') {
        ++in;
        continue;
      }
    }
    out += *in++;
  }
  *normalized = prefix + out;
  return true;
}

// Where the library `path` names is stored in its zip, as bionic's
// open_library_in_zipfile finds it: the zip file before the first "!/", the
// entry after it, which must be stored (not compressed) at a page-aligned
// offset. False when it is not so (bionic then opens the path as a file).
struct ZipLibrary {
  std::string zip_path;
  std::string reported_path;  // realpath(zip) + "!/" + entry
  uint64_t offset = 0;
  uint64_t size = 0;
};

bool FindZipLibrary(const char* input_path, ZipLibrary* library) {
  std::string path;
  if (!NormalizePath(input_path, &path)) return false;
  const size_t separator = path.find(kZipFileSeparator);
  if (separator == std::string::npos) return false;
  if (path.size() >= kMaxZipLibraryPath) return false;
  const std::string zip_path = path.substr(0, separator);
  const std::string entry_name = path.substr(separator + 2);
  const int fd = open(zip_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ZipArchiveHandle handle = nullptr;
  if (OpenArchiveFd(fd, zip_path.c_str(), &handle, /*assume_ownership=*/false) != 0) {
    CloseArchive(handle);  // releases what a failed open allocated
    close(fd);
    return false;
  }
  ZipEntry64 entry;
  const bool usable = FindEntry(handle, entry_name, &entry) == 0 &&
                      entry.method == kCompressStored && entry.offset >= 0 &&
                      static_cast<uint64_t>(entry.offset) % kPageSize == 0;
  CloseArchive(handle);
  if (!usable) {
    close(fd);
    return false;
  }
  library->zip_path = zip_path;
  library->offset = static_cast<uint64_t>(entry.offset);
  library->size = entry.uncompressed_length;
  // bionic: realpath of the zip's descriptor, then the separator and entry.
  if (char* resolved = realpath(zip_path.c_str(), nullptr)) {
    library->reported_path = std::string(resolved) + path.substr(separator);
    free(resolved);
  } else {
    library->reported_path = path;
  }
  close(fd);
  return true;
}

}  // namespace

bool IsZipLibraryPath(const char* path) {
  return path != nullptr && std::strstr(path, kZipFileSeparator) != nullptr;
}

bool LoadZipLibrary(const char* path, const gesher::elf::LoadOptions& options,
                    gesher::elf::Library** library, std::string* error) {
  *library = nullptr;
  if (!IsZipLibraryPath(path)) return false;
  ZipLibrary found;
  if (FindZipLibrary(path, &found)) {
    // The library's DT_NEEDED are looked up along `options.search_paths`,
    // never in the zip (whose "directory" is no directory).
    *library = gesher::elf::LoadFileRange(found.reported_path.c_str(), found.zip_path.c_str(),
                                          found.offset, found.size, error, options);
    return true;
  }
  // bionic then opens the path itself: a file whose directory's name ends
  // in '!' is an ordinary library.
  struct stat st {};
  if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) return false;
  // What bionic's dlerror() says for every such failure (a missing zip or
  // entry, a compressed or misaligned entry, a path too long).
  *error = std::string("library \"") + path + "\" not found";
  return true;
}

}  // namespace gesher::bionic
