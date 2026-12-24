// gesher-base: Linux's abstract AF_UNIX namespace (unix(7), "Abstract
// sockets") on Windows, whose AF_UNIX knows only pathnames.
//
// An abstract name lives in a scope: one application's processes. Each name
// is a hidden socket file in the scope's directory, named by a hash of the
// scope key and the name's bytes (embedded NULs included), so the file system
// gives it the cross-process reach and the Windows ACLs of that directory.
// A lock file held open without sharing by the binding process makes the
// name busy (EADDRINUSE) only while that process is alive: a crashed owner's
// leftovers are free for the next bind. Win32 only, no Linux headers, so a
// Windows host test can build it with MSVC.
#pragma once

#include <windows.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace gesher::abstract_unix {

// sun_path holds the leading NUL and at most this many name bytes.
inline constexpr size_t kMaxNameBytes = 107;

// Where one scope's names live, and what keeps them apart from another
// scope's names when two scopes share the directory.
struct Scope {
  std::wstring directory;
  std::string key;
};

// The socket file of one abstract name: the path Windows opens, and the
// same path as Winsock's AF_UNIX sun_path wants it (UTF-8, NUL excluded).
struct Target {
  std::wstring file;
  std::string address;
};

enum class Status {
  kOk,
  kInUse,       // a live socket holds the name: EADDRINUSE
  kNoListener,  // nobody has bound the name: ECONNREFUSED
  kTooLong,     // the hidden path does not fit sun_path: ENAMETOOLONG
  kFailed,      // a Windows call failed; see the returned error
};

// The scope of a process: its TEMP directory, which the protected runtime
// makes private to one application and shared by all its processes, and the
// application's identity, which separates applications that share TEMP
// (the developer device and standalone runs, under one Windows user).
Scope ScopeFor(std::wstring temporary_directory, std::string_view package,
               std::wstring_view data_root);

// The socket file of `name` in `scope`. The directory's 8.3 short form is
// used when the full path would not fit sun_path.
Status Locate(const Scope& scope, std::string_view name, Target* target, DWORD* error);

// The ownership of one bound name, held by the process that bound it.
// Destroying it in that process deletes the socket file, then frees the
// name; a copy that a fork carried into another process does nothing.
class Binding {
 public:
  // Takes the name for `target`, removing a dead owner's socket file.
  static Status Reserve(const Target& target, std::unique_ptr<Binding>* binding, DWORD* error);

  Binding(const Binding&) = delete;
  Binding& operator=(const Binding&) = delete;
  ~Binding();

  // The native bind succeeded: the socket file is this binding's to delete.
  void MarkBound() { bound_ = true; }

 private:
  Binding(std::wstring socket_file, HANDLE lock);

  std::wstring socket_file_;
  HANDLE lock_;
  DWORD owner_process_;
  bool bound_ = false;
};

// Whether a socket file exists for `target`. kOk does not promise a
// listener: a dead owner's file refuses the connection natively.
Status FindListener(const Target& target, DWORD* error);

// The sun_path bytes an application sees for `name`: a NUL, then the name.
std::string PublicName(std::string_view name);

}  // namespace gesher::abstract_unix
