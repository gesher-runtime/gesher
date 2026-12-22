// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// The protected authority's production admission of an application spawn's
// process name (compat/usb_storage/protected_process_name.h), as the session's
// Spawn applies it. Portable: no transport, process or Windows session; the
// spawn that follows admission is not run here.
#include "../../compat/usb_storage/protected_process_name.h"

#include <cstdio>
#include <initializer_list>
#include <string>

namespace process = gesher::usb_storage::app_process;

namespace {
int checks = 0, failures = 0;
void Check(bool condition, const char* description) {
  ++checks;
  if (!condition) {
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", description);
  }
}
}  // namespace

int main() {
  const std::wstring gms = L"com.google.android.gms";

  // The package's primary process and its private ":suffix" processes.
  Check(process::Admitted(gms, gms), "the primary process");
  Check(process::Admitted(gms, gms + L":ui"), "a private process (android:process=\":ui\")");
  Check(process::Admitted(gms, gms + L":persistent"), "another private process");
  Check(process::Admitted(L"com.android.chrome",
            L"com.android.chrome:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:0"),
        "a private process with an instance suffix");

  // Global process names (issue #915): microG declares DroidGuardService in
  // android:process="com.google.android.gms.unstable", which Android runs as is.
  Check(process::Admitted(gms, L"com.google.android.gms.unstable"), "microG's DroidGuard process");
  Check(process::Admitted(gms, L"com.google.process.gapps"), "a global name outside the package's prefix");
  Check(process::Admitted(L"com.example.app", L"Com.Example.Worker_2"), "letters, digits and '_' after a letter");
  Check(process::Admitted(L"com.example.app", L"a.b"), "two one-letter segments");

  // A name that only shares the package's prefix is neither private nor global.
  Check(!process::Admitted(gms, L"com.google.android.gmsx:ui"), "a longer package's private process");
  Check(!process::Admitted(gms, L"com.google.android.gms.unstable:x"), "a global name with a suffix");
  Check(!process::Admitted(gms, L":ui"), "an unresolved private name");

  for (const wchar_t* bad : {L"", L"unstable", L"system", L".a.b", L"a.b.", L"a..b", L"1a.b",
                             L"a.1b", L"_a.b", L"a._b", L"a-b.c", L"a.b c", L"a.b\\c", L"a.b/c",
                             L"C:\\a.b", L"a.b\"", L"a.b\t", L"\u05d0.b", L"a.b\u00e9"}) {
    Check(!process::Global(bad), "a name outside the admitted global process-name grammar");
    Check(!process::Admitted(L"com.example.app", bad), "is refused for a spawn");
  }
  const std::wstring nul(L"a.b\0c.d", 7);
  Check(!process::Admitted(L"com.example.app", nul), "an embedded NUL is refused");
  Check(!process::Admitted(L"", L"a.b"), "no package");

  std::wstring longest = L"a." + std::wstring(253, L'b');
  Check(process::Admitted(L"com.example.app", longest), "255 characters");
  longest += L"b";
  Check(!process::Admitted(L"com.example.app", longest), "256 characters");

  if (failures) {
    std::fprintf(stderr, "%d of %d protected process name checks failed\n", failures, checks);
    return 1;
  }
  std::printf("PASS: %d protected process name admission checks\n", checks);
  return 0;
}
