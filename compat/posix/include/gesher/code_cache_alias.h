// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// gesher-base: a whitespace-free name for a protected app's own code cache
// (docs/decisions/0098-art-symbol-layer.md, docs/posix.md).
//
// A protected app's data lives under "%ProgramData%\Gesher Protected Android",
// so every file in its code cache has a space in its Linux path. Native ART
// symbol resolvers read /proc/self/maps pathnames with sscanf's %s (ADR 0086)
// and cannot find the stand-in libart.so in code_cache/gesher-art under such
// a name. Inside that app's own processes, kPrefix names its code cache
// (Context.getCodeCacheDir()) and /proc/self/maps shows the files there under
// it. The name is a second spelling of the same path, resolved by the POSIX
// layer: it opens the same file, under the same token and access checks, and
// creates no file, directory, link or permission.
//
// Header-only and free of Windows calls: path.cc and procfs.cc use it through
// storage_policy.cc, which supplies the code cache's Linux path from the frozen
// launch identity, and tests/paths/code_cache_alias_test.cc runs it anywhere.
#ifndef GESHER_CODE_CACHE_ALIAS_H_
#define GESHER_CODE_CACHE_ALIAS_H_

#include <string>
#include <string_view>
#include <vector>

namespace gesher::code_cache_alias {

inline constexpr std::string_view kPrefix = "/mnt/gesher/code_cache";

// Whitespace that ends a sscanf("%s") token.
inline constexpr std::string_view kTokenWhitespace = " \t\r\n\v\f";

// Whether `path` is kPrefix itself or a name below it.
inline bool Named(std::string_view path) {
  return path.starts_with(kPrefix) && (path.size() == kPrefix.size() || path[kPrefix.size()] == '/');
}

// ASCII case-insensitive prefix test: Windows compares the names of the
// directories leading to the code cache without regard to case.
inline bool StartsWithFolded(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    char a = text[i], b = prefix[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

// A usable code cache: absolute, not the root, no trailing slash, and not
// itself under kPrefix (Resolve's result is mapped again).
inline bool UsableCodeCache(std::string_view code_cache) {
  return code_cache.size() > 1 && code_cache.front() == '/' && code_cache.back() != '/' &&
         !Named(code_cache);
}

// For MapPath: `path` (Named) as the same name under `code_cache`, the app's
// code cache as a Linux path. Empty and "." components are dropped; ".." is
// resolved and stops at the code cache, as it does at /sdcard. False, with
// `target` untouched, when `path` is not Named or `code_cache` is unusable.
inline bool Resolve(std::string_view path, std::string_view code_cache, std::string* target) {
  if (!Named(path) || !UsableCodeCache(code_cache)) return false;
  std::string_view rest = path.substr(kPrefix.size());
  std::vector<std::string_view> parts;
  while (!rest.empty()) {
    const size_t slash = rest.find('/');
    const std::string_view part = rest.substr(0, slash);
    rest.remove_prefix(slash == std::string_view::npos ? rest.size() : slash + 1);
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      if (!parts.empty()) parts.pop_back();
      continue;
    }
    parts.push_back(part);
  }
  std::string resolved(code_cache);
  for (const std::string_view part : parts) {
    resolved.push_back('/');
    resolved.append(part);
  }
  *target = std::move(resolved);
  return true;
}

// For /proc/self/maps: `guest`, a file's Linux path, as named under kPrefix
// when it lies below `code_cache` and the part below the code cache is a
// whitespace-free sequence of ordinary components. Resolve maps the result
// back to `guest` (up to the case of the code cache's own spelling). False,
// with `alias` untouched, otherwise: the caller keeps the long name.
inline bool Name(std::string_view guest, std::string_view code_cache, std::string* alias) {
  if (!UsableCodeCache(code_cache) || guest.size() <= code_cache.size() + 1 ||
      !StartsWithFolded(guest, code_cache) || guest[code_cache.size()] != '/') return false;
  const std::string_view rest = guest.substr(code_cache.size());
  if (rest.find_first_of(kTokenWhitespace) != std::string_view::npos ||
      rest.find('\0') != std::string_view::npos || rest.back() == '/') return false;
  for (size_t start = 1; start <= rest.size();) {
    size_t end = rest.find('/', start);
    if (end == std::string_view::npos) end = rest.size();
    const std::string_view part = rest.substr(start, end - start);
    if (part.empty() || part == "." || part == "..") return false;
    start = end + 1;
  }
  std::string named(kPrefix);
  named.append(rest);
  *alias = std::move(named);
  return true;
}

}  // namespace gesher::code_cache_alias

#endif  // GESHER_CODE_CACHE_ALIAS_H_
