// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// The listening side of an abstract AF_UNIX stream name in the protected
// broker (#733, PR #862, step (b)): the queue of connections waiting for
// accept(2), checked against Linux, which every Android app runs on
// (net/unix/af_unix.c and net/socket.c at torvalds/linux 741be8d):
//
//   __sys_listen_socket:   if ((unsigned int)backlog > somaxconn) backlog = somaxconn;
//   unix_recvq_full:       skb_queue_len(&sk->sk_receive_queue) > sk->sk_max_ack_backlog
//   unix_stream_connect:   other->sk_state != TCP_LISTEN -> -ECONNREFUSED;
//                          unix_recvq_full(other) -> -EAGAIN (or wait);
//                          then security_unix_stream_connect (SELinux: -EACCES);
//                          init_peercred(newsk, &peercred)  (the connecting process)
//                          copy_peercred(sk, other)         (the listener's, from listen)
//   unix_listen:           update_peercred(sk, &peercred)   (again on every listen)
//   unix_accept:           sk_state != TCP_LISTEN -> -EINVAL; the queue in order
//   unix_release_sock:     a listener's queued sockets are released as embryos,
//                          and their peers get sk_err = ECONNRESET
//
// Portable: no Windows headers. Built on Linux by tools/test_local_listener.py
// and on Windows by ci.yml windows-host-contracts (cl /std:c++17 /W4 /WX).

#include "../../compat/binder/local_listener.h"

#include <cerrno>
#include <cstdio>
#include <string>
#include <vector>

namespace {

namespace listener = gesher::local_listener;
using listener::Credentials;
using listener::PeerCredentials;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const std::string& what) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL  %s\n", what.c_str());
  }
}

bool Same(const Credentials& a, const Credentials& b) {
  return a.pid == b.pid && a.uid == b.uid && a.gid == b.gid;
}

constexpr Credentials kServer{1200, 10057, 10057};
constexpr Credentials kServerAgain{1300, 10057, 10057};
constexpr Credentials kClient{2400, 10061, 10061};
constexpr int kAllowed = 0;

// A pending connection: the server end the broker made for one connect.
using Queue = listener::Queue<int>;

int Admit(Queue& queue, int pending, int policy = kAllowed, PeerCredentials* seen = nullptr) {
  PeerCredentials ignored;
  return queue.Admit(pending, kClient, policy, seen ? seen : &ignored);
}

void NotListening() {
  Queue queue;
  Check(!queue.Listening(), "a bound socket does not listen yet");
  Check(Admit(queue, 1) == -ECONNREFUSED, "connect before listen: ECONNREFUSED");
  int accepted = 0;
  Check(queue.Accept(&accepted) == -EINVAL, "accept before listen: EINVAL");
  Check(queue.Ready() == 0, "nothing is ready before listen");
}

