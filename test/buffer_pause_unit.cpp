#include "../src/input/buffer_pause.h"

#include <cstdio>

namespace {
  const uint64_t TIMEOUT = 30;

  int fail(const char *message) {
    fprintf(stderr, "%s\n", message);
    return 1;
  }

  /// Scans a buffer without activity every `step` seconds. Returns when it times out, or zero if it
  /// still runs after `limit` seconds.
  uint64_t idleEnd(uint64_t step, uint64_t limit) {
    Mist::BufferPauses pauses;
    const uint64_t start = 1000;
    uint64_t activity = start;
    for (uint64_t now = start; now <= start + limit; now += step) {
      activity += pauses.scan(now, activity, TIMEOUT);
      if (now - activity >= TIMEOUT) { return now - start; }
    }
    return 0;
  }
} // namespace

int main() {
  {
    Mist::BufferPauses pauses;
    if (pauses.scan(5000, 1000, TIMEOUT)) { return fail("the first scan has no previous scan to have paused since"); }
  }
  {
    Mist::BufferPauses pauses;
    pauses.scan(1000, 1000, TIMEOUT);
    if (pauses.scan(1004, 1000, TIMEOUT)) { return fail("a slow scan is not a pause"); }
    if (pauses.scan(1004, 1000, TIMEOUT) || pauses.scan(1003, 1000, TIMEOUT)) {
      return fail("time that does not advance is not a pause");
    }
  }
  {
    Mist::BufferPauses pauses;
    pauses.scan(1020, 1000, TIMEOUT);
    if (pauses.scan(1106, 1000, TIMEOUT) != 86) { return fail("a pause of any length must be left out completely"); }
    // Only the 20 seconds before the pause count now.
    if (pauses.scan(1107, 1086, TIMEOUT)) { return fail("a pause must be left out only once"); }
  }
  {
    Mist::BufferPauses pauses;
    pauses.scan(1000, 1000, TIMEOUT);
    if (pauses.scan(1040, 1030, TIMEOUT) != 10) { return fail("time before the last activity must not be left out"); }
    pauses.scan(1050, 1050, TIMEOUT);
    if (pauses.scan(1060, 1070, TIMEOUT)) { return fail("activity later than the scan leaves nothing out"); }
  }
  {
    Mist::BufferPauses pauses;
    pauses.scan(1000, 1000, TIMEOUT);
    if (pauses.scan(1040, 1000, TIMEOUT) != 40) { return fail("the first pause must be left out"); }
    if (pauses.scan(1050, 1040, TIMEOUT)) { return fail("no more time may be left out after the timeout's worth"); }
    if (pauses.scan(1060, 1055, TIMEOUT) != 5) { return fail("activity must allow pauses to be left out again"); }
  }

  if (idleEnd(1, 1000) != TIMEOUT || idleEnd(4, 1000) != 32) {
    return fail("an idle buffer without pauses must end at its timeout");
  }
  for (uint64_t step = Mist::BUFFER_PAUSE_MIN; step <= 120; ++step) {
    const uint64_t end = idleEnd(step, 2000);
    if (!end || end > 2 * TIMEOUT + 2 * step) {
      fprintf(stderr, "pauses of %d seconds: ended after %d seconds\n", (int)step, (int)end);
      return fail("an idle buffer that keeps pausing must still end in time");
    }
  }
  return 0;
}
