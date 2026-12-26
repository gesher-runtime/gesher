// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

// The listening side of an abstract AF_UNIX stream name in the protected
// broker (#733): the connections waiting for accept(2). The broker makes both
// ends of a connection when the client connects, as Linux does, so a client is
// connected (and may send) before the server accepts. Linux, which every
// Android app runs on (torvalds/linux 741be8d):
//
//   net/socket.c __sys_listen_socket:
//       if ((unsigned int)backlog > somaxconn) backlog = somaxconn;
//   net/unix/af_unix.c
//     unix_recvq_full:     skb_queue_len(&sk->sk_receive_queue) > sk->sk_max_ack_backlog
//     unix_stream_connect: other->sk_state != TCP_LISTEN -> -ECONNREFUSED;
//                          unix_recvq_full(other) -> -EAGAIN (or wait), and
//                          only then security_unix_stream_connect;
//                          init_peercred(newsk, &peercred)  (the connecting process)
//                          copy_peercred(sk, other)         (the listener's)
//     unix_listen:         update_peercred(sk, &peercred)   (on every listen)
//     unix_accept:         sk_state != TCP_LISTEN -> -EINVAL
//     unix_release_sock:   a listener's queued sockets are released as
//                          embryos; their peers get sk_err = ECONNRESET
//
// Portable on purpose: the broker and a host test include it unchanged, and
// it must build with cl /std:c++17 /W4 /WX. The broker serializes every call.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace gesher::local_listener {

// net.core.somaxconn's default (include/linux/socket.h SOMAXCONN).
inline constexpr int kMaxBacklog = 4096;

// SO_PEERCRED of a process, as the broker authenticated it.
struct Credentials {
  int32_t pid = 0;
  uint32_t uid = 0;
  uint32_t gid = 0;
};

// What each end of a new connection reports through SO_PEERCRED.
struct PeerCredentials {
  Credentials client_sees;  // the process that last called listen()
  Credentials server_sees;  // the connecting process
};

// `Pending` is the broker's server end of one queued connection.
template <typename Pending>
class Queue {
 public:
  // listen(2), by the process `caller`. Again on a listener: the new backlog,
  // and connections queued from now on see this caller's credentials. A
  // closed listener stays closed.
  void Listen(int backlog, Credentials caller) {
    if (closed_) return;
    backlog_ = CappedBacklog(backlog);
    listener_ = caller;
    listening_ = true;
  }

  bool Listening() const { return listening_; }
  int Backlog() const { return backlog_; }

  // connect(2)'s admission, in Linux's order: no listener (-ECONNREFUSED),
  // a full queue (-EAGAIN: the caller returns it or waits), then the connect
  // policy's result (`policy`, 0 or -EACCES). On success `pending` is queued
  // whole, so readiness never shows a connection that is not complete.
  int Admit(Pending pending, Credentials client, int policy, PeerCredentials* credentials) {
    if (!listening_) return -ECONNREFUSED;
    if (Full()) return -EAGAIN;
    if (policy != 0) return policy;
    pending_.push_back(std::move(pending));
    *credentials = {listener_, client};
    return 0;
  }

  // accept(2): the oldest queued connection, -EINVAL on a socket that does
  // not listen, or -EAGAIN when none is queued (the caller blocks or returns it).
  int Accept(Pending* accepted) {
    if (!listening_) return -EINVAL;
    if (pending_.empty()) return -EAGAIN;
    *accepted = std::move(pending_.front());
    pending_.pop_front();
    return 0;
  }

  // poll(2) POLLIN on the listener.
  size_t Ready() const { return pending_.size(); }

  // The listener's last reference closed. The queued connections, whose
  // clients the caller resets with ECONNRESET.
  std::vector<Pending> Close() {
    std::vector<Pending> reset;
    reset.reserve(pending_.size());
    for (auto& pending : pending_) reset.push_back(std::move(pending));
    pending_.clear();
    listening_ = false;
    closed_ = true;
    return reset;
  }

 private:
  static int CappedBacklog(int backlog) {
    return backlog < 0 || backlog > kMaxBacklog ? kMaxBacklog : backlog;
  }

  bool Full() const { return pending_.size() > static_cast<size_t>(backlog_); }

  std::deque<Pending> pending_;
  Credentials listener_;
  int backlog_ = 0;
  bool listening_ = false;
  bool closed_ = false;
};

}  // namespace gesher::local_listener
