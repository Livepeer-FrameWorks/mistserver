// Looks up a trigger once, and then until its standard input closes. Prints how often it was
// looked up after it was first found, and how often it was missing.
#include <mist/triggers.h>

#include <cstdint>
#include <cstdio>
#include <poll.h>

int main(int argc, char **argv) {
  if (argc != 2) { return 2; }
  uint64_t lookups = 0;
  uint64_t missing = 0;
  bool found = false;
  struct pollfd input = {0, POLLIN, 0};
  do {
    const bool present = Triggers::shouldTrigger(argv[1], "stream");
    if (present && !found) {
      found = true;
      printf("found\n");
      fflush(stdout);
    }
    if (found) {
      ++lookups;
      if (!present) { ++missing; }
    }
  } while (poll(&input, 1, 0) == 0);
  printf("%llu lookups, %llu missing\n", (unsigned long long)lookups, (unsigned long long)missing);
  return found && !missing ? 0 : 1;
}
