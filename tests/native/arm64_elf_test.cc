// Loads an arm64-v8a Android .so with gesher's ELF loader and the arm64
// translator (gesher_arm64.dll) and exercises it (Phase 7, docs/arm64.md).
//
//   arm64_elf_test <library.so> [search-dir ...]
//
// The bionic shim (compat/bionic) is installed first, so the guest library may
// import libc, libm, libdl, liblog and pthread; its imports are bound to guest
// trampolines that call the host shim across the AAPCS64 <-> System V boundary.
// Guest exports are entered through host_entry() stubs.
//
// A library that exports gesher_selftest() runs its own checks and must return
// 0 failures (tests/native/libc_test.c). Otherwise it is the step-1 trivial one
// (tests/native/trivial.c): gesher_answer() == 42, gesher_add(40,2) == 42, and
// the constructor ran (gesher_ctor_ran()).
//
// Prints "arm64_elf_test all passed" and exits 0 on success.

#include <gesher/arm64_runtime.h>
#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "arm64_perf_kernel.h"

namespace elf = gesher::elf;
namespace arm64 = gesher::arm64;

static int failures = 0;
static void Check(const char* what, bool ok, const char* detail = "") {
  std::printf("%-52s %s%s%s\n", what, ok ? "ok" : "FAIL", *detail ? "  " : "", detail);
  if (!ok) ++failures;
}

// A guest export, entered through a host_entry System V stub.
template <typename Fn>
static Fn Entry(elf::Library* lib, const char* name) {
  void* guest = elf::Lookup(lib, name);
  if (guest == nullptr) return nullptr;
  return reinterpret_cast<Fn>(arm64::HostEntry(guest));
}

// Host functions bound after the guest re-protected a trampoline page.
#if defined(__x86_64__)
#define HOST_SYSV __attribute__((sysv_abi))
#else
#define HOST_SYSV
#endif
HOST_SYSV static uint64_t HostSeven() { return 7; }
HOST_SYSV static uint64_t HostNine() { return 9; }
// Host functions whose trampolines the guest hooks in place.
HOST_SYSV static uint64_t HostOne() { return 1; }
HOST_SYSV static uint64_t HostTwo() { return 2; }
// A host function outside the shim's core table (registered after it, as
// the GL and NDK libraries are), which arm64 dlsym gives as the host pointer
// itself: the selftest's test_host_pointer calls it directly.
HOST_SYSV static size_t HostStrlen(const char* s) { return std::strlen(s); }

