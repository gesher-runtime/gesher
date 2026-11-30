/* epoll readiness contracts for pipes, stream sockets and nested epolls
 * (roadmap #56 N33): edge-triggered registrations (a partial read is no new
 * event, new data is), repeated waits, one file in several epolls,
 * EPOLLEXCLUSIVE wakeups, EPOLLONESHOT with EPOLL_CTL_MOD re-arming, nested
 * epolls, and registrations that outlive a closed descriptor number.
 *
 * Shared, unchanged, by the Linux reference (event_loop_reference.c), Gesher's
 * Windows POSIX layer (probes/posix/epoll_probe.cc) and both Android guest
 * fixtures (libc_test.c). The includer defines check(label, passed).
 * C and C++ alike. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static void readiness_check(const char* kind, const char* what, int passed) {
  char label[160];
  snprintf(label, sizeof(label), "epoll readiness, %s: %s", kind, what);
  check(label, passed);
}

static int readiness_ctl(int ep, int op, int fd, uint32_t events, uint64_t tag) {
  struct epoll_event event;
  memset(&event, 0, sizeof(event));
  event.events = events;
  event.data.u64 = tag;
  return epoll_ctl(ep, op, fd, &event);
}

/* The number of events, the first one's tag and events. */
static int readiness_wait(int ep, int timeout, uint64_t* tag, uint32_t* events) {
  struct epoll_event out[4];
  memset(out, 0, sizeof(out));
  int n = epoll_wait(ep, out, 4, timeout);
  if (n >= 1) {
    if (tag != NULL) *tag = out[0].data.u64;
    if (events != NULL) *events = out[0].events;
  }
  return n;
}

static int readiness_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static int readiness_put(int fd, size_t count) {
  char bytes[64];
  memset(bytes, 'r', sizeof(bytes));
  return count <= sizeof(bytes) && write(fd, bytes, count) == (ssize_t)count;
}

/* Reads a nonblocking file until EAGAIN; the number of bytes read. */
static size_t readiness_drain(int fd) {
  char bytes[4096];
  size_t total = 0;
  ssize_t n;
  while ((n = read(fd, bytes, sizeof(bytes))) > 0) total += (size_t)n;
  return total;
}

static void readiness_sleep_ms(int ms) {
  struct timespec delay;
  delay.tv_sec = ms / 1000;
  delay.tv_nsec = (long)(ms % 1000) * 1000000L;
  nanosleep(&delay, NULL);
}

static int readiness_pipe(int fds[2]) {
  return pipe(fds) == 0 && readiness_nonblocking(fds[0]) && readiness_nonblocking(fds[1]);
}

static int readiness_stream_pair(int fds[2]) {
  return socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0 && readiness_nonblocking(fds[0]) &&
         readiness_nonblocking(fds[1]);
}

/* EPOLLET: an event per arrival, none for data left by a partial read. */
static void readiness_partial_drain(const char* kind, int reader, int writer) {
  int ep = epoll_create1(0);
  uint64_t tag = 0;
  uint32_t events = 0;
  char byte = 0;
  readiness_check(kind, "register EPOLLIN | EPOLLET",
                  ep >= 0 && readiness_ctl(ep, EPOLL_CTL_ADD, reader, EPOLLIN | EPOLLET, 1) == 0);
  readiness_check(kind, "nothing before data", readiness_wait(ep, 0, NULL, NULL) == 0);
  readiness_check(kind, "four bytes are one event",
                  readiness_put(writer, 4) && readiness_wait(ep, 1000, &tag, &events) == 1 &&
                      tag == 1 && (events & EPOLLIN) != 0);
  readiness_check(kind, "a repeated wait reports nothing",
                  readiness_wait(ep, 0, NULL, NULL) == 0 && readiness_wait(ep, 50, NULL, NULL) == 0);
  readiness_check(kind, "a partial read", read(reader, &byte, 1) == 1);
  readiness_check(kind, "the bytes it left are no new event", readiness_wait(ep, 60, NULL, NULL) == 0);
  readiness_check(kind, "a write after it is a new event",
                  readiness_put(writer, 1) && readiness_wait(ep, 1000, &tag, &events) == 1 &&
                      (events & EPOLLIN) != 0);
  readiness_check(kind, "reported once", readiness_wait(ep, 30, NULL, NULL) == 0);
  errno = 0;
  readiness_check(kind, "a drain ends with EAGAIN", readiness_drain(reader) == 4 && errno == EAGAIN);
  readiness_check(kind, "an empty file reports nothing", readiness_wait(ep, 0, NULL, NULL) == 0);
  readiness_check(kind, "data after a drain is a new event",
                  readiness_put(writer, 2) && readiness_wait(ep, 1000, NULL, &events) == 1 &&
                      (events & EPOLLIN) != 0);
  readiness_check(kind, "drained again", readiness_drain(reader) == 2);
  if (ep >= 0) close(ep);
}

