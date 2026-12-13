// Public filesystem Unix socket names, caller cwd and transferred bind state.
// Runs unchanged on Linux and the production Windows POSIX component.
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static unsigned checks, failures;

static int check(int ok, const char* what) {
  ++checks;
  if (!ok) {
    ++failures;
    fprintf(stderr, "FAIL canonical socket paths: %s (errno=%d)\n", what, errno);
  }
  return ok;
}

static int address_call(int fd, const char* path, int binding) {
  struct sockaddr_un address = {0};
  address.sun_family = AF_UNIX;
  const size_t length = strlen(path);
  if (length >= sizeof(address.sun_path)) return errno = ENAMETOOLONG, -1;
  memcpy(address.sun_path, path, length + 1);
  const socklen_t size = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + length + 1);
  return binding ? bind(fd, (struct sockaddr*)&address, size)
                 : connect(fd, (struct sockaddr*)&address, size);
}

static void name_is(int fd, int peer, const char* expected, const char* what) {
  struct sockaddr_un address;
  memset(&address, 0x5a, sizeof(address));
  socklen_t size = sizeof(address);
  const int result = peer ? getpeername(fd, (struct sockaddr*)&address, &size)
                          : getsockname(fd, (struct sockaddr*)&address, &size);
  const size_t length = expected ? strlen(expected) + 1 : 0;
  check(result == 0 && address.sun_family == AF_UNIX &&
        size == offsetof(struct sockaddr_un, sun_path) + length &&
        (!length || memcmp(address.sun_path, expected, length) == 0), what);
}

static int transfer(int sender, int receiver, int fd) {
  union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control;
  memset(&control, 0, sizeof(control));
  char byte = 'T';
  struct iovec vector = {&byte, 1};
  struct msghdr message = {0};
  message.msg_iov = &vector;
  message.msg_iovlen = 1;
  message.msg_control = control.bytes;
  message.msg_controllen = sizeof(control.bytes);
  struct cmsghdr* header = CMSG_FIRSTHDR(&message);
  header->cmsg_level = SOL_SOCKET;
  header->cmsg_type = SCM_RIGHTS;
  header->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(header), &fd, sizeof(fd));
  if (!check(sendmsg(sender, &message, 0) == 1, "send the actual descriptor")) return -1;
  memset(&control, 0, sizeof(control));
  byte = 0;
  message.msg_controllen = sizeof(control.bytes);
  message.msg_flags = 0;
  if (!check(recvmsg(receiver, &message, 0) == 1 && byte == 'T' && !(message.msg_flags & MSG_CTRUNC),
             "receive the descriptor and its actual byte")) return -1;
  header = CMSG_FIRSTHDR(&message);
  if (!check(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
             header->cmsg_len == CMSG_LEN(sizeof(int)), "receive one correctly typed descriptor")) return -1;
  int imported = -1;
  memcpy(&imported, CMSG_DATA(header), sizeof(imported));
  check(imported >= 0, "adopted descriptor is usable");
  return imported;
}

static void close_owned(int* fd) {
  if (*fd >= 0) {
    check(close(*fd) == 0, "close the owned descriptor");
    *fd = -1;
  }
}

static void prove_connection(int client, int listener, const char* expected_name) {
  int accepted = -1, pipe_fds[2] = {-1, -1}, received = -1;
  struct sockaddr_un peer;
  memset(&peer, 0x5a, sizeof(peer));
  socklen_t size = sizeof(peer);
  accepted = accept(listener, (struct sockaddr*)&peer, &size);
  if (!check(accepted >= 0, "accept from the selected filesystem generation")) goto done;
  check(size == sizeof(sa_family_t) && peer.sun_family == AF_UNIX, "accepted client has an unnamed public address");
  name_is(client, 0, NULL, "hidden client binding remains unnamed");
  name_is(client, 1, expected_name, "client peer is the listener's original public name");
  name_is(accepted, 0, expected_name, "accepted local name retains the listener's original spelling");
  name_is(accepted, 1, NULL, "accepted peer name remains unnamed");
  char byte = 0;
  if (check(write(accepted, "B", 1) == 1, "accepted endpoint writes actual data"))
    check(read(client, &byte, 1) == 1 && byte == 'B', "client reads actual reverse data");
  if (!check(pipe(pipe_fds) == 0, "create descriptor ownership witness")) goto done;
  received = transfer(client, accepted, pipe_fds[1]);
  close_owned(&pipe_fds[1]);
  if (received >= 0 && check(write(received, "P", 1) == 1, "transferred pipe writer remains functional"))
    check(read(pipe_fds[0], &byte, 1) == 1 && byte == 'P', "descriptor reaches the intended receiver");
done:
  close_owned(&received);
  close_owned(&pipe_fds[0]);
  close_owned(&pipe_fds[1]);
  close_owned(&accepted);
}