// The translator's own allocations (#1007), for the selftest's check of
// /proc/self/maps and mincore/msync/madvise (tests/native/arm64_abi_test.c),
// through gesher_arm64.dll's gesher_arm64_private_allocation. nullptr when no
// translator DLL is loaded (the native arm64 bridge has none).
using PrivateAllocationFn = int (*)(const void*);
static PrivateAllocationFn TranslatorPrivateQuery() {
  HMODULE dll = GetModuleHandleA("gesher_arm64.dll");
  return dll != nullptr ? reinterpret_cast<PrivateAllocationFn>(reinterpret_cast<void*>(
                              GetProcAddress(dll, "gesher_arm64_private_allocation")))
                        : nullptr;
}
// How many of the allocations that [start, end) meets are the translator's
// own; -1 without the query.
HOST_SYSV static int64_t HostTranslatorPrivate(uint64_t start, uint64_t end) {
  PrivateAllocationFn query = TranslatorPrivateQuery();
  if (query == nullptr) return -1;
  int64_t count = 0;
  const void* last = nullptr;
  MEMORY_BASIC_INFORMATION info;
  for (uint64_t at = start; at < end;) {
    if (VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != sizeof(info)) break;
    if (info.State != MEM_FREE && info.AllocationBase != last) {
      last = info.AllocationBase;
      if (query(info.AllocationBase) != 0) ++count;
    }
    const uint64_t next = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
    if (next <= at) break;
    at = next;
  }
  return count;
}
// A host-only page of Gesher's own (as the JNI bridge's stub pages): `op` 1
// allocates one and hides it from the guest (returns its address), 0 shows
// the page at `address` again, 2 frees it.
extern "C" void gesher_procfs_hide_allocation(const void* allocation_base, int hide);
HOST_SYSV static uint64_t HostHiddenPage(uint64_t address, int op) {
  void* page = reinterpret_cast<void*>(address);
  switch (op) {
    case 1:
      page = VirtualAlloc(nullptr, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
      if (page != nullptr) gesher_procfs_hide_allocation(page, 1);
      return reinterpret_cast<uint64_t>(page);
    case 0:
      gesher_procfs_hide_allocation(page, 0);
      return 1;
    default:
      return page != nullptr && VirtualFree(page, 0, MEM_RELEASE) ? 1 : 0;
  }
}
// How many of the process's allocations are the translator's own (-1 without
// the query), with the base and the size (reserved included) of the largest.
HOST_SYSV static int64_t HostTranslatorPrivateSample(uint64_t* base, uint64_t* size) {
  PrivateAllocationFn query = TranslatorPrivateQuery();
  *base = 0;
  *size = 0;
  if (query == nullptr) return -1;
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  int64_t count = 0;
  const void* current = nullptr;
  uint64_t current_size = 0;
  auto finish = [&] {
    if (current != nullptr && current_size > *size) {
      *base = reinterpret_cast<uint64_t>(current);
      *size = current_size;
    }
    current = nullptr;
    current_size = 0;
  };
  MEMORY_BASIC_INFORMATION info;
  auto* at = static_cast<char*>(si.lpMinimumApplicationAddress);
  while (at < si.lpMaximumApplicationAddress &&
         VirtualQuery(at, &info, sizeof(info)) == sizeof(info)) {
    at = static_cast<char*>(info.BaseAddress) + info.RegionSize;
    if (info.State == MEM_FREE) continue;
    if (info.AllocationBase == current) {
      current_size += info.RegionSize;
      continue;
    }
    finish();
    if (query(info.AllocationBase) != 0) {
      ++count;
      current = info.AllocationBase;
      current_size = info.RegionSize;
    }
  }
  finish();
  return count;
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <library.so> [search-dir ...]\n", argv[0]);
    return 2;
  }

  gesher::bionic::InstallBionicShim();
  gesher::bionic::AddBionicSymbol("gesher_test_host_strlen", reinterpret_cast<void*>(&HostStrlen));
  gesher::bionic::AddBionicSymbol("gesher_test_translator_private",
                                  reinterpret_cast<void*>(&HostTranslatorPrivate));
  gesher::bionic::AddBionicSymbol("gesher_test_translator_private_sample",
                                  reinterpret_cast<void*>(&HostTranslatorPrivateSample));
  gesher::bionic::AddBionicSymbol("gesher_test_hidden_page", reinterpret_cast<void*>(&HostHiddenPage));
  Check("arm64 translator available", arm64::EnsureLoaded());
#if defined(__x86_64__)
  // Host (x86_64) code in the same process keeps the host CPU in getauxval
  // once the translator runs: only arm64 code's getauxval and /proc/self/auxv
  // describe the translated CPU (compat/posix/src/procfs.cc).
  using HostGetauxvalFn = uint64_t(__attribute__((sysv_abi))*)(uint64_t);
  auto host_getauxval =
      reinterpret_cast<HostGetauxvalFn>(gesher::bionic::LookupBionicSymbol("getauxval"));
  const char* host_platform =
      host_getauxval != nullptr ? reinterpret_cast<const char*>(host_getauxval(15)) : nullptr;
  Check("x86_64 getauxval(AT_PLATFORM) stays x86_64",
        host_platform != nullptr && std::strcmp(host_platform, "x86_64") == 0);
  Check("x86_64 getauxval(AT_HWCAP) is not the arm64 one",
        host_getauxval != nullptr && host_getauxval(16) != arm64::kGuestHwcap);
  Check("x86_64 getauxval(AT_SYSINFO_EHDR) is not the arm64 vDSO",
        host_getauxval != nullptr && host_getauxval(33) == 0);
#endif

  elf::LoadOptions options;
  for (int i = 2; i < argc; ++i) options.search_paths.emplace_back(argv[i]);

  std::string error;
  elf::Library* lib = elf::Load(argv[1], &error, options);
  Check("guest library loaded", lib != nullptr, error.c_str());
  if (lib == nullptr) {
    std::printf("\n%d check(s) failed\n", failures);
    return 1;
  }

#if defined(__x86_64__)
#define SYSV_FN __attribute__((sysv_abi))
#elif defined(__aarch64__)
#define SYSV_FN
#endif
  using IntFn = int(SYSV_FN*)();
  using AddFn = int(SYSV_FN*)(int, int);
  using SelftestFn = int(SYSV_FN*)(const char*);
  using PerfFn = uint64_t(SYSV_FN*)(uint32_t);
  using ReprotectFn = int(SYSV_FN*)(void*);
  using HookFn = int(SYSV_FN*)(void*);
  using ObserveFiniFn = void(SYSV_FN*)(int*);

  if (auto selftest = Entry<SelftestFn>(lib, "gesher_selftest")) {
    // The first search directory doubles as a scratch directory.
    int rc = selftest(argc > 2 ? argv[2] : ".");
    Check("gesher_selftest() == 0", rc == 0);
    if (auto reprotect = Entry<ReprotectFn>(lib, "gesher_reprotect")) {
      // The guest re-protects the page of a host function's trampoline
      // PROT_READ|PROT_EXEC; binding the next host function writes there.
      void* first = arm64::BindHostFunction(reinterpret_cast<void*>(&HostSeven));
      Check("guest re-protects a trampoline page", first != nullptr && reprotect(first) == 0);
      void* next = arm64::BindHostFunction(reinterpret_cast<void*>(&HostNine));
      Check("binding a host function after that",
            next != nullptr && arm64::Call(first, nullptr, 0) == 7 &&
                arm64::Call(next, nullptr, 0) == 9);
    }
    if (auto hook = Entry<HookFn>(lib, "gesher_hook_in_place")) {
      // Two trampolines in a row; the guest overwrites the first with a 24-byte
      // jump to a guest function, as an in-place hook of a libc function does.
      void* hooked = arm64::BindHostFunction(reinterpret_cast<void*>(&HostOne));
      void* after = arm64::BindHostFunction(reinterpret_cast<void*>(&HostTwo));
      Check("guest hooks a trampoline in place", hooked != nullptr && hook(hooked) == 0);
      Check("the next trampoline is intact", after != nullptr && arm64::Call(after, nullptr, 0) == 2);
      Check("the hooked trampoline runs the hook", arm64::Call(hooked, nullptr, 0) == 42);
    }
    if (auto perf = Entry<PerfFn>(lib, "gesher_perf_kernel")) {
      // The same kernel (arm64_perf_kernel.h) translated and native.
      constexpr uint32_t kRounds = 100;
      auto t0 = std::chrono::steady_clock::now();
      uint64_t g = perf(kRounds);
      auto t1 = std::chrono::steady_clock::now();
      uint64_t h = gesher_perf_kernel_impl(kRounds);
      auto t2 = std::chrono::steady_clock::now();
      double gms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      double hms = std::chrono::duration<double, std::milli>(t2 - t1).count();
      Check("perf kernel: translated result == native result", g == h);
      std::printf("INFO  arm64 perf: compiled C kernel (sieve, CRC-32, LCG; %u rounds): "
                  "translated %.1f ms, native %.1f ms, overhead x%.1f\n",
                  kRounds, gms, hms, hms > 0 ? gms / hms : 0.0);
    }
  } else {
    auto ctor = Entry<IntFn>(lib, "gesher_ctor_ran");
    auto answer = Entry<IntFn>(lib, "gesher_answer");
    auto add = Entry<AddFn>(lib, "gesher_add");
    Check("exports found", ctor && answer && add);
    if (ctor && answer && add) {
      Check("constructor ran", ctor() == 1);
      Check("gesher_answer() == 42", answer() == 42);
      Check("gesher_add(40, 2) == 42", add(40, 2) == 42);
    }
    auto observe_fini = Entry<ObserveFiniFn>(lib, "gesher_observe_fini");
    Check("translated finalizer observation export found", observe_fini != nullptr);
    if (observe_fini) {
      int fini_order = -1;
      observe_fini(&fini_order);
      Check("translated finalizers have not run before Close", fini_order == 0);
      elf::Close(lib);
      Check("translated finalizers run in reverse order", fini_order == 21);
      elf::Close(lib);
      Check("repeated Close does not repeat translated finalizers", fini_order == 21);
    }
  }

  std::printf("\n");
  if (failures == 0) {
    std::printf("arm64_elf_test all passed\n");
    return 0;
  }
  std::printf("%d check(s) failed\n", failures);
  return 1;
}