/* A stream socket registered for both directions, as event loops do: its
 * writability is reported once, then again only with a new event. */
static void readiness_socket_both_ways(void) {
  const char* kind = "stream socket EPOLLIN | EPOLLOUT | EPOLLET";
  int sv[2] = {-1, -1}, ep = epoll_create1(0);
  uint32_t events = 0;
  readiness_check(kind, "setup", ep >= 0 && readiness_stream_pair(sv) &&
                  readiness_ctl(ep, EPOLL_CTL_ADD, sv[0], EPOLLIN | EPOLLOUT | EPOLLET, 2) == 0);
  readiness_check(kind, "writable is one event",
                  readiness_wait(ep, 1000, NULL, &events) == 1 && (events & EPOLLOUT) != 0 &&
                      (events & EPOLLIN) == 0);
  readiness_check(kind, "and is not reported again", readiness_wait(ep, 50, NULL, NULL) == 0);
  readiness_check(kind, "the peer's data is a new event",
                  readiness_put(sv[1], 3) && readiness_wait(ep, 1000, NULL, &events) == 1 &&
                      (events & EPOLLIN) != 0);
  readiness_check(kind, "reported once", readiness_wait(ep, 50, NULL, NULL) == 0);
  readiness_check(kind, "drained", readiness_drain(sv[0]) == 3);
  if (ep >= 0) close(ep);
  if (sv[0] >= 0) close(sv[0]);
  if (sv[1] >= 0) close(sv[1]);
}

/* A pipe's writer: room after the pipe was full is a new event. */
static void readiness_pipe_writer(void) {
  const char* kind = "pipe writer EPOLLOUT | EPOLLET";
  int p[2] = {-1, -1}, ep = epoll_create1(0);
  uint32_t events = 0;
  readiness_check(kind, "setup", ep >= 0 && readiness_pipe(p) &&
                  readiness_ctl(ep, EPOLL_CTL_ADD, p[1], EPOLLOUT | EPOLLET, 3) == 0);
  readiness_check(kind, "writable is one event",
                  readiness_wait(ep, 1000, NULL, &events) == 1 && (events & EPOLLOUT) != 0);
  readiness_check(kind, "and is not reported again", readiness_wait(ep, 50, NULL, NULL) == 0);
  char chunk[4096];
  memset(chunk, 'w', sizeof(chunk));
  size_t written = 0;
  ssize_t n;
  errno = 0;
  while (written < ((size_t)16 << 20) && (n = write(p[1], chunk, sizeof(chunk))) > 0) written += (size_t)n;
  readiness_check(kind, "writes fill the pipe to EAGAIN", written > 0 && errno == EAGAIN);
  readiness_check(kind, "a full pipe reports nothing", readiness_wait(ep, 50, NULL, NULL) == 0);
  readiness_check(kind, "the reader drains it", readiness_drain(p[0]) == written);
  readiness_check(kind, "room after a full pipe is a new event",
                  readiness_wait(ep, 1000, NULL, &events) == 1 && (events & EPOLLOUT) != 0);
  readiness_check(kind, "reported once", readiness_wait(ep, 50, NULL, NULL) == 0);
  /* The last writer closing: the reader's hangup is one event. */
  int reader_ep = epoll_create1(0);
  readiness_check(kind, "reader registered EPOLLIN | EPOLLET",
                  reader_ep >= 0 && readiness_ctl(reader_ep, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLET, 4) == 0 &&
                      readiness_wait(reader_ep, 0, NULL, NULL) == 0);
  close(p[1]);
  p[1] = -1;
  readiness_check(kind, "the writer's close is one hangup event",
                  readiness_wait(reader_ep, 1000, NULL, &events) == 1 && (events & EPOLLHUP) != 0);
  readiness_check(kind, "the hangup is not reported again", readiness_wait(reader_ep, 50, NULL, NULL) == 0);
  if (reader_ep >= 0) close(reader_ep);
  if (ep >= 0) close(ep);
  if (p[0] >= 0) close(p[0]);
  if (p[1] >= 0) close(p[1]);
}