static void source_is(int fd, char expected_byte, const char* expected_name, const char* what) {
  char byte = 0;
  struct sockaddr_un source;
  memset(&source, 0x5a, sizeof(source));
  socklen_t size = sizeof(source);
  const ssize_t received = recvfrom(fd, &byte, 1, 0, (struct sockaddr*)&source, &size);
  const size_t length = strlen(expected_name) + 1;
  check(received == 1 && byte == expected_byte && source.sun_family == AF_UNIX &&
        size == offsetof(struct sockaddr_un, sun_path) + length &&
        memcmp(source.sun_path, expected_name, length) == 0, what);
}

static void prove_bound_generations(int listener) {
  int clients[2] = {-1, -1}, accepted[2] = {-1, -1};
  const char* names[2] = {"./client", "client"};
  clients[0] = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(clients[0] >= 0 && address_call(clients[0], names[0], 1) == 0,
             "bind first client using its explicit relative spelling") ||
      !check(rename("client", "client-moved") == 0,
             "move the first client file before connect")) goto done;
  clients[1] = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(clients[1] >= 0 && address_call(clients[1], names[1], 1) == 0,
             "bind replacement client at the same original native pathname")) goto done;
  // Both native client addresses identify the same absolute pathname, while
  // their public spellings and filesystem generations differ. Accepting only
  // after both connect prevents a later pathname lookup from identifying the
  // older endpoint. Only the actual connected generation supplies its name.
  for (int i = 0; i < 2; ++i) {
    if (!check(address_call(clients[i], "../a/old", 0) == 0,
               "connect an explicitly bound client to the real listener")) goto done;
    name_is(clients[i], 0, names[i], "client local name retains its bind spelling");
    name_is(clients[i], 1, "old", "bound client peer retains listener bind spelling");
    const char request = (char)('A' + i);
    if (!check(write(clients[i], &request, 1) == 1,
               "bound client queues its first application byte before either accept")) goto done;
  }
  for (int i = 0; i < 2; ++i) {
    struct sockaddr_un peer;
    memset(&peer, 0x5a, sizeof(peer));
    socklen_t size = sizeof(peer);
    accepted[i] = accept(listener, (struct sockaddr*)&peer, &size);
    if (!check(accepted[i] >= 0, "accept explicitly bound clients in connection order")) goto done;
    const size_t length = strlen(names[i]) + 1;
    check(peer.sun_family == AF_UNIX && size == offsetof(struct sockaddr_un, sun_path) + length &&
          memcmp(peer.sun_path, names[i], length) == 0,
          "accept reports the exact connected client generation's original name");
    name_is(accepted[i], 0, "old", "accepted local address keeps listener public spelling");
    name_is(accepted[i], 1, names[i], "accepted peer keeps the connected generation's spelling");
    const char request = (char)('A' + i), reply = (char)('a' + i);
    source_is(accepted[i], request, names[i], "accepted first byte and source belong to that client generation");
    if (check(write(accepted[i], &reply, 1) == 1, "accepted endpoint writes its actual first application byte"))
      source_is(clients[i], reply, "old", "bound client receives listener data and original public source");
  }
done:
  for (int i = 0; i < 2; ++i) { close_owned(&accepted[i]); close_owned(&clients[i]); }
  unlink("client");
  unlink("client-moved");
}

