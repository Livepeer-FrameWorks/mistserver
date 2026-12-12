#include <mist/config.h>
#include <mist/socket.h>
#include <mist/timing.h>

#include <csignal>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

// Each case runs in its own process: a send that never returns is killed by the alarm and fails
// the case instead of hanging the test.
static const unsigned caseDeadlineSecs = 15;

static int fail(const std::string & message) {
  std::cerr << "FAIL: " << message << std::endl;
  return 1;
}

static bool runCase(const char *name, int (*body)()) {
  pid_t child = fork();
  if (child < 0) { return !fail(std::string("could not fork for ") + name); }
  if (child == 0) {
    alarm(caseDeadlineSecs);
    _exit(body());
  }
  int status = 0;
  waitpid(child, &status, 0);
  if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM) {
    std::cerr << "FAIL: " << name << ": the send was still blocked after " << caseDeadlineSecs << " s" << std::endl;
    return false;
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status)) {
    std::cerr << "FAIL: " << name << std::endl;
    return false;
  }
  std::cout << "ok: " << name << std::endl;
  return true;
}

/// Starts a reader of fd that reads chunk bytes every intervalMs, or nothing when chunk is 0, and
/// exits with 0 once it read total bytes or its input ended.
static pid_t startReader(int fds[2], size_t chunk, uint64_t intervalMs) {
  pid_t reader = fork();
  if (reader != 0) {
    close(fds[0]);
    return reader;
  }
  close(fds[1]);
  if (!chunk) {
    // Keeps the pipe open without reading, as a paused player keeps its connection.
    Util::sleep(caseDeadlineSecs * 1000);
    _exit(0);
  }
  char buffer[65536];
  while (true) {
    Util::sleep(intervalMs);
    ssize_t r = read(fds[0], buffer, std::min(chunk, sizeof(buffer)));
    if (r <= 0) { _exit(0); }
  }
}

static int stalledDestinationIsDropped() {
  int fds[2];
  if (pipe(fds)) { return fail("could not create a pipe"); }
  pid_t reader = startReader(fds, 0, 0);
  Socket::setBlockedSendLimits(false, 1500);
  Socket::Connection conn(fds[1], -1);
  conn.setBlocking(true);
  std::string payload(4 * 1024 * 1024, 'x');
  const uint64_t start = Util::bootMS();
  conn.SendNow(payload);
  const uint64_t took = Util::bootMS() - start;
  const bool stillConnected = conn.connected();
  kill(reader, SIGKILL);
  waitpid(reader, 0, 0);
  if (stillConnected) { return fail("the connection stayed open after its destination stalled"); }
  if (took < 1400 || took > 4000) {
    return fail("the stalled send gave up after " + std::to_string(took) + " ms instead of about 1500 ms");
  }
  std::cout << "  stalled send dropped after " << took << " ms" << std::endl;
  return 0;
}

static int slowReaderKeepsGoing() {
  // The reader accepts 32 KiB every 400 ms: the whole send takes far longer than the stall limit,
  // but no single wait does.
  const size_t total = 512 * 1024;
  int fds[2];
  if (pipe(fds)) { return fail("could not create a pipe"); }
  pid_t reader = startReader(fds, 32 * 1024, 400);
  Socket::setBlockedSendLimits(true, 1500);
  Socket::Connection conn(fds[1], -1);
  conn.setBlocking(true);
  std::string payload(total, 'x');
  const uint64_t start = Util::bootMS();
  conn.SendNow(payload);
  const uint64_t took = Util::bootMS() - start;
  const bool stillConnected = conn.connected();
  const uint64_t sent = conn.dataUp();
  conn.close();
  waitpid(reader, 0, 0);
  if (!stillConnected || sent != total) {
    return fail("a slow but steady reader was dropped after " + std::to_string(sent) + " bytes");
  }
  if (took < 1500) { return fail("the slow send took only " + std::to_string(took) + " ms, not exercising the limit"); }
  std::cout << "  slow reader received " << sent << " bytes in " << took << " ms" << std::endl;
  return 0;
}

static int idleConnectionIsNotTimed() {
  // A connection with nothing to send waits longer than the limit between two sends.
  int fds[2];
  if (pipe(fds)) { return fail("could not create a pipe"); }
  pid_t reader = startReader(fds, 65536, 10);
  Socket::setBlockedSendLimits(true, 1000);
  Socket::Connection conn(fds[1], -1);
  conn.setBlocking(true);
  conn.SendNow("first");
  Util::sleep(2500);
  conn.SendNow("second");
  const bool stillConnected = conn.connected();
  conn.close();
  waitpid(reader, 0, 0);
  if (!stillConnected) { return fail("an idle connection was dropped by the stall limit"); }
  return 0;
}

static int stopEndsBlockedSend() {
  int fds[2];
  if (pipe(fds)) { return fail("could not create a pipe"); }
  pid_t reader = startReader(fds, 0, 0);
  Socket::setBlockedSendLimits(true, 0);
  Socket::Connection conn(fds[1], -1);
  conn.setBlocking(true);
  std::thread stopper([]() {
    Util::sleep(1000);
    Util::Config::requestStop();
  });
  std::string payload(4 * 1024 * 1024, 'x');
  const uint64_t start = Util::bootMS();
  conn.SendNow(payload);
  const uint64_t took = Util::bootMS() - start;
  stopper.join();
  const bool stillConnected = conn.connected();
  kill(reader, SIGKILL);
  waitpid(reader, 0, 0);
  if (stillConnected) { return fail("the connection stayed open after the stop"); }
  if (took > 4000) {
    return fail("the send ended " + std::to_string(took) + " ms after it started, long after the stop");
  }
  std::cout << "  blocked send ended " << took << " ms after it started, stop at 1000 ms" << std::endl;
  return 0;
}

int main() {
  signal(SIGPIPE, SIG_IGN);
  bool ok = true;
  ok &= runCase("a destination that accepts nothing is dropped after the stall limit", stalledDestinationIsDropped);
  ok &= runCase("a slow reader that keeps accepting data is never dropped", slowReaderKeepsGoing);
  ok &= runCase("a connection with nothing pending is never timed", idleConnectionIsNotTimed);
  ok &= runCase("a stop ends a send blocked on a destination that accepts nothing", stopEndsBlockedSend);
  return ok ? 0 : 1;
}