/* One pipe in an edge-triggered and a level-triggered epoll. */
static void readiness_two_epolls(void) {
  const char* kind = "one pipe in two epolls";
  int p[2] = {-1, -1}, edge = epoll_create1(0), level = epoll_create1(0);
  char byte = 0;
  readiness_check(kind, "setup", edge >= 0 && level >= 0 && readiness_pipe(p) &&
                  readiness_ctl(edge, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLET, 5) == 0 &&
                  readiness_ctl(level, EPOLL_CTL_ADD, p[0], EPOLLIN, 6) == 0);
  readiness_check(kind, "a write reaches both",
                  readiness_put(p[1], 3) && readiness_wait(edge, 1000, NULL, NULL) == 1 &&
                      readiness_wait(level, 1000, NULL, NULL) == 1);
  readiness_check(kind, "again: the level epoll only",
                  readiness_wait(edge, 30, NULL, NULL) == 0 && readiness_wait(level, 0, NULL, NULL) == 1);
  readiness_check(kind, "after a partial read: the level epoll only",
                  read(p[0], &byte, 1) == 1 && readiness_wait(edge, 30, NULL, NULL) == 0 &&
                      readiness_wait(level, 0, NULL, NULL) == 1);
  readiness_check(kind, "a new write: both again",
                  readiness_put(p[1], 1) && readiness_wait(edge, 1000, NULL, NULL) == 1 &&
                      readiness_wait(level, 0, NULL, NULL) == 1);
  readiness_check(kind, "drained: neither",
                  readiness_drain(p[0]) == 3 && readiness_wait(edge, 0, NULL, NULL) == 0 &&
                      readiness_wait(level, 0, NULL, NULL) == 0);
  if (edge >= 0) close(edge);
  if (level >= 0) close(level);
  if (p[0] >= 0) close(p[0]);
  if (p[1] >= 0) close(p[1]);
}

struct readiness_waiter {
  int ep;
  int result;
  int started;
};

static void* readiness_waiter_run(void* raw) {
  struct readiness_waiter* waiter = (struct readiness_waiter*)raw;
  struct epoll_event event;
  __atomic_store_n(&waiter->started, 1, __ATOMIC_RELEASE);
  waiter->result = epoll_wait(waiter->ep, &event, 1, 700);
  return NULL;
}

/* EPOLLEXCLUSIVE: one file in three epolls, each with a blocked waiter; an
 * event wakes one of them (Linux wakes one blocked exclusive waiter). */
