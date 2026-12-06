#include "../src/process/source_mask.h"

#include <mist/dtsc.h>

#include <cstdio>

namespace {
  int failures = 0;

  void expect(const char *what, uint8_t current, const JSON::Value & mask, uint8_t wanted) {
    const uint8_t got = Mist::maskedSourceValidity(current, mask);
    if (got != wanted) {
      fprintf(stderr, "FAIL %s: validity %u under source_mask %s became %u, wanted %u\n", what, (unsigned)current,
              mask.toString().c_str(), (unsigned)got, (unsigned)wanted);
      ++failures;
    }
  }
} // namespace

int main() {
  expect("an unset mask keeps the track", TRACK_VALID_ALL, JSON::Value(), TRACK_VALID_ALL);
  expect("an empty mask keeps the track", TRACK_VALID_ALL, JSON::Value(""), TRACK_VALID_ALL);
  expect("processing only hides the track from restreams too", TRACK_VALID_ALL, JSON::Value(TRACK_VALID_INT_PROCESS),
         TRACK_VALID_INT_PROCESS);
  expect("processing and pushes hide it from viewers and restreams", TRACK_VALID_ALL,
         JSON::Value(TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_PUSH), TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_PUSH);
  expect("processing and viewers hide it from pushes and restreams", TRACK_VALID_ALL,
         JSON::Value(TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_HUMAN), TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_HUMAN);
  expect("everything hides nothing", TRACK_VALID_ALL, JSON::Value(255), TRACK_VALID_ALL);
  expect("a mask given as text applies", TRACK_VALID_ALL, JSON::Value("4"), TRACK_VALID_INT_PROCESS);
  expect("a mask never shows what was hidden", TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_RESTREAM, JSON::Value(255),
         TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_RESTREAM);
  expect("a mask keeps only the consumers it names", TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_RESTREAM,
         JSON::Value(TRACK_VALID_INT_PROCESS), TRACK_VALID_INT_PROCESS);
  expect("true hides the track from viewers, pushes and restreams", TRACK_VALID_ALL, JSON::Value(true),
         TRACK_VALID_ALL & ~(TRACK_VALID_EXT_HUMAN | TRACK_VALID_EXT_PUSH | TRACK_VALID_EXT_RESTREAM));
  expect("false keeps the track", TRACK_VALID_ALL, JSON::Value(false), TRACK_VALID_ALL);
  expect("true never shows what was hidden", TRACK_VALID_EXT_HUMAN, JSON::Value(true), 0);
  {
    // The label of the unset choice is the default of several processes' capabilities, so it ends
    // up in configurations as the value. It is no value, not mask 0, which hides the track from
    // everything, processes included.
    expect("the label of the unset choice keeps the track", TRACK_VALID_ALL, JSON::Value("Keep original value"), TRACK_VALID_ALL);
    expect("blank text keeps the track", TRACK_VALID_ALL, JSON::Value("  "), TRACK_VALID_ALL);
    if (Mist::sourceMaskSet(JSON::Value("Keep original value"))) {
      fprintf(stderr, "FAIL the label of the unset choice counts as a source_mask\n");
      ++failures;
    }
    // Anything else that is no mask was meant to hide something, but what is unknown. It hides the
    // track from viewers, pushes and restreams, as true does: never shown, never hidden from the
    // processes that read it.
    const uint8_t processesOnly = TRACK_VALID_ALL & ~(TRACK_VALID_EXT_HUMAN | TRACK_VALID_EXT_PUSH | TRACK_VALID_EXT_RESTREAM);
    expect("other text hides the track from all but processes", TRACK_VALID_ALL, JSON::Value("processing only"), processesOnly);
    expect("a number with other text after it is no number", TRACK_VALID_ALL, JSON::Value("4 tracks"), processesOnly);
    expect("a mask above 255 is no mask", TRACK_VALID_ALL, JSON::Value(256), processesOnly);
    expect("a mask above 255 as text is no mask", TRACK_VALID_ALL, JSON::Value("260"), processesOnly);
    expect("a negative mask is no mask", TRACK_VALID_ALL, JSON::Value(-1), processesOnly);
    expect("a fraction is no mask", TRACK_VALID_ALL, JSON::Value(4.5), processesOnly);
    expect("a list is no mask", TRACK_VALID_ALL, JSON::fromString("[4]"), processesOnly);
    expect("unknown text never shows what was hidden", TRACK_VALID_EXT_HUMAN, JSON::Value("junk"), 0);
    expect("a mask as text with spaces around it applies", TRACK_VALID_ALL, JSON::Value(" 4 "), TRACK_VALID_INT_PROCESS);
    expect("mask 0 as text applies", TRACK_VALID_ALL, JSON::Value("0"), 0);
  }
  {
    // A process without the option keeps its source, and reading the option does not add it.
    const JSON::Value options = JSON::fromString("{\"process\":\"TSDemux\"}");
    expect("a process without the option keeps the track", TRACK_VALID_ALL, options["source_mask"], TRACK_VALID_ALL);
    if (Mist::sourceMaskSet(options["source_mask"]) || Mist::sourceMaskSet(JSON::Value("")) ||
        !Mist::sourceMaskSet(JSON::Value(0)) || !Mist::sourceMaskSet(JSON::Value(true))) {
      fprintf(stderr, "FAIL only a value other than null or \"\" counts as a source_mask\n");
      ++failures;
    }
  }
  if (failures) { return 1; }
  printf("PASS source_mask hides a source track the same way in every process\n");
  return 0;
}
