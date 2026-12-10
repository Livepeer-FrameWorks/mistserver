#include <mist/dtsc.h>
#include <mist/socket.h>
#include <mist/timing.h>

#include <iostream>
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

/// Reads one packet from a connection whose peer sent bytes and keeps the connection open, as a
/// misbehaving DTSC source does. Returns whether that connection is closed afterwards.
static bool readClosesConnection(const std::string & bytes, DTSC::Packet & packet, uint64_t & tookMs) {
  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) { return false; }
  if (write(fds[1], bytes.data(), bytes.size()) != (ssize_t)bytes.size()) { return false; }
  Socket::Connection conn(fds[0], fds[0]);
  conn.setBlocking(false);
  const uint64_t start = Util::bootMS();
  packet.reInit(conn);
  tookMs = Util::bootMS() - start;
  const bool closed = !conn.connected();
  conn.close();
  close(fds[1]);
  return closed;
}

int main() {
  DTSC::Packet packet;
  uint64_t tookMs = 0;

  // Bytes that are no DTSC packet stay unread when they are only skipped, so every next read
  // meets them again: the connection has to end with them.
  check(readClosesConnection("HTTP/1.1 200 OK\r\n\r\n", packet, tookMs), "an invalid packet header closes the connection");
  check(!packet, "and gives no packet");
  check(tookMs < 2000, "without waiting for more data (" + std::to_string(tookMs) + " ms)");

  // A header that announces a packet of nearly 4 GiB is refused before anything is allocated for it.
  check(readClosesConnection(std::string("DTP2\xff\xff\xff\xf0", 8), packet, tookMs),
        "a packet larger than DTSC::maxPacketSize closes the connection");
  check(!packet, "and gives no packet");
  check(tookMs < 2000, "without waiting for its data (" + std::to_string(tookMs) + " ms)");

  // A valid packet still reads.
  const std::string body("\xe0\x00\x03"
                         "cmd"
                         "\x02\x00\x00\x00\x02"
                         "hi"
                         "\x00\x00\xee",
                         17);
  std::string valid = "DTCM" + std::string(4, '\0') + body;
  valid[7] = (char)body.size();
  check(!readClosesConnection(valid, packet, tookMs), "a valid packet keeps the connection open");
  check(packet && packet.getVersion() == DTSC::DTCM, "and is read");

  if (!failed) { std::cout << "invalid DTSC packet headers end their connection" << std::endl; }
  return failed ? 1 : 0;
}