static void readiness_exclusive(const char* kind, int reader, int writer) {
  enum { kWaiters = 3 };
  struct readiness_waiter waiters[kWaiters];
  int setup = 1;
  for (int i = 0; i < kWaiters; ++i) {
    waiters[i].ep = epoll_create1(0);
    setup = setup && waiters[i].ep >= 0 &&
            readiness_ctl(waiters[i].ep, EPOLL_CTL_ADD, reader, EPOLLIN | EPOLLEXCLUSIVE, 60 + (uint64_t)i) == 0;
  }
  readiness_check(kind, "EPOLLEXCLUSIVE in three epolls", setup);
  readiness_check(kind, "EPOLLEXCLUSIVE cannot be modified",
                  setup && readiness_ctl(waiters[0].ep, EPOLL_CTL_MOD, reader, EPOLLIN, 0) == -1 && errno == EINVAL);
  for (int round = 0; setup && round < 2; ++round) {
    pthread_t threads[kWaiters];
    int started = 1;
    for (int i = 0; i < kWaiters; ++i) {
      waiters[i].result = -2;
      waiters[i].started = 0;
      started = started && pthread_create(&threads[i], NULL, readiness_waiter_run, &waiters[i]) == 0;
    }
    if (!started) {
      readiness_check(kind, "waiter threads", 0);
      break;
    }
    for (int i = 0; i < kWaiters; ++i) {
      while (!__atomic_load_n(&waiters[i].started, __ATOMIC_ACQUIRE)) readiness_sleep_ms(1);
    }
    readiness_sleep_ms(150);  /* every waiter is blocked in epoll_wait */
    const int wrote = readiness_put(writer, 1);
    int woken = 0, failed = 0;
    for (int i = 0; i < kWaiters; ++i) {
      pthread_join(threads[i], NULL);
      woken += waiters[i].result == 1;
      failed += waiters[i].result < 0;
    }
    char what[96];
    snprintf(what, sizeof(what), "%s (woken %d, failed %d)",
             round == 0 ? "a write wakes one exclusive waiter" : "the next write wakes one exclusive waiter again",
             woken, failed);
    readiness_check(kind, what, wrote && woken == 1 && failed == 0);
    readiness_check(kind, "drained", readiness_drain(reader) == 1);
  }
  for (int i = 0; i < kWaiters; ++i) {
    if (waiters[i].ep >= 0) close(waiters[i].ep);
  }
}

/* EPOLLONESHOT: one event, then nothing until EPOLL_CTL_MOD re-arms it. */
static void readiness_oneshot(void) {
  const char* kind = "pipe EPOLLONESHOT";
  int p[2] = {-1, -1}, ep = epoll_create1(0);
  uint64_t tag = 0;
  readiness_check(kind, "setup", ep >= 0 && readiness_pipe(p) &&
                  readiness_ctl(ep, EPOLL_CTL_ADD, p[0], EPOLLIN | EPOLLONESHOT, 21) == 0);
  readiness_check(kind, "one event", readiness_put(p[1], 2) && readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 21);
  readiness_check(kind, "then disarmed, though readable", readiness_wait(ep, 30, NULL, NULL) == 0);
  readiness_check(kind, "a write does not re-arm it", readiness_put(p[1], 1) && readiness_wait(ep, 30, NULL, NULL) == 0);
  readiness_check(kind, "EPOLL_CTL_MOD re-arms it: the queued data is reported",
                  readiness_ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLONESHOT, 22) == 0 &&
                      readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 22);
  readiness_check(kind, "disarmed again", readiness_wait(ep, 30, NULL, NULL) == 0);
  readiness_check(kind, "re-armed edge-triggered: reported once",
                  readiness_ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET | EPOLLONESHOT, 23) == 0 &&
                      readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 23 &&
                      readiness_wait(ep, 30, NULL, NULL) == 0);
  readiness_check(kind, "a new write after it: still disarmed",
                  readiness_put(p[1], 1) && readiness_wait(ep, 30, NULL, NULL) == 0);
  readiness_check(kind, "re-armed once more",
                  readiness_ctl(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET | EPOLLONESHOT, 24) == 0 &&
                      readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 24);
  readiness_check(kind, "drained", readiness_drain(p[0]) == 4);
  if (ep >= 0) close(ep);
  if (p[0] >= 0) close(p[0]);
  if (p[1] >= 0) close(p[1]);
}

/* A nested epoll: an edge-triggered parent reports a wakeup in the child
 * once; a level-triggered parent follows the child's own readiness. */
