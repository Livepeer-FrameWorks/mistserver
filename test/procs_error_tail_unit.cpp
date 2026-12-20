// An ErrorTail reads a child's stderr as fast as the child writes it, so a chatty child never
// blocks on a full pipe, and keeps only its last lines, progress lines ended by "\r" included.
#include <mist/procs.h>
#include <mist/timing.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <string>
#include <unistd.h>

int main() {
  signal(SIGPIPE, SIG_IGN);
  // Far more than a pipe holds, then a progress line, then the last line; "done" goes to stdout.
  const char *script = "i=0; while [ $i -lt 20000 ]; do echo \"chatty line $i\" >&2; i=$((i+1)); done;"
                       " printf 'frame=1\\rframe=2\\r' >&2; echo 'last words' >&2; echo done";
  const char *args[] = {"/bin/sh", "-c", script, NULL};
  int output = -1, errors = -1;
  pid_t pid = Util::Procs::StartPiped(args, NULL, &output, &errors);
  if (!pid) {
    fprintf(stderr, "FAIL the child did not start\n");
    return 1;
  }
  Util::ErrorTail tail;
  tail.start(errors);
  std::string printed;
  const uint64_t deadline = Util::bootMS() + 20000;
  char buffer[64];
  while (Util::bootMS() < deadline) {
    const ssize_t count = read(output, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) { continue; }
    if (count <= 0) { break; }
    printed.append(buffer, count);
  }
  close(output);
  if (printed != "done\n") {
    fprintf(stderr, "FAIL the child did not finish writing (it printed '%s')\n", printed.c_str());
    return 1;
  }
  if (!tail.waitForEnd(5000)) {
    fprintf(stderr, "FAIL the stderr pipe did not end with the child\n");
    return 1;
  }
  const std::string last = tail.lastLines(4);
  const std::string expected = "chatty line 19999 | frame=1 | frame=2 | last words";
  if (last != expected) {
    fprintf(stderr, "FAIL the last lines are '%s', expected '%s'\n", last.c_str(), expected.c_str());
    return 1;
  }
  while (Util::Procs::childRunning(pid)) { Util::sleep(5); }
  printf("PASS a chatty child never blocks on its stderr and its last lines are kept\n");
  return 0;
}
