#include "../src/input/buffer_hold.h"
#include "../src/input/processing_rate.h"

#include <mist/defines.h>
#include <mist/shared_memory.h>
#include <mist/stream.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <inttypes.h>
#include <set>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

namespace {
  int fail(const char *message) {
    fprintf(stderr, "%s\n", message);
    return 1;
  }

  void scan(Mist::BufferHoldTracker & t, size_t user, size_t track, uint64_t keyNum, uint64_t now) {
    t.beginScan();
    t.observe(user, 100 + user, track, keyNum, now);
    t.endScan(now);
  }

  // Leaves the reader with a track that is valid in the shared track list but not loaded in its
  // own metadata: a full reload that finds the track's page missing (its writer is replacing it)
  // skips it. A producer's freshly added track looks the same to the buffer until its next reload.
  bool validTrackNotLoaded(const std::string & stream, DTSC::Meta & writer, DTSC::Meta & reader, size_t & track) {
    writer.reInit(stream, true);
    track = writer.addTrack();
    writer.setType(track, "audio");
    writer.setCodec(track, "AAC");
    writer.setID(track, 1);
    writer.update(1000, 0, track, 10, 0, true, 10);
    writer.update(2000, 0, track, 10, 0, true, 10);
    reader.reInit(stream, false, false);
    reader.reloadReplacedPagesIfNeeded();
    if (!reader.trackLoaded(track)) { return false; }

    char name[NAME_BUFFER_SIZE];
    snprintf(name, NAME_BUFFER_SIZE, SHM_STREAM_TM, stream.c_str(), (uint32_t)getpid(), track);
#ifdef SHM_ENABLED
    if (shm_unlink(name)) { return false; }
#else
    if (unlink((Util::getTmpFolder() + name).c_str())) { return false; }
#endif
    snprintf(name, NAME_BUFFER_SIZE, SHM_STREAM_META, stream.c_str());
    {
      IPC::sharedPage page(name, 0, false, false);
      if (!page.mapped) { return false; }
      Util::RelAccX(page.mapped, false).setReload();
    }
    reader.reloadReplacedPagesIfNeeded();
    return reader.trackValid(track) && !reader.trackLoaded(track);
  }
} // namespace

