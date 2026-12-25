// An SRT caller reaches a MistOutTSSRT-style listener: the shared listening port sees the caller's first handshake,
// and the per-peer UDP socket that is connected to the caller on that port completes the handshake as an SRT
// listener. On macOS this needs a libsrt that sends without naming the destination on a connected socket.
#include <mist/socket_srt.h>

#include <cerrno>
#include <csignal>
#include <iostream>
#include <poll.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

static int fail(const std::string & message) {
  std::cerr << "FAIL: " << message << std::endl;
  return 1;
}

// The caller stays connected until the accepting side has checked its socket and closes the pipe: a caller that
// closes at once shuts the accepted socket down, which then reports itself broken however the handshake went.
static int runCaller(uint16_t port, int release) {
  if (!Socket::SRT::libraryInit()) { return 2; }
  paramList parameters;
  parameters["streamid"] = "peer-socket";
  Socket::SRTConnection caller("127.0.0.1", port, "input", parameters);
  if (!caller) {
    std::cerr << "caller: the handshake with the per-peer listener socket did not complete" << std::endl;
    return 1;
  }
  char released;
  while (read(release, &released, 1) < 0 && errno == EINTR) {}
  caller.close();
  return 0;
}

int main() {
  signal(SIGPIPE, SIG_IGN);
  Socket::UDPConnection listener(false, AF_INET);
  listener.setPortSharing(true);
  const uint16_t port = listener.bind(0, "127.0.0.1");
  if (!port) { return fail("the listening socket could not bind"); }
  listener.allocateDestination();

  int release[2];
  if (pipe(release)) { return fail("could not create the release pipe"); }
  const pid_t callerPid = fork();
  if (callerPid < 0) { return fail("could not fork the caller"); }
  if (!callerPid) {
    listener.close();
    close(release[1]);
    _exit(runCaller(port, release[0]));
  }
  close(release[0]);

  // The first SRT handshake packet on the shared port names the caller, as in OutTSSRT::listener.
  bool handshake = false;
  for (int i = 0; i < 50 && !handshake; ++i) {
    pollfd ready = {listener.getSock(), POLLIN, 0};
    if (poll(&ready, 1, 100) == 1) {
      while (!handshake && listener.Receive()) {
        handshake = listener.data.size() >= 4 && (uint8_t)listener.data[0] == 0x80 && !listener.data[1] &&
          !listener.data[2] && !listener.data[3];
      }
    }
  }
  if (!handshake) { return fail("no SRT handshake reached the listening port"); }

  // The accepting process connects its own socket to the caller on the listening port, as MistOutTSSRT's child does.
  const Socket::Address & remote = listener.getRemoteAddr();
  std::deque<Socket::Address> remoteAddrs = Socket::getAddrs(remote.host(), remote.port());
  std::deque<Socket::Address> localAddrs = Socket::getAddrs("127.0.0.1", port);
  if (!remoteAddrs.size() || !localAddrs.size()) { return fail("could not resolve the peer addresses"); }
  Socket::UDPConnection peer(*remoteAddrs.begin(), *localAddrs.begin());
  if (!peer.connect()) { return fail("the per-peer socket could not connect to the caller"); }

  if (!Socket::SRT::libraryInit()) { return fail("could not initialize libsrt"); }
  paramList parameters;
  Socket::SRTConnection accepted(peer, "output", parameters);
  const bool acceptedOk = accepted;
  const std::string acceptedState = accepted.getStateStr();
  close(release[1]);

  int status = 0;
  if (waitpid(callerPid, &status, 0) != callerPid) { return fail("could not reap the caller"); }
  if (!acceptedOk) {
    return fail("the per-peer socket did not accept the caller's SRT handshake (state " + acceptedState + ")");
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status)) { return fail("the caller did not connect"); }

  // The caller's close reaches the accepted socket, which then no longer reports itself connected.
  bool shutDown = false;
  for (int i = 0; i < 100 && !shutDown; ++i) {
    shutDown = !accepted;
    if (!shutDown) { usleep(100000); }
  }
  accepted.close();
  if (!shutDown) { return fail("the accepted socket still reports itself connected after the caller closed"); }
  std::cout << "the per-peer socket on port " << port << " accepted the SRT caller" << std::endl;
  return 0;
}