void Backlog() {
  Queue queue;
  queue.Listen(2, kServer);
  Check(queue.Listening(), "listen marks the socket listening");
  Check(queue.Backlog() == 2, "the backlog is the one asked for");
  // unix_recvq_full is "more than the backlog": backlog 2 holds three.
  Check(Admit(queue, 1) == 0 && Admit(queue, 2) == 0 && Admit(queue, 3) == 0,
        "backlog 2 holds three connections (queue length > backlog is full)");
  Check(Admit(queue, 4) == -EAGAIN, "a fourth connect: EAGAIN");
  Check(queue.Ready() == 3, "readiness counts every queued connection");
  int accepted = 0;
  Check(queue.Accept(&accepted) == 0 && accepted == 1, "accept takes the oldest connection first");
  Check(Admit(queue, 4) == 0, "an accept makes room for one more");
  Check(queue.Accept(&accepted) == 0 && accepted == 2, "then the next, in order");
  Check(queue.Accept(&accepted) == 0 && accepted == 3, "and the next");
  Check(queue.Accept(&accepted) == 0 && accepted == 4, "and the one admitted after the first accept");
  Check(queue.Accept(&accepted) == -EAGAIN, "an empty queue: EAGAIN (the caller blocks or returns it)");
  Check(queue.Ready() == 0, "an empty queue is not ready");

  Queue zero;
  zero.Listen(0, kServer);
  Check(Admit(zero, 1) == 0 && Admit(zero, 2) == -EAGAIN, "backlog 0 holds one connection");

  Queue negative;
  negative.Listen(-1, kServer);
  Check(negative.Backlog() == listener::kMaxBacklog,
        "a negative backlog is somaxconn ((unsigned int)backlog > somaxconn)");
  Queue large;
  large.Listen(1 << 20, kServer);
  Check(large.Backlog() == listener::kMaxBacklog, "a larger backlog is capped at somaxconn");

  Queue again;
  again.Listen(0, kServer);
  Check(Admit(again, 1) == 0 && Admit(again, 2) == -EAGAIN, "listen(0) is full at one");
  again.Listen(3, kServerAgain);
  Check(again.Backlog() == 3 && Admit(again, 2) == 0, "listen again on a listener raises its backlog");
  Check(again.Ready() == 2, "and keeps the connections already queued");
}

void Order() {
  // Linux checks the state, then a full queue, then SELinux. A denied caller
  // is refused while the queue has room, and waits (EAGAIN) while it is full.
  Queue queue;
  queue.Listen(0, kServer);
  Check(Admit(queue, 1, -EACCES) == -EACCES, "a denied connect: the policy's EACCES");
  Check(queue.Ready() == 0, "a denied connect queues nothing");
  Check(Admit(queue, 2) == 0, "an allowed connect is queued");
  Check(Admit(queue, 3, -EACCES) == -EAGAIN, "a full queue answers before the policy (EAGAIN)");
  Queue closed;
  Check(Admit(closed, 1, -EACCES) == -ECONNREFUSED, "no listener answers before the policy (ECONNREFUSED)");
}

void PeerCredentialsOfBothEnds() {
  Queue queue;
  queue.Listen(4, kServer);
  PeerCredentials seen;
  Check(Admit(queue, 1, kAllowed, &seen) == 0, "a connection is queued");
  Check(Same(seen.client_sees, kServer), "the client's SO_PEERCRED is the listener's (copy_peercred)");
  Check(Same(seen.server_sees, kClient), "the accepted end's SO_PEERCRED is the connecting process (init_peercred)");
  queue.Listen(4, kServerAgain);
  Check(Admit(queue, 2, kAllowed, &seen) == 0 && Same(seen.client_sees, kServerAgain),
        "listen again records the process that called it (update_peercred)");
  PeerCredentials untouched{kClient, kServer};
  Check(Admit(queue, 3, -EACCES, &untouched) == -EACCES &&
        Same(untouched.client_sees, kClient) && Same(untouched.server_sees, kServer),
        "a refused connect reports no credentials");
}

void Close() {
  Queue queue;
  queue.Listen(4, kServer);
  Admit(queue, 7);
  Admit(queue, 8);
  const std::vector<int> reset = queue.Close();
  Check(reset.size() == 2 && reset[0] == 7 && reset[1] == 8,
        "closing the listener returns every queued connection to reset (ECONNRESET for its client)");
  Check(!queue.Listening() && queue.Ready() == 0, "a closed listener is not listening and not ready");
  Check(Admit(queue, 9) == -ECONNREFUSED, "connect after close: ECONNREFUSED");
  queue.Listen(4, kServer);
  Check(!queue.Listening() && Admit(queue, 9) == -ECONNREFUSED, "a closed listener cannot listen again");
  Check(queue.Close().empty(), "closing twice resets nothing more");
}

}  // namespace

int main() {
  NotListening();
  Backlog();
  Order();
  PeerCredentialsOfBothEnds();
  Close();
  std::printf("local listener: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