int main(void) {
  char original[4096], directory[48];
  int bound = -1, transferred = -1, replacement = -1, client = -1;
  int carrier[2] = {-1, -1};
  int entered = 0, created = 0;
  if (!check(getcwd(original, sizeof(original)) != NULL, "capture original working directory")) goto done;
  snprintf(directory, sizeof(directory), "paths-%lu", (unsigned long)getpid());
  if (!check(mkdir(directory, 0700) == 0, "create private path fixture")) goto done;
  created = 1;
  if (!check(chdir(directory) == 0, "enter private path fixture")) goto done;
  entered = 1;
  if (!check(mkdir("a", 0700) == 0 && mkdir("b", 0700) == 0, "create distinct caller directories") ||
      !check(chdir("a") == 0, "bind in caller directory a")) goto done;
  bound = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(bound >= 0 && address_call(bound, "old", 1) == 0, "bind a real relative filesystem name")) goto done;
  name_is(bound, 0, "old", "bound name preserves original relative spelling");
  if (!check(socketpair(AF_UNIX, SOCK_STREAM, 0, carrier) == 0, "create an actual transfer carrier")) goto done;
  transferred = transfer(carrier[0], carrier[1], bound);
  if (transferred < 0) goto done;
  close_owned(&bound);
  if (!check(rename("old", "moved") == 0, "rename the bound file before listen")) goto done;
  replacement = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(replacement >= 0 && address_call(replacement, "old", 1) == 0 && listen(replacement, 2) == 0,
             "bind a separate replacement generation to the old name")) goto done;
  if (!check(chdir("../b") == 0, "change caller cwd before listening on the transferred descriptor") ||
      !check(listen(transferred, 2) == 0, "listen uses the captured bind identity after transfer and rename")) goto done;
  name_is(transferred, 0, "old", "transferred listener name survives cwd and filename changes");
  client = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(client >= 0 && address_call(client, "../a/moved", 0) == 0,
             "resolve connect relative to caller b, independently of broker cwd")) goto done;
  prove_connection(client, transferred, "old");
  close_owned(&client);
  client = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(client >= 0 && address_call(client, "../a/old", 0) == 0,
             "old pathname now selects its real replacement generation")) goto done;
  prove_connection(client, replacement, "old");
  close_owned(&client);
  prove_bound_generations(replacement);
  close_owned(&transferred);
  close_owned(&replacement);
  if (!check(chdir("../a") == 0, "return to original caller directory")) goto done;
  check(unlink("moved") == 0 && unlink("old") == 0, "remove the fixture's two socket files");
  bound = socket(AF_UNIX, SOCK_STREAM, 0);
  if (!check(bound >= 0 && address_call(bound, "gone", 1) == 0 && unlink("gone") == 0,
             "unlink a real bound name before listen")) goto done;
  if (!check(chdir("../b") == 0, "change cwd after unlink") ||
      !check(listen(bound, 1) == 0, "unlinked bound socket can still become a listener")) goto done;
  name_is(bound, 0, "gone", "unlinked listener keeps the name it actually bound");
done:
  close_owned(&client);
  close_owned(&bound);
  close_owned(&transferred);
  close_owned(&replacement);
  close_owned(&carrier[0]);
  close_owned(&carrier[1]);
  if (entered) {
    check(chdir(original) == 0, "restore original cwd");
    char path[80];
    snprintf(path, sizeof(path), "%s/a/moved", directory); unlink(path);
    snprintf(path, sizeof(path), "%s/a/old", directory); unlink(path);
    snprintf(path, sizeof(path), "%s/a/gone", directory); unlink(path);
    snprintf(path, sizeof(path), "%s/a", directory); check(rmdir(path) == 0, "remove private directory a");
    snprintf(path, sizeof(path), "%s/b", directory); check(rmdir(path) == 0, "remove private directory b");
  }
  if (created) check(rmdir(directory) == 0, "remove private fixture directory");
  printf("canonical socket paths: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