static void readiness_nested(void) {
  const char* kind = "nested epoll";
  int p[2] = {-1, -1}, inner = epoll_create1(0), outer = epoll_create1(0);
  uint64_t tag = 0;
  char byte = 0;
  readiness_check(kind, "setup", inner >= 0 && outer >= 0 && readiness_pipe(p) &&
                  readiness_ctl(inner, EPOLL_CTL_ADD, p[0], EPOLLIN, 31) == 0 &&
                  readiness_ctl(outer, EPOLL_CTL_ADD, inner, EPOLLIN | EPOLLET, 32) == 0);
  readiness_check(kind, "nothing before data", readiness_wait(outer, 0, NULL, NULL) == 0);
  readiness_check(kind, "a write in the child is one parent event",
                  readiness_put(p[1], 2) && readiness_wait(outer, 1000, &tag, NULL) == 1 && tag == 32);
  readiness_check(kind, "the ready child is not reported again", readiness_wait(outer, 50, NULL, NULL) == 0);
  readiness_check(kind, "another write in the child is a new parent event",
                  readiness_put(p[1], 1) && readiness_wait(outer, 1000, &tag, NULL) == 1 && tag == 32);
  readiness_check(kind, "a partial read in the child is no parent event",
                  read(p[0], &byte, 1) == 1 && readiness_wait(outer, 50, NULL, NULL) == 0);
  readiness_check(kind, "the level child still reports its pipe",
                  readiness_wait(inner, 0, &tag, NULL) == 1 && tag == 31);
  readiness_check(kind, "drained: nothing anywhere",
                  readiness_drain(p[0]) == 2 && readiness_wait(inner, 0, NULL, NULL) == 0 &&
                      readiness_wait(outer, 0, NULL, NULL) == 0);
  /* A level parent over an edge-triggered child. */
  readiness_check(kind, "an edge child under a level parent",
                  readiness_ctl(inner, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLET, 33) == 0 &&
                      readiness_ctl(outer, EPOLL_CTL_MOD, inner, EPOLLIN, 34) == 0 &&
                      readiness_wait(outer, 0, NULL, NULL) == 0);
  readiness_check(kind, "the child's event makes the level parent ready, repeatedly",
                  readiness_put(p[1], 1) && readiness_wait(outer, 1000, &tag, NULL) == 1 && tag == 34 &&
                      readiness_wait(outer, 0, NULL, NULL) == 1);
  readiness_check(kind, "the child reports its edge once",
                  readiness_wait(inner, 0, &tag, NULL) == 1 && tag == 33 && readiness_wait(inner, 0, NULL, NULL) == 0);
  readiness_check(kind, "then the level parent has nothing", readiness_wait(outer, 30, NULL, NULL) == 0);
  readiness_check(kind, "drained", readiness_drain(p[0]) == 1);
  if (outer >= 0) close(outer);
  if (inner >= 0) close(inner);
  if (p[0] >= 0) close(p[0]);
  if (p[1] >= 0) close(p[1]);
}

/* A registration belongs to the open file: closing its number while another
 * descriptor keeps the file open keeps it; a new file on the same number is
 * a different registration; closing the last descriptor removes it. */
