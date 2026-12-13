// Characterize raw Winsock; this probe does not link the POSIX shim.
// A completed observation is success even if a duplicate does not abort its
// peer. The output explicitly records capability support rather than assuming it.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <windows.h>
#include <afunix.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace {
struct Pair {
  SOCKET listener = INVALID_SOCKET, source = INVALID_SOCKET, accepted = INVALID_SOCKET;
  SOCKET duplicate = INVALID_SOCKET, survivor = INVALID_SOCKET;
  char name[108]{}, client_name[108]{}, moved_name[108]{}, listener_moved[108]{};
  ~Pair() {
    for (SOCKET value : {duplicate, survivor, source, accepted, listener})
      if (value != INVALID_SOCKET) closesocket(value);
    if (name[0]) DeleteFileA(name);
    if (client_name[0]) DeleteFileA(client_name);
    if (moved_name[0]) DeleteFileA(moved_name);
    if (listener_moved[0]) DeleteFileA(listener_moved);
  }
};
bool Nonblocking(SOCKET value) {
  u_long one = 1;
  return ioctlsocket(value, FIONBIO, &one) == 0;
}
SOCKET Duplicate(SOCKET source) {
  HANDLE copy = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(source), GetCurrentProcess(),
                       &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return INVALID_SOCKET;
  return reinterpret_cast<SOCKET>(copy);
}
bool WaitWritable(SOCKET value) {
  const ULONGLONG end = GetTickCount64() + 2000;
  while (GetTickCount64() < end) {
    WSAPOLLFD p{value, POLLWRNORM, 0};
    if (WSAPoll(&p, 1, 10) < 0) return false;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
    if (p.revents & POLLWRNORM) return true;
  }
  return false;
}
bool Open(Pair* pair, unsigned index, bool broker_context = false) {
  std::snprintf(pair->name, sizeof(pair->name), "a%lu-%u", GetCurrentProcessId(), index);
  std::snprintf(pair->client_name, sizeof(pair->client_name), "./c%lu-%u", GetCurrentProcessId(), index);
  pair->listener = socket(AF_UNIX, SOCK_STREAM, 0);
  pair->source = socket(AF_UNIX, SOCK_STREAM, 0);
  if (pair->listener == INVALID_SOCKET || pair->source == INVALID_SOCKET ||
      !Nonblocking(pair->listener) || !Nonblocking(pair->source)) return false;
  if (broker_context) {
    pair->duplicate = Duplicate(pair->source);
    pair->survivor = Duplicate(pair->source);
    if (pair->duplicate == INVALID_SOCKET || pair->survivor == INVALID_SOCKET) return false;
  }
  const SOCKET owner = broker_context ? pair->duplicate : pair->source;
  SOCKADDR_UN address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, pair->name, std::strlen(pair->name) + 1);
  const int length = static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(pair->name) + 1);
  if (bind(pair->listener, reinterpret_cast<const sockaddr*>(&address), length) != 0 ||
      listen(pair->listener, 8) != 0) return false;
  SOCKADDR_UN client{};
  client.sun_family = AF_UNIX;
  std::memcpy(client.sun_path, pair->client_name, std::strlen(pair->client_name) + 1);
  const int client_length = static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(pair->client_name) + 1);
  if (bind(owner, reinterpret_cast<const sockaddr*>(&client), client_length) != 0) return false;
  const DWORD full = GetFullPathNameA(pair->name, sizeof(address.sun_path), address.sun_path, nullptr);
  if (!full || full >= sizeof(address.sun_path)) return false;
  const int connected = connect(owner, reinterpret_cast<const sockaddr*>(&address),
                                static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + full + 1));
  if (connected != 0 && WSAGetLastError() != WSAEWOULDBLOCK && WSAGetLastError() != WSAEINPROGRESS)
    return false;
  if (!WaitWritable(owner)) return false;
  if (!broker_context) {
    pair->duplicate = Duplicate(pair->source);
    pair->survivor = Duplicate(pair->source);
  }
  if (pair->duplicate == INVALID_SOCKET || pair->survivor == INVALID_SOCKET) return false;
  int type = 0, bytes = sizeof(type);
  return getsockopt(pair->duplicate, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &bytes) == 0 &&
         type == SOCK_STREAM;
}
int Accept(Pair* pair) {
  const ULONGLONG end = GetTickCount64() + 1000;
  while (GetTickCount64() < end) {
    pair->accepted = accept(pair->listener, nullptr, nullptr);
    if (pair->accepted != INVALID_SOCKET) return Nonblocking(pair->accepted) ? 0 : WSAGetLastError();
    const int error = WSAGetLastError();
    if (error != WSAEWOULDBLOCK) return error;
    Sleep(1);
  }
  return WSAETIMEDOUT;
}
bool Name(SOCKET value, bool peer, char* name) {
  SOCKADDR_UN address{};
  int length = sizeof(address);
  if ((peer ? getpeername : getsockname)(value, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
      address.sun_family != AF_UNIX) return false;
  std::memcpy(name, address.sun_path, sizeof(address.sun_path));
  name[sizeof(address.sun_path) - 1] = 0;
  return true;
}
bool BindName(SOCKET value, const char* name) {
  SOCKADDR_UN address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, name, std::strlen(name) + 1);
  return bind(value, reinterpret_cast<const sockaddr*>(&address),
              static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(name) + 1)) == 0;
}
bool NameGenerations() {
  Pair pair;
  std::snprintf(pair.name, sizeof(pair.name), "./l%lu", GetCurrentProcessId());
  std::snprintf(pair.client_name, sizeof(pair.client_name), "./c%lu", GetCurrentProcessId());
  std::snprintf(pair.moved_name, sizeof(pair.moved_name), "m%lu", GetCurrentProcessId());
  std::snprintf(pair.listener_moved, sizeof(pair.listener_moved), "r%lu", GetCurrentProcessId());
  pair.listener = socket(AF_UNIX, SOCK_STREAM, 0);
  pair.source = socket(AF_UNIX, SOCK_STREAM, 0);
  pair.survivor = socket(AF_UNIX, SOCK_STREAM, 0);
  if (pair.listener == INVALID_SOCKET || pair.source == INVALID_SOCKET || pair.survivor == INVALID_SOCKET ||
      !Nonblocking(pair.listener) || !Nonblocking(pair.source) || !Nonblocking(pair.survivor) ||
      !BindName(pair.listener, pair.name) || listen(pair.listener, 8) != 0 ||
      !MoveFileA(pair.name, pair.listener_moved) ||
      !BindName(pair.source, pair.client_name) || !MoveFileA(pair.client_name, pair.moved_name) ||
      !BindName(pair.survivor, pair.client_name + 2)) {
    std::printf("native_names_setup=failed native_error=%d win32_error=%lu\n", WSAGetLastError(), GetLastError());
    return false;
  }
  SOCKADDR_UN target{};
  target.sun_family = AF_UNIX;
  const DWORD full = GetFullPathNameA(pair.listener_moved, sizeof(target.sun_path), target.sun_path, nullptr);
  if (!full || full >= sizeof(target.sun_path)) return false;
  for (SOCKET value : {pair.source, pair.survivor}) {
    if (value == pair.survivor)
      std::memcpy(target.sun_path, pair.listener_moved, std::strlen(pair.listener_moved) + 1);
    const int result = connect(value, reinterpret_cast<const sockaddr*>(&target),
                               static_cast<int>(offsetof(SOCKADDR_UN, sun_path) + std::strlen(target.sun_path) + 1));
    const int error = result == 0 ? 0 : WSAGetLastError();
    if ((result != 0 && error != WSAEWOULDBLOCK && error != WSAEINPROGRESS) || !WaitWritable(value)) {
      std::printf("native_names_connect=failed native_error=%d\n", error);
      return false;
    }
  }
  if (send(pair.source, "A", 1, 0) != 1 || send(pair.survivor, "B", 1, 0) != 1) return false;
  if (Accept(&pair) != 0) return false;
  pair.duplicate = pair.accepted;
  pair.accepted = INVALID_SOCKET;
  if (Accept(&pair) != 0) return false;
  unsigned seen = 0;
  bool originals_preserved = true;
  for (SOCKET value : {pair.duplicate, pair.accepted}) {
    char tag = 0;
    int result = 0;
    const ULONGLONG end = GetTickCount64() + 1000;
    do {
      result = recv(value, &tag, 1, 0);
      if (result != SOCKET_ERROR || WSAGetLastError() != WSAEWOULDBLOCK) break;
      Sleep(1);
    } while (GetTickCount64() < end);
    if (result != 1 || (tag != 'A' && tag != 'B')) return false;
    const unsigned bit = tag == 'A' ? 1 : 2;
    if (seen & bit) return false;
    seen |= bit;
    const SOCKET client = tag == 'A' ? pair.source : pair.survivor;
    const char* original = tag == 'A' ? pair.client_name : pair.client_name + 2;
    char client_local[108]{}, client_peer[108]{}, server_local[108]{}, server_peer[108]{};
    if (!Name(client, false, client_local) || !Name(client, true, client_peer) ||
        !Name(value, false, server_local) || !Name(value, true, server_peer)) return false;
    const bool local_preserved = std::strcmp(client_local, original) == 0;
    const bool peer_preserved = std::strcmp(server_peer, original) == 0;
    const bool listener_preserved = std::strcmp(server_local, pair.name) == 0;
    const bool target_preserved = std::strcmp(client_peer, pair.name) == 0;
    originals_preserved &= local_preserved && peer_preserved && listener_preserved && target_preserved;
    const bool relative_target = tag == 'B' && std::strcmp(client_peer, pair.listener_moved) == 0;
    std::printf("native_names_case=%c client_local=%s client_peer=%s accepted_local=%s accepted_peer=%s "
                "client_bind_spelling=%d accepted_peer_spelling=%d listener_bind_spelling=%d target_bind_spelling=%d\n",
                tag, client_local, client_peer, server_local, server_peer, int(local_preserved),
                int(peer_preserved), int(listener_preserved), int(target_preserved));
    std::printf("native_renamed_listener_case=%c original_bind=%s renamed_target=%s relative_connect=%d "
                "peer_preserves_relative_target=%d\n", tag, pair.name, pair.listener_moved,
                int(tag == 'B'), int(relative_target));
  }
  std::printf("native_relative_name_characterization_complete=1 both_generations_seen=%d all_original_names_preserved=%d\n",
              int(seen == 3), int(originals_preserved));
  return seen == 3;
}
int ReadByte(SOCKET value, char* byte, int* error) {
  const ULONGLONG end = GetTickCount64() + 1000;
  int result;
  do {
    result = recv(value, byte, 1, 0);
    *error = result == SOCKET_ERROR ? WSAGetLastError() : 0;
    if (*error != WSAEWOULDBLOCK) return result;
    Sleep(1);
  } while (GetTickCount64() < end);
  return result;
}
bool BrokerProviderContext() {
  Pair pair;
  if (!Open(&pair, 100, true) || Accept(&pair) != 0) return false;
  bool all_bytes = true;
  for (const auto& test : {std::pair{pair.source, 'O'}, std::pair{pair.survivor, 'S'}}) {
    const int sent = send(test.first, &test.second, 1, 0);
    const int send_error = sent == SOCKET_ERROR ? WSAGetLastError() : 0;
    int receive_error = 0, reply_error = 0;
    char received = 0, reply = 0;
    const int count = sent == 1 ? ReadByte(pair.accepted, &received, &receive_error) : -2;
    const int response = count == 1 ? send(pair.accepted, &received, 1, 0) : -2;
    const int echoed = response == 1 ? ReadByte(test.first, &reply, &reply_error) : -2;
    const bool bytes = sent == 1 && count == 1 && received == test.second && echoed == 1 && reply == test.second;
    all_bytes &= bytes;
    std::printf("native_broker_context_alias=%c send_result=%d send_error=%d received=%d receive_error=%d "
                "echoed=%d echo_error=%d actual_roundtrip=%d\n", test.second, sent, send_error,
                count, receive_error, echoed, reply_error, int(bytes));
    if (sent == SOCKET_ERROR && send_error != WSAEINVAL && send_error != WSAENOTCONN &&
        send_error != WSAEWOULDBLOCK) return false;
  }
  std::printf("native_broker_context_characterization_complete=1 original_and_alias_bytes=%d\n", int(all_bytes));
  return true;
}
bool Probe(unsigned index, bool before_accept, int payload, bool with_shutdown, bool* immediate) {
  Pair pair;
  if (!Open(&pair, index)) {
    std::printf("probe_setup=failed case=%u native_error=%d\n", index, WSAGetLastError());
    return false;
  }
  if (!before_accept && Accept(&pair) != 0) {
    std::printf("probe_accept=failed case=%u native_error=%d\n", index, WSAGetLastError());
    return false;
  }
  char nonce[32];
  std::memset(nonce, 0x6d, sizeof(nonce));
  const int sent = send(pair.source, nonce, payload, 0);
  if (sent != payload) {
    std::printf("probe_send=failed case=%u sent=%d native_error=%d\n", index, sent, WSAGetLastError());
    return false;
  }
  const linger abortive{1, 0};
  const int configured = setsockopt(pair.duplicate, SOL_SOCKET, SO_LINGER,
      reinterpret_cast<const char*>(&abortive), sizeof(abortive));
  const int option_error = configured == 0 ? 0 : WSAGetLastError();
  int shutdown_error = 0;
  if (with_shutdown && shutdown(pair.duplicate, SD_BOTH) != 0) shutdown_error = WSAGetLastError();
  if (closesocket(pair.duplicate) != 0) {
    std::printf("probe_close=failed case=%u native_error=%d\n", index, WSAGetLastError());
    return false;
  }
  pair.duplicate = INVALID_SOCKET;
  // Match the broker: clear abortive linger through an alias before the first
  // peer observation. Restoring the option must not undo the completed reset.
  const linger off{0, 0};
  const int restored = setsockopt(pair.source, SOL_SOCKET, SO_LINGER,
      reinterpret_cast<const char*>(&off), sizeof(off));
  const int restore_error = restored == 0 ? 0 : WSAGetLastError();
  int type = -1, length = sizeof(type);
  const bool original_handle_live = getsockopt(pair.source, SOL_SOCKET, SO_TYPE,
      reinterpret_cast<char*>(&type), &length) == 0 && length == sizeof(type) && type == SOCK_STREAM;
  type = -1;
  length = sizeof(type);
  const bool survivor_handle_live = getsockopt(pair.survivor, SOL_SOCKET, SO_TYPE,
      reinterpret_cast<char*>(&type), &length) == 0 && length == sizeof(type) && type == SOCK_STREAM;
  int accepted_error = 0;
  if (before_accept) accepted_error = Accept(&pair);
  int received = -2, receive_error = 0, first_received = -2, first_error = 0;
  if (accepted_error == 0) {
    const ULONGLONG end = GetTickCount64() + 1000;
    do {
      received = recv(pair.accepted, nonce, sizeof(nonce), MSG_PEEK);
      receive_error = received == SOCKET_ERROR ? WSAGetLastError() : 0;
      if (first_received == -2) { first_received = received; first_error = receive_error; }
      if (receive_error != WSAEWOULDBLOCK) break;
      Sleep(1);
    } while (GetTickCount64() < end);
  }
  *immediate = option_error == 0 && restore_error == 0 && original_handle_live && survivor_handle_live &&
      (accepted_error == WSAECONNRESET || accepted_error == WSAECONNABORTED ||
      receive_error == WSAECONNRESET || receive_error == WSAECONNABORTED);
  std::printf("case=%u abort_before_accept=%d queued_nonce_bytes=%d shutdown_both=%d "
              "linger_option_error=%d shutdown_error=%d linger_restore_error=%d original_handle_live=%d "
              "survivor_handle_live=%d accept_error=%d first_peek_result=%d first_peek_error=%d "
              "peek_result=%d peek_error=%d immediate_peer_reset=%d\n",
              index, int(before_accept), payload, int(with_shutdown), option_error, shutdown_error,
              restore_error, int(original_handle_live), int(survivor_handle_live), accepted_error,
              first_received, first_error, received, receive_error, int(*immediate));
  const bool accept_observed = accepted_error == 0 || accepted_error == WSAECONNRESET ||
                              accepted_error == WSAECONNABORTED || accepted_error == WSAETIMEDOUT;
  const bool receive_observed = accepted_error != 0 || received >= 0 || receive_error == WSAECONNRESET ||
                               receive_error == WSAECONNABORTED || receive_error == WSAEWOULDBLOCK;
  return original_handle_live && survivor_handle_live && accept_observed && receive_observed;
}
}

int main() {
  WSADATA startup{};
  const int status = WSAStartup(MAKEWORD(2, 2), &startup);
  if (status) { std::printf("probe_startup=failed native_error=%d\n", status); return 2; }
  const bool names_complete = NameGenerations();
  if (!names_complete) std::printf("native_names_characterization=failed\n");
  const bool contexts_complete = BrokerProviderContext();
  if (!contexts_complete) std::printf("native_broker_context_characterization=failed\n");
  bool all_immediate = true;
  unsigned index = 0, completed = 0;
  for (bool before_accept : {false, true}) for (int payload : {1, 32}) for (bool with_shutdown : {false, true}) {
    bool immediate = false;
    if (!Probe(++index, before_accept, payload, with_shutdown, &immediate)) continue;
    ++completed;
    if (!with_shutdown) all_immediate &= immediate;
  }
  std::printf("native_duplicate_abort_characterization_complete=%d cases_completed=%u "
              "all_one_alias_abort_cases_reset_peer=%d\n", int(completed == 8), completed,
              int(completed == 8 && all_immediate));
  WSACleanup();
  return completed == 8 && names_complete && contexts_complete ? 0 : 2;
}
