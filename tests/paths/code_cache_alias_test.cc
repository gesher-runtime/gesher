// Production code-cache alias only (gesher/code_cache_alias.h); the protected
// app's real maps names and opens are checked by the installed lifecycle APK.
#include "../../compat/posix/include/gesher/code_cache_alias.h"
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
int checks;
void Check(bool value, const char* reason) {
  ++checks;
  if (!value) throw std::runtime_error(reason);
}
}  // namespace

int main() {
  namespace alias = gesher::code_cache_alias;
  try {
    const std::string cache =
        "/ProgramData/Gesher Protected Android/S-1-5-21-1-2-3-1001/desktop-0123abcd/data/com.example.app/code_cache";
    const std::string layer = cache + "/gesher-art/x86_64-0123456789abcdef/libart.so";
    std::string named, target;

    // The stand-in in a protected app's code cache: one sscanf token that
    // maps back to the very same Linux path.
    Check(alias::Name(layer, cache, &named), "stand-in in the code cache is named");
    Check(named == "/mnt/gesher/code_cache/gesher-art/x86_64-0123456789abcdef/libart.so",
          "name keeps the directories below the code cache and the basename");
    Check(named.find_first_of(alias::kTokenWhitespace) == std::string::npos, "name is one token");
    char token[512] = {};
    const std::string line = "7f0000000000-7f0000001000 r-xp 00000000 00:2a 42 " + named + "\n";
    Check(std::sscanf(line.c_str(), "%*s %*s %*s %*s %*s %511s", token) == 1 && named == token,
          "a %s resolver reads the whole pathname");
    Check(alias::Resolve(named, cache, &target) && target == layer, "name resolves to the same path");
    Check(alias::Resolve("/mnt/gesher/code_cache", cache, &target) && target == cache,
          "the prefix itself is the code cache");
    Check(alias::Resolve("/mnt/gesher/code_cache/", cache, &target) && target == cache,
          "a trailing slash names the code cache");
    Check(alias::Resolve("/mnt/gesher/code_cache//gesher-art/./x/../libart.so", cache, &target) &&
              target == cache + "/gesher-art/libart.so", "empty, . and .. components resolved");
    Check(alias::Resolve("/mnt/gesher/code_cache/../../../system/x", cache, &target) &&
              target == cache + "/system/x", ".. stops at the code cache");

    // Windows names differ only in case: the code cache's spelling may too.
    std::string upper = layer;
    for (size_t i = 0; i < cache.size(); ++i) {
      if (upper[i] >= 'a' && upper[i] <= 'z') upper[i] = static_cast<char>(upper[i] - 'a' + 'A');
    }
    Check(alias::Name(upper, cache, &named) && alias::Resolve(named, cache, &target) && target == layer,
          "the code cache's own spelling is matched without regard to case");

    // Other names keep their long form: `alias` stays untouched.
    for (const std::string& kept : {
             cache, cache + "/", cache + "/gesher-art/", cache + "/gesher art/libart.so",
             cache + "/gesher-art/lib\tart.so", cache + "/gesher-art//libart.so",
             cache + "/gesher-art/./libart.so", cache + "/gesher-art/../libart.so",
             cache + "x/libart.so", cache.substr(0, cache.size() - 1) + "/libart.so",
             std::string("/ProgramData/Gesher Protected Android/other/code_cache/gesher-art/libart.so"),
             std::string("/system/lib64/libart.so"), std::string(), std::string("relative/libart.so")}) {
      named = "unchanged";
      Check(!alias::Name(kept, cache, &named) && named == "unchanged", "other names are not aliased");
    }
    for (const std::string& unusable : {std::string(), std::string("/"), std::string("relative"),
                                        cache + "/", std::string("/mnt/gesher/code_cache"),
                                        std::string("/mnt/gesher/code_cache/x")}) {
      named = target = "unchanged";
      Check(!alias::Name(layer, unusable, &named) && named == "unchanged" &&
                !alias::Resolve("/mnt/gesher/code_cache/x", unusable, &target) && target == "unchanged",
            "an unusable code cache names and resolves nothing");
    }
    for (const char* other : {"/mnt/gesher/code_cachex", "/mnt/gesher/code", "/mnt/gesher/drop/x",
                              "/mnt/g/code_cache", "mnt/gesher/code_cache", "/mnt/gesher/Code_Cache"}) {
      target = "unchanged";
      Check(!alias::Named(other) && !alias::Resolve(other, cache, &target) && target == "unchanged",
            "names outside the prefix are not resolved");
    }
  } catch (const std::exception& failure) {
    std::fprintf(stderr, "FAIL code cache alias: %s\n", failure.what());
    return 1;
  }
  std::printf("code cache alias: %d checks passed\n", checks);
  return 0;
}
