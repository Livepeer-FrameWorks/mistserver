#include <mist/socket.h>

#include <csignal>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

/// What a connection queued while it could not write goes out before anything it sends later,
/// also when it was switched to blocking in between: a ping that did not fit the socket is not
/// overtaken by the next media packet.
int main() {
  signal(SIGPIPE, SIG_IGN);
  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { return 2; }
  Socket::Connection conn(fds[0]);
  conn.setBlocking(false);

  // Fill the socket until the connection queues the rest of a write in its own buffer.
  std::string sent;
  const std::string chunk(4096, 'a');
  for (int i = 0; i < 4096 && !conn.sendingBlocked(1); ++i) {
    conn.SendNow(chunk);
    sent += chunk;
  }
  if (!conn.sendingBlocked(1)) {
    std::cerr << "the socket never filled; cannot check the order" << std::endl;
    return 2;
  }
  // Switched to blocking, the connection writes a marker while a reader drains the socket.
  std::string received;
  std::thread reader([&]() {
    char buf[65536];
    ssize_t r;
    while ((r = read(fds[1], buf, sizeof(buf))) > 0) { received.append(buf, r); }
  });
  conn.setBlocking(true);
  const std::string marker = "MARKER";
  conn.SendNow(marker);
  sent += marker;
  conn.close();
  reader.join();
  close(fds[1]);

  if (received != sent) {
    size_t at = 0;
    while (at < received.size() && at < sent.size() && received[at] == sent[at]) { ++at; }
    std::cerr << "FAIL: the reader got " << received.size() << " of " << sent.size()
              << " bytes, differing from what was sent at byte " << at
              << (received.find(marker) != std::string::npos && received.find(marker) + marker.size() != received.size()
                    ? " (the marker overtook bytes queued before it)"
                    : "")
              << std::endl;
    return 1;
  }
  std::cout << "queued bytes go out before a later blocking send" << std::endl;
  return 0;
}
