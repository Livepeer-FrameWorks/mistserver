// An SRT caller pushes a burst of TS payloads and closes as soon as libsrt reports every payload acknowledged, like
// srt-live-transmit at the end of a file. The receiving side reads through SRTConnection the way Mist does: the
// "input" mode loops on the connection's truth value and RecvNow like InputTSSRT::getNext, the "output" mode loops
// on readable() and Recv() like OutTSSRT::requestHandler. Every payload must arrive, in order, before the receiver
// sees the connection end: the receiver holds acknowledged payloads until their TSBPD delivery time, so the caller's
// close reaches it while the tail of the push is still buffered.
#include <mist/socket_srt.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

static const uint32_t PAYLOADS = 200;
static const size_t PAYLOAD_SIZE = 1316;

static int fail(const std::string & message) {
  std::cerr << "FAIL: " << message << std::endl;
  return 1;
}

static int runCaller(uint16_t port) {
  if (!Socket::SRT::libraryInit()) { return 2; }
  paramList parameters;
  parameters["streamid"] = "close-tail";
  Socket::SRTConnection caller("127.0.0.1", port, "output", parameters);
  if (!caller) {
    std::cerr << "caller: could not connect" << std::endl;
    return 1;
  }
  char payload[PAYLOAD_SIZE];
  for (uint32_t seq = 0; seq < PAYLOADS; ++seq) {
    for (size_t i = 0; i < PAYLOAD_SIZE; i += 188) {
      memset(payload + i, 0xFF, 188);
      payload[i] = 0x47;
    }
    payload[1] = (char)(seq >> 24);
    payload[2] = (char)(seq >> 16);
    payload[3] = (char)(seq >> 8);
    payload[4] = (char)seq;
    caller.SendNow(payload, PAYLOAD_SIZE);
    if (!caller) {
      std::cerr << "caller: the connection ended while sending payload " << seq << std::endl;
      return 1;
    }
  }
  // Close once the receiver has acknowledged everything, so that any missing payload was lost on the receiving side.
  for (int i = 0; i < 1000; ++i) {
    size_t blocks = 0, bytes = 0;
    if (srt_getsndbuffer(caller.getSocket(), &blocks, &bytes) == SRT_ERROR) {
      std::cerr << "caller: could not read the send buffer" << std::endl;
      return 1;
    }
    if (!blocks) {
      caller.close();
      return 0;
    }
    usleep(5000);
  }
  std::cerr << "caller: the receiver did not acknowledge every payload" << std::endl;
  return 1;
}

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);
  const std::string mode = argc > 1 ? argv[1] : "input";
  if (mode != "input" && mode != "output") { return fail("unknown mode " + mode); }
  alarm(25);
  if (!Socket::SRT::libraryInit()) { return fail("could not initialize libsrt"); }

  std::map<std::string, std::string> serverParams;
  Socket::SRTServer server(0, "127.0.0.1", serverParams, false, mode);
  if (!server.connected()) { return fail("the listener could not be created"); }
  sockaddr_storage bound;
  int boundLen = sizeof(bound);
  if (srt_getsockname(server.getSocket(), (sockaddr *)&bound, &boundLen) == SRT_ERROR) {
    return fail("could not read the listener's port");
  }
  const uint16_t port = ntohs(((sockaddr_in *)&bound)->sin_port);

  const pid_t callerPid = fork();
  if (callerPid < 0) { return fail("could not fork the caller"); }
  if (!callerPid) {
    server.close();
    _exit(runCaller(port));
  }

  Socket::SRTConnection accepted = server.accept(false, mode);
  if (!accepted) { return fail("the listener did not accept the caller"); }
  Socket::SRTConnection conn(accepted);

  uint32_t expected = 0;
  std::string problem;
  auto take = [&](size_t len) {
    if (!len || problem.size()) { return; }
    if (len != PAYLOAD_SIZE) {
      problem = "payload " + std::to_string(expected) + " arrived with " + std::to_string(len) + " bytes";
      return;
    }
    const uint32_t seq = ((uint32_t)(uint8_t)conn.recvbuf[1] << 24) | ((uint32_t)(uint8_t)conn.recvbuf[2] << 16) |
      ((uint32_t)(uint8_t)conn.recvbuf[3] << 8) | (uint32_t)(uint8_t)conn.recvbuf[4];
    if (seq != expected) {
      problem = "payload " + std::to_string(seq) + " arrived where " + std::to_string(expected) + " was due";
      return;
    }
    ++expected;
  };
  if (mode == "input") {
    while (conn) { take(conn.RecvNow()); }
  } else {
    while (conn) {
      bool got = false;
      while (conn.readable()) {
        const size_t len = conn.Recv();
        if (!len) { break; }
        got = true;
        take(len);
      }
      if (!got) { usleep(10000); }
    }
  }
  const std::string endState = conn.getStateStr();
  conn.close();

  int status = 0;
  if (waitpid(callerPid, &status, 0) != callerPid) { return fail("could not reap the caller"); }
  if (!WIFEXITED(status) || WEXITSTATUS(status)) { return fail("the caller did not complete its push"); }
  if (problem.size()) { return fail(problem); }
  if (expected != PAYLOADS) {
    return fail("the connection ended (" + endState + ") after " + std::to_string(expected) + " of " +
                std::to_string(PAYLOADS) + " payloads");
  }
  std::cout << "all " << PAYLOADS << " payloads arrived in order through the " << mode << " read loop" << std::endl;
  return 0;
}