int main() {
  using namespace Mist;

  // Pin: a freshly selected recorder sits at key 0 and holds from the first key.
  BufferHoldTracker holds;
  uint64_t minKey = 99;
  scan(holds, 7, 1, 0, 1000);
  if (!holds.held(1, minKey) || minKey != 0) { return fail("a recorder waiting for its header must hold from key 0"); }
  if (keyRemovalAllowed(0, true, minKey)) { return fail("the first key must stay while a recorder has not read it"); }
  if (holds.held(2, minKey)) { return fail("a hold covers only the tracks the recorder reads"); }

  // Progress: keys before the recorder's position may go, its own key may not.
  scan(holds, 7, 1, 12, 2000);
  if (!holds.held(1, minKey) || minKey != 12) { return fail("the hold must follow the recorder's key"); }
  if (!keyRemovalAllowed(11, true, minKey) || keyRemovalAllowed(12, true, minKey) || keyRemovalAllowed(13, true, minKey)) {
    return fail("eviction must stop at the lowest key a recorder still needs");
  }
  if (!keyRemovalAllowed(500, false, 0)) { return fail("an unheld track evicts as before"); }

  // The slowest of several recorders decides.
  holds.beginScan();
  holds.observe(7, 107, 1, 30, 3000);
  holds.observe(8, 108, 1, 20, 3000);
  holds.endScan(3000);
  if (!holds.held(1, minKey) || minKey != 20) { return fail("the lowest key over all holding readers must win"); }

  // Release on disconnect: a record that is no longer scanned stops holding.
  scan(holds, 7, 1, 30, 4000);
  if (!holds.held(1, minKey) || minKey != 30) { return fail("a disconnected recorder must release its hold"); }
  holds.beginScan();
  holds.endScan(5000);
  if (holds.held(1, minKey) || holds.heldTracks().size()) { return fail("no scanned readers means no holds"); }

  // A reader waiting at the live point has consumed everything.
  scan(holds, 9, 1, (uint64_t)std::string::npos, 6000);
  if (holds.held(1, minKey)) { return fail("a reader at the live point must not hold the buffer"); }

  // Stale: a key position that does not move for the bound stops pinning, and
  // moving again restores the hold.
  BufferHoldTracker stale;
  scan(stale, 3, 1, 5, 10000);
  scan(stale, 3, 1, 5, 10000 + BUFFER_HOLD_STALE_MS);
  if (!stale.held(1, minKey)) { return fail("a hold within the stale bound must stay"); }
  scan(stale, 3, 1, 5, 10001 + BUFFER_HOLD_STALE_MS);
  if (stale.held(1, minKey)) { return fail("a reader stuck beyond the stale bound must release the buffer"); }
  scan(stale, 3, 1, 6, 10002 + BUFFER_HOLD_STALE_MS);
  if (!stale.held(1, minKey) || minKey != 6) { return fail("a stale reader that moves again must hold again"); }

  // Progress, not only a moving key, keeps a hold fresh. A recorder gated on a slow rendition
  // moves its source key once per produced keyframe; while that rendition grows it keeps holding.
  {
    const size_t sourceTrack = 0, renditionTrack = 2;
    const uint64_t recorder = 500;
    BufferHoldTracker gated;
    uint64_t renditionLast = 1000;
    const auto scanGated = [&](uint64_t now, uint64_t sourceKey) {
      gated.beginScan();
      gated.observe(1, recorder, sourceTrack, sourceKey, now);
      gated.observe(2, recorder, renditionTrack, 0, now);
      gated.trackData(sourceTrack, 120000, now);
      gated.trackData(renditionTrack, renditionLast, now);
      gated.endScan(now);
    };
    for (uint64_t now = 10000; now <= 130000; now += 1000) {
      renditionLast += 40;
      scanGated(now, 4);
    }
    if (!gated.held(sourceTrack, minKey) || minKey != 4) {
      return fail("a recorder whose key is stuck for 120 s while a held rendition grows must keep holding");
    }
    // Nothing grows any more: the hold goes stale once the window passed.
    scanGated(130000 + BUFFER_HOLD_STALE_MS, 4);
    if (!gated.held(sourceTrack, minKey)) { return fail("a hold within the stale bound must stay"); }
    scanGated(130000 + BUFFER_HOLD_STALE_MS + 1000, 4);
    if (gated.held(sourceTrack, minKey) || gated.positions().size()) {
      return fail("a recorder that saw no progress for 61 s must release the buffer");
    }
    // Data reaching its tracks does not restore a stale reader: a stuck recorder would otherwise
    // pin the buffer again every time the feed resumed for the other readers.
    renditionLast += 40;
    scanGated(130000 + BUFFER_HOLD_STALE_MS + 2000, 4);
    if (gated.held(sourceTrack, minKey)) { return fail("track data must not restore a stale reader"); }
    scanGated(130000 + BUFFER_HOLD_STALE_MS + 3000, 5);
    if (!gated.held(sourceTrack, minKey) || minKey != 5) { return fail("a stale reader that moves must hold again"); }
  }

  // A process that publishes its state is alive, also while its key does not move (a slow
  // transcode of a long GOP). One that stops publishing goes stale like any reader.
  {
    BufferHoldTracker procs;
    const auto scanProc = [&](uint64_t now, uint64_t aliveMs) {
      procs.beginScan();
      procs.observe(4, 700, 0, 9, now);
      if (aliveMs) { procs.readerAlive(700, aliveMs); }
      procs.trackData(0, 50000, now);
      procs.endScan(now);
    };
    for (uint64_t now = 10000; now <= 200000; now += 1000) { scanProc(now, now - 500); }
    if (!procs.held(0, minKey) || minKey != 9) { return fail("a process publishing its state must keep holding"); }
    scanProc(199500 + BUFFER_HOLD_STALE_MS, 0);
    if (!procs.held(0, minKey)) { return fail("a process hold within the stale bound must stay"); }
    scanProc(199501 + BUFFER_HOLD_STALE_MS, 0);
    if (procs.held(0, minKey)) { return fail("a process that stopped publishing must release the buffer"); }
    scanProc(202000 + BUFFER_HOLD_STALE_MS, 202000 + BUFFER_HOLD_STALE_MS);
    if (!procs.held(0, minKey)) { return fail("a process that publishes again must hold again"); }
  }

  // A producer that returns whole segments adds data less often than the stale window. While it
  // still holds source keys it has not processed, the recorder waiting for its rendition keeps
  // holding; once the producer caught up with the source, a stuck recorder goes stale.
  {
    const size_t sourceTrack = 0, renditionTrack = 2;
    const uint64_t recorder = 500, producer = 600;
    BufferHoldTracker segments;
    uint64_t producerKey = 7;
    const auto scanSegments = [&](uint64_t now) {
      segments.beginScan();
      segments.observe(1, recorder, sourceTrack, 3, now);
      segments.observe(2, recorder, renditionTrack, 0, now);
      segments.observe(3, producer, sourceTrack, producerKey, now);
      segments.trackData(sourceTrack, 200000, now);
      segments.trackData(renditionTrack, 6000, now);
      segments.trackProducer(renditionTrack, producer);
      segments.readerAlive(producer, now);
      segments.endScan(now);
    };
    for (uint64_t now = 10000; now <= 200000; now += 1000) { scanSegments(now); }
    if (!segments.held(sourceTrack, minKey) || minKey != 3) {
      return fail("a recorder waiting 190 s on a producer that still has input must keep holding");
    }
    // The producer read everything there is: the recorder no longer waits on it.
    producerKey = (uint64_t)std::string::npos;
    scanSegments(201000);
    scanSegments(200000 + BUFFER_HOLD_STALE_MS);
    if (!segments.held(sourceTrack, minKey) || minKey != 3) {
      return fail("a recorder hold within the stale bound must stay");
    }
    scanSegments(200001 + BUFFER_HOLD_STALE_MS);
    if (segments.held(sourceTrack, minKey)) {
      return fail("a recorder whose producer is idle at the live point must go stale");
    }
    producerKey = 9;
    scanSegments(202000 + BUFFER_HOLD_STALE_MS);
    if (!segments.held(sourceTrack, minKey) || minKey != 9) {
      return fail("a working producer must not restore a stale recorder");
    }
  }

  // A recorder waiting at the live point of a rendition is waiting on its
  // producer: its lead is the smallest over its tracks, so it does not pause
  // the feed that producer needs. A recorder behind on every track does.
  {
    std::map<size_t, uint64_t> waitingOnRendition;
    waitingOnRendition[0] = 30000; // source: behind by 30 s
    waitingOnRendition[2] = 0; // rendition: at its live point
    if (recorderLeadMs(waitingOnRendition) != 0) { return fail("a recorder waiting on a producer is not lagging"); }
    std::map<size_t, uint64_t> slowWriter;
    slowWriter[0] = 46000;
    slowWriter[1] = 45000;
    if (recorderLeadMs(slowWriter) != 45000) {
      return fail("a recorder behind on every track lags by its smallest lead");
    }
    BufferHoldTracker positions;
    positions.beginScan();
    positions.observe(1, 500, 0, 3, 1000);
    positions.observe(2, 500, 2, (uint64_t)std::string::npos, 1000);
    positions.endScan(1000);
    if (positions.positions().size() != 2 || !BufferHoldTracker::atLivePoint(positions.positions()[1].keyNum)) {
      return fail("live-point records must stay visible for the lead while holding no keys");
    }
    if (!positions.held(0, minKey) || positions.held(2, minKey)) {
      return fail("only records behind the live point hold keys");
    }
  }

  // Threshold: two target durations short of the buffer window.
  if (consumerHoldThreshold(50000, 3000) != 44000) { return fail("threshold must be bufferTime - 2x target"); }
  if (consumerHoldThreshold(10000, 3000) != 5000) { return fail("a window under 4 targets holds at half of it"); }

  // Hysteresis: hold at the threshold, release below half of it.
  ConsumerLagHold lag;
  if (lag.update(43999, 44000)) { return fail("below the threshold the feed runs"); }
  if (!lag.update(44000, 44000)) { return fail("at the threshold the feed must hold"); }
  if (!lag.update(30000, 44000) || !lag.update(22000, 44000)) {
    return fail("the hold must last until half the threshold");
  }
  if (lag.update(21999, 44000)) { return fail("below half the threshold the feed must resume"); }
  if (lag.update(30000, 44000)) { return fail("a resumed feed must not re-hold before the threshold"); }
  lag.update(50000, 44000);
  if (lag.update(50000, 0)) { return fail("without holding readers there is nothing to wait for"); }

  // Feed limit: a writer stops where the slowest reader lags it by the threshold, which is where
  // the lead reaches the threshold and the hold starts.
  if (feedLimitMs(60000, 10000, 44000) != 94000) { return fail("the limit is the reader position plus the threshold"); }
  {
    ConsumerLagHold atLimit;
    const uint64_t sourceMs = 60000, readerMs = 50000, limit = feedLimitMs(sourceMs, sourceMs - readerMs, 44000);
    if (atLimit.update(limit - 1 - readerMs, 44000)) { return fail("a writer short of the limit must not be held"); }
    if (!atLimit.update(limit - readerMs, 44000)) { return fail("a writer at the limit must be where the feed holds"); }
  }
  if (feedLimitMs(5000, 9000, 44000) != 44000) { return fail("a lead past the source time must not wrap the limit"); }
  if (feedLimitMs(60000, 10000, 0)) { return fail("without holding readers there is no feed limit"); }

  // The unconstrained ramp stops once the feed leads the recorder by the
  // threshold: simulate one-second ticks where the recorder writes at 4x and
  // the source advances at the effective speed.
  {
    ProcessingRateInput rate;
    ConsumerLagHold feedLag;
    uint64_t speed = 1, sourceMs = 0, readerMs = 0, maxSpeed = 0, maxLead = 0;
    const uint64_t threshold = consumerHoldThreshold(50000, 3000);
    bool everHeld = false;
    for (int tick = 0; tick < 120; ++tick) {
      rate = ProcessingRateInput();
      rate.current = speed;
      rate.target = PROCESSING_UNCONSTRAINED_SPEED;
      rate.freshVoteRound = true;
      rate.contractsReady = true;
      rate.consumerHold = feedLag.held();
      ProcessingRateResult r = decideProcessingRate(rate);
      if (feedLag.held() && r.speed > speed) { return fail("the ramp must not rise while the consumer hold is set"); }
      speed = r.speed;
      if (speed > maxSpeed) { maxSpeed = speed; }
      // The buffer re-evaluates the lead every loop; model it at 100 ms.
      for (int step = 0; step < 10; ++step) {
        if (!feedLag.held()) { sourceMs += speed * 100; }
        readerMs = std::min(sourceMs, readerMs + 400);
        uint64_t lead = sourceMs - readerMs;
        if (lead > maxLead) { maxLead = lead; }
        if (feedLag.update(lead, threshold)) { everHeld = true; }
      }
    }
    if (!everHeld) { return fail("a feed outrunning its recorder must reach the consumer hold"); }
    if (maxLead >= 50000) { return fail("the feed must never lead its recorder by the whole buffer window"); }
    if (maxSpeed > PROCESSING_UNCONSTRAINED_SPEED) {
      return fail("the ramp must stay under the unconstrained ceiling");
    }
  }

  // A recorder can select a track the buffer has not loaded yet; the hold lead skips it until
  // the buffer loads it instead of reading its bounds.
  {
    const std::string stream = "bh" + std::to_string(getpid());
    DTSC::Meta writer;
    DTSC::Meta reader;
    size_t track = INVALID_TRACK_ID;
    if (!validTrackNotLoaded(stream, writer, reader, track)) {
      return fail("could not set up a valid track that is not loaded");
    }
    std::vector<BufferHoldTracker::Position> positions;
    positions.push_back({7, track, 0});
    positions.push_back({8, track, (uint64_t)std::string::npos});
    uint64_t targetDurationMs = 99;
    try {
      uint64_t lead = holdingReadersLeadMs(reader, positions, std::set<size_t>(), targetDurationMs);
      if (lead != 0 || targetDurationMs != 0) {
        return fail("a track the buffer has not loaded must not count towards the hold lead");
      }
    } catch (const std::exception & e) {
      fprintf(stderr, "holdingReadersLeadMs threw %s\n", e.what());
      return fail("the hold lead must not read a track the buffer has not loaded");
    }
  }

  // A recorder with no data ahead on a track that only got data at the start (the metadata track
  // of an RTMP push) has read all of it, but lags on video all the same: that record says nothing
  // about its lead. At the live point of a process output it waits on that producer instead.
  {
    const std::string stream = "bhm" + std::to_string(getpid());
    DTSC::Meta meta;
    meta.reInit(stream, true);
    const size_t video = meta.addTrack();
    meta.setType(video, "video");
    meta.setCodec(video, "H264");
    meta.setID(video, 1);
    for (uint64_t ms = 0; ms <= 60000; ms += 2000) { meta.update(ms, 0, video, 1000, 0, true, 0); }
    const size_t metadata = meta.addTrack();
    meta.setType(metadata, "meta");
    meta.setCodec(metadata, "JSON");
    meta.setID(metadata, 2);
    meta.update(0, 0, metadata, 100, 0, true, 0);
    std::vector<BufferHoldTracker::Position> positions;
    positions.push_back({7, video, 3}); // read up to 6 s
    positions.push_back({7, metadata, (uint64_t)std::string::npos});
    uint64_t targetDurationMs = 0;
    const uint64_t lead = holdingReadersLeadMs(meta, positions, std::set<size_t>(), targetDurationMs);
    if (lead != 54000) {
      fprintf(stderr, "lead %" PRIu64 "\n", lead);
      return fail("a recorder at the live point of a sparse source track still lags by its video");
    }
    std::set<size_t> processTracks;
    processTracks.insert(metadata);
    if (holdingReadersLeadMs(meta, positions, processTracks, targetDurationMs) != 0) {
      return fail("a recorder at the live point of a process output waits on its producer");
    }
    // Before it read the metadata packet, the recorder sits at that track's only key.
    positions[1].keyNum = 0;
    if (holdingReadersLeadMs(meta, positions, std::set<size_t>(), targetDurationMs) != 54000) {
      return fail("a recorder at the last key of a sparse source track still lags by its video");
    }
  }

  return 0;
}
