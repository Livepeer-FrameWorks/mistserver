#include "../src/output/output_start_policy.h"

#include <mist/comms.h>
#include <mist/stream_status.h>

#include <iostream>
#include <string>

namespace {
  int fail(const char *message) {
    std::cerr << message << std::endl;
    return 1;
  }
} // namespace

int main() {
  Mist::PlayRewriteGate gate;
  if (gate.begin(false)) { return fail("a disabled PLAY_REWRITE must not be consumed"); }
  if (!gate.begin(true)) { return fail("an enabled PLAY_REWRITE must run once"); }
  if (gate.begin(true)) { return fail("PLAY_REWRITE must not run twice for status plus initialize"); }

  Mist::PlayRewriteGate unavailableGate;
  if (unavailableGate.unavailable()) { return fail("a fresh gate is available"); }
  unavailableGate.markUnavailable();
  if (!unavailableGate.unavailable()) { return fail("temporary unavailability must survive repeated initialization"); }

  Triggers::Result result;
  result.action = Triggers::ACT_VALUE;
  result.response = "rewritten";
  if (Mist::playRewriteTarget("original", result) != "rewritten") {
    return fail("value action must use the trigger response");
  }
  result.action = Triggers::ACT_KEEP;
  if (Mist::playRewriteTarget("original", result) != "original") {
    return fail("keep action must retain the current stream");
  }
  result.action = Triggers::ACT_DENY;
  if (Mist::playRewriteTarget("original", result).size()) { return fail("deny action must clear the target"); }

  if (!Mist::statusAllowsFallback(false, "requested", "requested")) {
    return fail("ordinary source failure must remain fallback-eligible");
  }
  if (Mist::statusAllowsFallback(true, "requested", "requested")) {
    return fail("deliberate offline must bypass the fallback chain");
  }
  if (Mist::statusAllowsFallback(false, "requested", "already-rewritten")) {
    return fail("an already rewritten stream must not enter fallback again");
  }
  if (Mist::effectiveStatus(STRMSTAT_BOOT, true) != STRMSTAT_OFFLINE || Mist::effectiveStatus(STRMSTAT_BOOT, false) != STRMSTAT_BOOT) {
    return fail("attempt-local offline result must override only that status response");
  }

  // An output attached to a buffer that is still booting (no valid track yet)
  // waits instead of selecting nothing and ending; a processing reader and a
  // buffer that already has tracks never take this wait.
  const uint8_t bootingStates[] = {STRMSTAT_INIT, STRMSTAT_BOOT, STRMSTAT_WAIT};
  // An input marks the stream READY as it starts serving, before the buffer
  // holds a valid track: an output attached then must wait as well.
  const uint8_t trackWaitStates[] = {STRMSTAT_INIT, STRMSTAT_BOOT, STRMSTAT_WAIT, STRMSTAT_READY};
  for (uint8_t state : trackWaitStates) {
    if (!Mist::outputWaitsForBootingBuffer(state, 0, false)) {
      return fail("an output must wait for a booting buffer that has no valid tracks yet");
    }
    if (Mist::outputWaitsForBootingBuffer(state, 0, true)) {
      return fail("a processing reader must never wait for a booting buffer");
    }
    if (Mist::outputWaitsForBootingBuffer(state, 2, false)) {
      return fail("a buffer with valid tracks is left to the readiness check");
    }
  }
  const uint8_t settledStates[] = {STRMSTAT_OFF, STRMSTAT_SHUTDOWN, STRMSTAT_OFFLINE, STRMSTAT_INVALID};
  for (uint8_t state : settledStates) {
    if (Mist::outputWaitsForBootingBuffer(state, 0, false)) { return fail("only booting states make an output wait"); }
  }

  // Only a restream that may send the original sees what a ladder hides from other pushes. No push
  // sees a track that is left to processes.
  const uint8_t replaced = TRACK_VALID_INT_PROCESS | TRACK_VALID_EXT_RESTREAM;
  const char *originalModes[] = {"restream_auto", "restream_source"};
  for (const char *mode : originalModes) {
    if (!(Mist::outputPushTrackMask(mode) & replaced)) {
      return fail("a source restream must see a replaced original");
    }
  }
  const char *otherModes[] = {"", "maxbps", "restream_processed"};
  for (const char *mode : otherModes) {
    if (Mist::outputPushTrackMask(mode) & replaced) { return fail("another push must not see a replaced original"); }
  }
  const char *allModes[] = {"", "maxbps", "restream_processed", "restream_auto", "restream_source"};
  for (const char *mode : allModes) {
    if (Mist::outputPushTrackMask(mode) & TRACK_VALID_INT_PROCESS) {
      return fail("no push may see a track hidden on purpose");
    }
  }
  if (TRACK_VALID_EXT_HUMAN & replaced) { return fail("a viewer must not see a replaced original"); }

  // A viewer waits for a starting input for as long as it makes progress, however long it takes.
  const uint8_t startingStates[] = {STRMSTAT_OFF, STRMSTAT_INIT, STRMSTAT_BOOT};
  for (uint8_t state : startingStates) {
    if (!Mist::outputWaitsForInputBoot(true, state, 0) ||
        !Mist::outputWaitsForInputBoot(true, state, Mist::OUTPUT_INPUT_BOOT_STALL_MS - 1)) {
      return fail("a viewer must wait for an input that is starting");
    }
    if (Mist::outputWaitsForInputBoot(true, state, Mist::OUTPUT_INPUT_BOOT_STALL_MS)) {
      return fail("a viewer must not wait for an input that makes no progress");
    }
    if (Mist::outputWaitsForInputBoot(false, state, 0)) {
      return fail("a viewer must not wait for an input that ended");
    }
  }
  const uint8_t startedStates[] = {STRMSTAT_WAIT, STRMSTAT_READY, STRMSTAT_SHUTDOWN, STRMSTAT_OFFLINE, STRMSTAT_INVALID};
  for (uint8_t state : startedStates) {
    if (Mist::outputWaitsForInputBoot(true, state, 0)) { return fail("only a starting input makes a viewer wait"); }
  }

  // An output that reaches a starting stream before the buffer has created its
  // meta page keeps polling for it, instead of giving up within milliseconds
  // and never reaching the booting-buffer wait above.
  if (!Mist::outputWaitsForMetaPage(false, true, STRMSTAT_OFF, 0) ||
      !Mist::outputWaitsForMetaPage(false, true, STRMSTAT_OFF, Mist::OUTPUT_BUFFER_BOOT_WAIT_MS - 1)) {
    return fail("an output must wait for the meta page of an alive stream");
  }
  for (uint8_t state : bootingStates) {
    if (!Mist::outputWaitsForMetaPage(false, false, state, 500)) {
      return fail("an output must wait for the meta page while the stream is booting");
    }
  }
  if (Mist::outputWaitsForMetaPage(true, true, STRMSTAT_BOOT, 0)) { return fail("a present meta page ends the wait"); }
  if (Mist::outputWaitsForMetaPage(false, true, STRMSTAT_BOOT, Mist::OUTPUT_BUFFER_BOOT_WAIT_MS)) {
    return fail("the meta page wait must be bounded");
  }
  for (uint8_t state : settledStates) {
    if (Mist::outputWaitsForMetaPage(false, false, state, 0)) {
      return fail("a stream that is neither alive nor booting has no meta page to wait for");
    }
  }

  if (!Util::streamStatusIsTerminal(STRMSTAT_OFF) || !Util::streamStatusIsTerminal(STRMSTAT_OFFLINE) ||
      Util::streamStatusIsTerminal(STRMSTAT_SHUTDOWN)) {
    return fail("OFF and deliberate OFFLINE must be the only terminal shutdown states");
  }
  if (std::string(Util::streamStatusDescription(STRMSTAT_OFFLINE)) != "Stream is offline" ||
      std::string(Util::streamStatusDescription(STRMSTAT_READY)) != "Stream is online") {
    return fail("stream state descriptions must cover deliberate offline and ready states");
  }
  if (!Mist::outputRejoinsStoppedInput(true, false, false)) {
    return fail("a reader must ask again when the running input it joined stopped before its metadata was read");
  }
  if (Mist::outputRejoinsStoppedInput(false, false, false) || Mist::outputRejoinsStoppedInput(true, true, false) ||
      Mist::outputRejoinsStoppedInput(true, false, true)) {
    return fail("only a reader that joined a running input which then stopped asks again, and only once");
  }
  if (!Comms::inputServesOwnPages(false, true) || !Comms::inputServesOwnPages(true, true)) {
    return fail("VoD and a live DVR with lasting segments fence reader registration against idle shutdown");
  }
  if (Comms::inputServesOwnPages(true, false)) { return fail("a live buffer keeps no pages of its own to fence"); }
  return 0;
}