static void readiness_close_reuse(void) {
  const char* kind = "close and reuse";
  int p[2] = {-1, -1}, q[2] = {-1, -1}, ep = epoll_create1(0);
  uint64_t tag = 0;
  readiness_check(kind, "pipe setup", ep >= 0 && readiness_pipe(p) && readiness_pipe(q) &&
                  readiness_ctl(ep, EPOLL_CTL_ADD, p[0], EPOLLIN, 41) == 0);
  const int number = p[0];
  int alias = dup(p[0]);
  readiness_check(kind, "close the registered number, a duplicate keeps the pipe open",
                  alias >= 0 && close(p[0]) == 0);
  p[0] = -1;
  readiness_check(kind, "the open pipe stays registered under its number's data",
                  readiness_put(p[1], 1) && readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 41);
  errno = 0;
  readiness_check(kind, "the closed number itself is EBADF",
                  epoll_ctl(ep, EPOLL_CTL_DEL, number, NULL) == -1 && errno == EBADF);
  readiness_check(kind, "another pipe takes the number", dup2(q[0], number) == number);
  readiness_check(kind, "and registers apart (no EEXIST)",
                  readiness_ctl(ep, EPOLL_CTL_ADD, number, EPOLLIN, 42) == 0);
  readiness_check(kind, "the first pipe drained through its duplicate", readiness_drain(alias) == 1);
  readiness_check(kind, "the new file reports its own data",
                  readiness_put(q[1], 1) && readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 42);
  readiness_check(kind, "and is drained", readiness_drain(number) == 1);
  readiness_check(kind, "closing the last descriptor, with data queued, removes the registration",
                  readiness_put(p[1], 1) && close(alias) == 0 && readiness_wait(ep, 50, NULL, NULL) == 0);
  alias = -1;
  readiness_check(kind, "the new registration is deleted by its number",
                  epoll_ctl(ep, EPOLL_CTL_DEL, number, NULL) == 0);
  close(number);
  if (q[0] != number) close(q[0]);
  close(q[1]);
  if (p[1] >= 0) close(p[1]);

  int sv[2] = {-1, -1};
  readiness_check(kind, "socket setup", readiness_stream_pair(sv) &&
                  readiness_ctl(ep, EPOLL_CTL_ADD, sv[1], EPOLLIN | EPOLLET, 51) == 0);
  alias = dup(sv[1]);
  readiness_check(kind, "close the registered socket number, a duplicate keeps it open",
                  alias >= 0 && close(sv[1]) == 0);
  sv[1] = -1;
  readiness_check(kind, "the open socket stays registered",
                  readiness_put(sv[0], 2) && readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 51);
  readiness_check(kind, "and keeps its edge: reported once", readiness_wait(ep, 50, NULL, NULL) == 0);
  readiness_check(kind, "a new write is a new event",
                  readiness_put(sv[0], 1) && readiness_wait(ep, 1000, &tag, NULL) == 1 && tag == 51);
  readiness_check(kind, "drained through the duplicate", readiness_drain(alias) == 3);
  readiness_check(kind, "closing the last socket descriptor removes it",
                  close(alias) == 0 && readiness_wait(ep, 50, NULL, NULL) == 0);
  if (sv[0] >= 0) close(sv[0]);
  if (ep >= 0) close(ep);
}

static void test_epoll_readiness_contracts(void) {
  int p[2] = {-1, -1}, sv[2] = {-1, -1};
  if (readiness_pipe(p)) readiness_partial_drain("pipe EPOLLET", p[0], p[1]);
  else readiness_check("pipe EPOLLET", "pipe", 0);
  if (p[0] >= 0) close(p[0]);
  if (p[1] >= 0) close(p[1]);
  if (readiness_stream_pair(sv)) readiness_partial_drain("stream socket EPOLLET", sv[1], sv[0]);
  else readiness_check("stream socket EPOLLET", "socketpair", 0);
  if (sv[0] >= 0) close(sv[0]);
  if (sv[1] >= 0) close(sv[1]);
  readiness_socket_both_ways();
  readiness_pipe_writer();
  readiness_two_epolls();
  p[0] = p[1] = -1;
  if (readiness_pipe(p)) readiness_exclusive("pipe EPOLLEXCLUSIVE", p[0], p[1]);
  else readiness_check("pipe EPOLLEXCLUSIVE", "pipe", 0);
  if (p[0] >= 0) close(p[0]);
  if (p[1] >= 0) close(p[1]);
  sv[0] = sv[1] = -1;
  if (readiness_stream_pair(sv)) readiness_exclusive("stream socket EPOLLEXCLUSIVE", sv[1], sv[0]);
  else readiness_check("stream socket EPOLLEXCLUSIVE", "socketpair", 0);
  if (sv[0] >= 0) close(sv[0]);
  if (sv[1] >= 0) close(sv[1]);
  readiness_oneshot();
  readiness_nested();
  readiness_close_reuse();
  printf("epoll readiness contracts: complete\n");
}
