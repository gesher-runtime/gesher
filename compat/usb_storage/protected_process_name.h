// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The process names the protected authority admits for an application spawn.
// SystemServer resolves a component's android:process exactly as Android's
// package parser does (ComponentParseUtils.buildProcessName): a name that
// starts with ':' is private to the package ("<package>:<suffix>"), and any
// other name is a global process name with package-name syntax and at least
// one '.' separator (for example microG's DroidGuardService in
// "com.google.android.gms.unstable"). The authority uses the name only to tell
// the package's own primary process ("<package>") from its other processes;
// every spawn still runs under the verified package's own identity, profile and
// isolation mode, whatever its process is called. An <application
// android:process> name is not treated as the primary process, so such an app's
// launch-scoped ready event and selected-device grant are not given to it.
// Portable: the session applies this check; host tests run it as is.

#include <string_view>

namespace gesher::usb_storage::app_process {

// A stricter subset of Android's global process-name grammar
// (FrameworkParsingPackageUtils.validateName with a required separator),
// bounded like a package name: dot-separated non-empty segments, each a letter
// followed by letters, digits or '_'. "system" is not admitted.
inline bool Global(std::wstring_view name) {
  if (name.empty() || name.size() > 255) return false;
  bool segment_start = true, separated = false;
  for (const wchar_t c : name) {
    if (c == L'.') {
      if (segment_start) return false;
      segment_start = separated = true;
      continue;
    }
    const bool letter = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
    if (!letter && (segment_start || (c != L'_' && (c < L'0' || c > L'9')))) return false;
    segment_start = false;
  }
  return separated && !segment_start;
}

// A process of `package`: its primary process, one of its private
// "<package>:<suffix>" processes, or a global process name it declared.
inline bool Admitted(std::wstring_view package, std::wstring_view process) {
  if (package.empty() || process.empty()) return false;
  if (process == package) return true;
  if (process.size() > package.size() && process.starts_with(package) &&
      process[package.size()] == L':') return true;
  return Global(process);
}

}  // namespace gesher::usb_storage::app_process
