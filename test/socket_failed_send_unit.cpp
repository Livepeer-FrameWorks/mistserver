#include <mist/socket.h>

#include <csignal>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

static int failed = 0;

static void check(bool ok, const std::string & what) {
  if (!ok) {
    std::cerr << "FAIL: " << what << std::endl;
    ++failed;
  }
}

/// A non-blocking write to a peer that is gone closes the connection and leaves nothing queued: a
/// queued tail would count as output still waiting for a closed connection.
static void checkFailedSend(Socket::Connection & conn, const std::string & peer) {
  conn.setBlocking(false);
  conn.SendNow("DTCM", 4);
  check(!conn, "a write to a " + peer + " leaves the connection open");
  check(!conn.sendingBlocked(1024),
        "a write to a " + peer + " leaves " + std::to_string(conn.sendingBlocked(1024)) + " bytes queued on a closed connection");
  conn.SendNow("more", 4);
  check(!conn.sendingBlocked(1024), "a later write to a " + peer + " is queued on a closed connection");
}

int main() {
  // Mist processes do not die of a write to a closed peer either.
  signal(SIGPIPE, SIG_IGN);

  // A peer that closed its end.
  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { return 2; }
  Socket::Connection closedPeer(fds[0]);
  close(fds[1]);
  checkFailedSend(closedPeer, "closed peer");

  // A TCP peer that reset the connection, as a DTSC source that goes away does.
  Socket::Server server(0, "127.0.0.1", true);
  std::string host;
  uint32_t port = 0;
  Socket::getSocketName(server.getSocket(), host, port);
  Socket::Connection resetPeer("127.0.0.1", port, false);
  Socket::Connection accepted;
  for (int i = 0; i < 100 && !accepted; ++i) {
    accepted = server.accept(true);
    if (!accepted) { usleep(10000); }
  }
  if (!resetPeer || !accepted) { return 2; }
  const struct linger reset = {1, 0};
  setsockopt(accepted.getSocket(), SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
  accepted.drop();
  // The write follows the reset, which has arrived once the socket reports an error or hang-up.
  struct pollfd arrived = {resetPeer.getSocket(), POLLIN, 0};
  if (poll(&arrived, 1, 2000) != 1) { return 2; }
  checkFailedSend(resetPeer, "reset peer");
  server.close();

  if (!failed) { std::cout << "a write to a peer that is gone closes the connection and queues nothing" << std::endl; }
  return failed ? 1 : 0;
}
