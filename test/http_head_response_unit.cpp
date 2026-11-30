#include <mist/http_parser.h>
#include <mist/socket.h>

#include <iostream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

/// Reads one reply over a connection its sender keeps open; true if it was complete at once.
static bool readsReply(const std::string & reply, bool headerOnly) {
  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { return false; }
  Socket::Connection conn(fds[0]);
  if (write(fds[1], reply.data(), reply.size()) != (ssize_t)reply.size()) { return false; }
  HTTP::Parser parser;
  parser.headerOnly = headerOnly;
  conn.spool();
  const bool complete = parser.Read(conn);
  const bool open = conn;
  close(fds[1]);
  return complete && open;
}

int main() {
  const char *replies[] = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n", "HTTP/1.1 404 Not Found\r\n\r\n",
                           "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n"};
  for (const char *reply : replies) {
    if (!readsReply(reply, true)) {
      std::cerr << "FAIL: a header-only reply is not complete after its headers: " << reply << std::endl;
      return 1;
    }
  }
  // A reply with a body of unknown length still ends with its connection.
  if (readsReply("HTTP/1.1 200 OK\r\n\r\npart", false)) {
    std::cerr << "FAIL: a body of unknown length ended before its connection" << std::endl;
    return 1;
  }
  std::cout << "header-only replies are complete after their headers" << std::endl;
  return 0;
}
