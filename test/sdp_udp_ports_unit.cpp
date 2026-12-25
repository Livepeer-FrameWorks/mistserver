#include <mist/defines.h>
#include <mist/sdp.h>
#include <mist/socket.h>

#include <csignal>
#include <iostream>
#include <netdb.h>
#include <string>
#include <unistd.h>

static int failed = 0;

static void check(bool ok, const std::string & what) {
  if (ok) { return; }
  std::cerr << "FAIL: " << what << std::endl;
  ++failed;
}

static int resolveNothing(const char *, const char *, const struct addrinfo *, struct addrinfo **) {
  return EAI_NONAME;
}

static void tookTooLong(int) {
  static const char message[] = "FAIL: the search for free UDP ports does not end\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) < 0) { _exit(2); }
  _exit(1);
}

int main() {
  // An address without a value has no family left from the one it held before.
  sockaddr_storage used = {};
  used.ss_family = AF_INET;
  ((sockaddr_in *)&used)->sin_port = htons(1234);
  Socket::Address address(&used, sizeof(used));
  address.reserve();
  check(address.family() == AF_INET && address.port() == 1234, "reserving space keeps the address");
  address.clear();
  address.reserve();
  check(address.family() == AF_UNSPEC && !address.port(), "a cleared address has no family and no port");

  signal(SIGALRM, tookTooLong);
  alarm(10);

  // A track whose destination is refused still gets a pair of ports to receive on.
  SDP::Track refused;
  const std::string transport = refused.generateTransport(1, "127.0.0.1", false, [](const sockaddr *) { return false; });
  check(refused.portA && refused.portB == refused.portA + 1, "a refused destination leaves ports to receive on: " + transport);
  check(!refused.rtcp.getRemoteAddr().port(), "a refused destination is not sent to");

  // The search for ports ends when none can be bound.
  Socket::setAddrInfoResolver(resolveNothing);
  SDP::Track unbound;
  unbound.generateTransport(1, "127.0.0.1", false);
  check(!unbound.portA && !unbound.portB, "no port is reported when none could be bound");
  SDP::Track push;
  check(!push.prepareSockets("127.0.0.1", 0), "a push without a port to send from fails");
  Socket::setAddrInfoResolver(nullptr);
  alarm(0);
  if (!failed) { std::cout << "PASS" << std::endl; }
  return failed ? 1 : 0;
}
