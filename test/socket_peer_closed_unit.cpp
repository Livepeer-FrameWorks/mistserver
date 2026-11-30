#include <mist/socket.h>
#include <mist/timing.h>

#include <iostream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

static int fail(const std::string & message) {
  std::cerr << "FAIL: " << message << std::endl;
  return 1;
}

int main() {
  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { return fail("could not create a socket pair"); }
  Socket::Connection conn(fds[0]);
  if (conn.peerClosed() || !conn) { return fail("an idle connection was reported closed"); }

  // Unread data is neither consumed nor dropped, including what was already buffered.
  const std::string first = "GET /first", second = "GET /second";
  if (write(fds[1], first.data(), first.size()) != (ssize_t)first.size()) { return fail("could not write"); }
  conn.spool();
  if (write(fds[1], second.data(), second.size()) != (ssize_t)second.size()) { return fail("could not write"); }
  for (int i = 0; i < 5; ++i) {
    if (conn.peerClosed()) { return fail("a connection with unread requests was reported closed"); }
  }
  conn.spool();
  size_t total = conn.Received().bytes(1024);
  if (total != first.size() + second.size()) {
    return fail("only " + std::to_string(total) + " bytes were left to read");
  }
  if (conn.Received().copy(total) != first + second) { return fail("the unread requests changed"); }

  // A blocking connection must not block the check either.
  conn.setBlocking(true);
  const uint64_t started = Util::bootMS();
  if (conn.peerClosed()) { return fail("a blocking connection was reported closed"); }
  if (Util::bootMS() - started > 500) { return fail("the check blocked"); }

  close(fds[1]);
  if (!conn.peerClosed()) { return fail("a closed connection was not noticed"); }
  if (conn) { return fail("a connection closed by its peer stayed open"); }
  if (conn.Received().copy(total) != first + second) { return fail("closing dropped data that was already received"); }
  if (!conn.peerClosed()) { return fail("a connection that is not open counts as closed"); }

  // Recordings write to files and pipes, which have no peer to lose.
  int pipes[2];
  if (pipe(pipes)) { return fail("could not create a pipe"); }
  Socket::Connection piped(pipes[1], pipes[0]);
  if (piped.peerClosed() || !piped) { return fail("a pipe was reported closed"); }
  std::cout << "a closed connection is noticed without reading from it" << std::endl;
  return 0;
}
