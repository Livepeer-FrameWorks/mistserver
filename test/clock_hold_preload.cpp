// LD_PRELOAD helper: while the file that MIST_TEST_CLOCK_HOLD_FILE names exists, CLOCK_MONOTONIC
// stands still in programs named MIST_TEST_CLOCK_HOLD_PROGRAM, at the first time they read after
// the file appeared. A test uses it to keep such a program within one second for as long as it needs.
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {
  int heldProgram = -1; // -1 unknown, 0 another program, 1 the program to hold
  bool holding = false;
  struct timespec heldAt;

  bool isHeldProgram() {
    if (heldProgram == -1) {
      const char *name = getenv("MIST_TEST_CLOCK_HOLD_PROGRAM");
      char exe[PATH_MAX];
      ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
      heldProgram = 0;
      if (name && len > 0) {
        exe[len] = 0;
        const char *base = strrchr(exe, '/');
        heldProgram = !strcmp(base ? base + 1 : exe, name);
      }
    }
    return heldProgram == 1;
  }
} // namespace

extern "C" int clock_gettime(clockid_t clk, struct timespec *tp) {
  int ret = syscall(SYS_clock_gettime, clk, tp);
  if (ret || clk != CLOCK_MONOTONIC || !isHeldProgram()) { return ret; }
  const char *file = getenv("MIST_TEST_CLOCK_HOLD_FILE");
  if (!file || access(file, F_OK)) {
    holding = false;
    return ret;
  }
  if (!holding) {
    heldAt = *tp;
    holding = true;
  }
  *tp = heldAt;
  return ret;
}
