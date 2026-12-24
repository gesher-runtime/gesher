// gesher-base: Linux's abstract AF_UNIX namespace (unix(7), "Abstract
// sockets") on Windows, whose AF_UNIX knows only pathnames, for processes
// that no broker serves (abstract_names.h Namespace::kStandalone). In a
// Gesher environment, either runtime, the broker holds the one namespace and
// none of this is used.
//
// An abstract name lives in a scope: the standalone processes that run on
// one data root, all of them unauthenticated, as the broker's
// unauthenticated callers are one class. Each name is a hidden socket file
// in the scope's directory, named by a hash of the scope key and the name's
// bytes (embedded NULs included), so the file system gives it the
// cross-process reach and the Windows ACLs of that directory.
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

// The scope of a standalone process: its TEMP directory, and the data root
// it runs on, which separates standalone runs on different data roots that
// share TEMP. No application identity: nothing authenticates one here.
Scope ScopeFor(std::wstring temporary_directory, std::wstring_view data_root);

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
