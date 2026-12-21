#include "../src/processing_lifecycle.h"

#include <cstdio>
#include <set>

namespace {
  int fail(const char *message) {
    fprintf(stderr, "%s\n", message);
    return 1;
  }
} // namespace

int main() {
  using namespace Mist;

  if (retainDisconnectedSourceTrack(false, false, false, false)) {
    return fail("ordinary non-resumable source tracks must be removed after disconnect");
  }
  if (!retainDisconnectedSourceTrack(true, false, false, false) || !retainDisconnectedSourceTrack(false, true, false, false) ||
      !retainDisconnectedSourceTrack(false, false, true, false) || !retainDisconnectedSourceTrack(false, false, false, true)) {
    return fail("resume, process drain, and raw-HLS sources must retain disconnected tracks");
  }

  // A retained publisher track goes stale when a new session registers a
  // track of its type that is not the retained one (resume did not apply).
  if (!retainedSourceTrackGoesStale(false, false)) {
    return fail("a live track kept after its publisher left must be remembered as stale-able");
  }
  if (retainedSourceTrackGoesStale(true, false) || retainedSourceTrackGoesStale(false, true)) {
    return fail("process-controlled and raw-HLS tracks continue with their producer");
  }
  if (!dropRetainedSourceTrack(0, "video", 8, "video")) {
    return fail("a new video track from the next session must replace the unresumed retained video track");
  }
  if (dropRetainedSourceTrack(1, "audio", 8, "video")) {
    return fail("a retained audio track stays until the next session registers its own audio");
  }
  if (dropRetainedSourceTrack(0, "video", 0, "video")) { return fail("a resumed track is never dropped"); }

  if (!bufferTrackIsDerived(3) || bufferTrackIsDerived(INVALID_TRACK_ID)) {
    return fail("a track with a source track is derived; a published track is not");
  }
  if (bufferReadinessFragments(3, 0, true) != 3) {
    return fail("a buffer whose source is ready is playable while its renditions have no fragments yet");
  }
  if (bufferReadinessFragments(0, 3, true) != 0) { return fail("a buffer whose source is not ready stays unplayable"); }
  if (bufferReadinessFragments(0xFFFFull, 3, false) != 3) {
    return fail("a buffer without source media tracks is judged by all its tracks");
  }

  if (!publisherLeftEndsProcessSession(false, 0)) {
    return fail("a live buffer whose last publisher left must re-resolve processes for the next session");
  }
  if (publisherLeftEndsProcessSession(false, 1)) {
    return fail("a publisher leaving while another still publishes keeps the current session");
  }
  if (publisherLeftEndsProcessSession(true, 0)) {
    return fail("process-controlled buffers keep their process config for their whole life");
  }

  if (processingSourceEofAction(false, false, true, false, true, false) != PROCESSING_EOF_NONE ||
      processingSourceEofAction(true, true, true, false, true, false) != PROCESSING_EOF_NONE ||
      processingSourceEofAction(true, false, false, false, true, false) != PROCESSING_EOF_NONE) {
    return fail("inactive, connected, and never-started streams must not enter EOF handling");
  }
  if (processingSourceEofAction(true, false, true, true, false, false) != PROCESSING_EOF_NONE) {
    return fail("ordinary resumable streams must remain available for source resume");
  }
  if (processingSourceEofAction(true, false, true, false, false, true) != PROCESSING_EOF_WAIT ||
      processingSourceEofAction(true, false, true, true, true, true) != PROCESSING_EOF_WAIT) {
    return fail("active consumers and processors must hold the buffer in WAIT while draining");
  }
  if (processingSourceEofAction(true, false, true, false, true, false) != PROCESSING_EOF_DRAIN ||
      processingSourceEofAction(true, false, true, true, true, false) != PROCESSING_EOF_DRAIN) {
    return fail("completed process-controlled streams must signal drain, including resume feeders");
  }
  if (processingSourceEofAction(true, false, true, false, false, false) != PROCESSING_EOF_STOP) {
    return fail("ordinary non-resumable streams must stop after producer EOF");
  }

  if (processingBufferState(true, true, STRMSTAT_SHUTDOWN, true) != PROCESSING_BUFFER_DRAINING ||
      processingBufferState(false, true, STRMSTAT_SHUTDOWN, true) != PROCESSING_BUFFER_ALIVE ||
      processingBufferState(true, false, STRMSTAT_SHUTDOWN, true) != PROCESSING_BUFFER_ALIVE) {
    return fail("only process-controlled live shutdown drains the buffer for its readers");
  }
  if (processingBufferState(true, true, STRMSTAT_READY, true) != PROCESSING_BUFFER_ALIVE ||
      processingBufferState(true, true, STRMSTAT_WAIT, true) != PROCESSING_BUFFER_ALIVE) {
    return fail("a waiting or ready processing buffer, however busy, is alive");
  }
  if (processingBufferState(true, true, STRMSTAT_OFF, true) != PROCESSING_BUFFER_GONE ||
      processingBufferState(true, true, STRMSTAT_INVALID, true) != PROCESSING_BUFFER_GONE ||
      processingBufferState(true, true, STRMSTAT_BOOT, true) != PROCESSING_BUFFER_GONE ||
      processingBufferState(true, true, STRMSTAT_READY, false) != PROCESSING_BUFFER_GONE ||
      processingBufferState(true, true, STRMSTAT_SHUTDOWN, false) != PROCESSING_BUFFER_GONE) {
    return fail("a processing buffer that exited, was marked invalid, reboots, or whose input process died is gone");
  }
  if (processingBufferState(true, false, STRMSTAT_INVALID, false) != PROCESSING_BUFFER_ALIVE ||
      processingBufferState(false, true, STRMSTAT_OFF, false) != PROCESSING_BUFFER_ALIVE) {
    return fail("the buffer of a stream that is not process-controlled and live is never gone for this check");
  }

  if (!processingInputTrackEnded(true, true, true, false, true) ||
      processingInputTrackEnded(false, true, true, false, true) || processingInputTrackEnded(true, false, true, false, true) ||
      processingInputTrackEnded(true, true, false, false, true) || processingInputTrackEnded(true, true, true, true, true)) {
    return fail("only processors may treat an unclaimed process-controlled track as input EOF");
  }
  if (processingInputTrackEnded(true, true, true, false, false)) {
    return fail("an unclaimed track before source EOF (a producer between instances) has not ended");
  }

  if (!processingTrackProducerEnded(true, true, true, false, false, false) ||
      processingTrackProducerEnded(true, true, true, false, true, false) ||
      !processingTrackProducerEnded(true, true, true, true, true, false) ||
      processingTrackProducerEnded(false, true, true, true, true, false) ||
      processingTrackProducerEnded(true, false, true, true, true, false) ||
      processingTrackProducerEnded(true, true, false, false, false, false) ||
      processingTrackProducerEnded(true, true, true, true, true, true)) {
    return fail("source and derived tracks must wait for their own producer lifecycle before draining");
  }

  if (!processingSelectedProducersEnded(true, true, true, false) ||
      processingSelectedProducersEnded(false, true, true, false) || processingSelectedProducersEnded(true, false, true, false) ||
      processingSelectedProducersEnded(true, true, false, false) || processingSelectedProducersEnded(true, true, true, true)) {
    return fail("recordings may finish only after source EOF and all selected producers have released their tracks");
  }

  if (!waitForLiveLookAhead(true, false, 1000, 1500, 1000) || waitForLiveLookAhead(true, true, 1000, 1500, 1000) ||
      waitForLiveLookAhead(false, false, 1000, 1500, 1000) || waitForLiveLookAhead(true, false, 1000, 2000, 1000)) {
    return fail("lookahead must be bypassed only while draining a process-controlled live stream");
  }

  if (!processingTrackDrained(true, true, true, 1000, 1000, false) || processingTrackDrained(true, false, true, 1000, 1000, false) ||
      processingTrackDrained(true, true, false, 1000, 1000, false) || processingTrackDrained(true, true, true, 1001, 1000, false)) {
    return fail("tracks must drop only after the process-controlled live tail is exhausted");
  }
  // A Thumbs process that wrote nothing after 60000 ms and then its final sprite at 118000 ms on a
  // new page before exiting: at the end of its page the recorder's next packet is that sprite, at
  // 118000 ms, which is still unread on the later page.
  if (processingTrackDrained(true, true, true, 118000, 118000, true)) {
    return fail("a track with a later page is not drained: its final key there is still unread");
  }

  if (simulatedLiveReadaheadMs(false, 7000) != 7000 || simulatedLiveReadaheadMs(true, 7000) != 0) {
    return fail("process-controlled providers must not burst through the ordinary simulated-live readahead window");
  }

  if (!liveClusterTrackReady(2000, 2000, 1000, 1000, true, false) ||
      !liveClusterTrackReady(2000, 0, 2000, 1000, true, false) || !liveClusterTrackReady(2000, 0, 1000, 1000, false, false) ||
      liveClusterTrackReady(2000, 0, 1000, 1000, true, false) || !liveClusterTrackReady(2000, 0, 1000, 1000, true, true)) {
    return fail("EBML cluster readiness must wait for active tracks and release ended tails");
  }

  if (!useLiveEbmlLayout(true, false, false, false) || !useLiveEbmlLayout(false, true, true, true) ||
      useLiveEbmlLayout(false, false, true, true) || useLiveEbmlLayout(false, true, false, true) ||
      useLiveEbmlLayout(false, true, true, false)) {
    return fail("live EBML layout must survive metadata shutdown only for file recordings that started live");
  }

  if (processingRecordingNeedsTrackGate(false, true, true, false) || processingRecordingNeedsTrackGate(true, false, true, false) ||
      processingRecordingNeedsTrackGate(true, true, false, false) || processingRecordingNeedsTrackGate(true, true, true, true) ||
      !processingRecordingNeedsTrackGate(true, true, true, false)) {
    return fail("only active process-controlled file recordings may wait for late output tracks");
  }

  // Header gate over originals: {source EOF, has data} x {video, audio, unselected meta, selected meta}.
  if (!processingOriginalNeededForHeader("video", false, false, false) ||
      !processingOriginalNeededForHeader("audio", false, false, false) ||
      !processingOriginalNeededForHeader("meta", true, false, false)) {
    return fail("before source EOF every gating original is waited for, with or without data");
  }
  if (processingOriginalNeededForHeader("video", false, true, false) ||
      processingOriginalNeededForHeader("audio", true, true, false) ||
      processingOriginalNeededForHeader("meta", true, true, false)) {
    return fail("after source EOF an original without data never gets any and must not hold the header");
  }
  if (!processingOriginalNeededForHeader("video", false, true, true) ||
      !processingOriginalNeededForHeader("audio", false, true, true) ||
      !processingOriginalNeededForHeader("meta", true, true, true)) {
    return fail("after source EOF every gating original with data is still part of the header");
  }
  if (processingOriginalNeededForHeader("meta", false, false, true) || processingOriginalNeededForHeader("meta", false, true, true)) {
    return fail("an unselected original metadata track never gates the header");
  }

  if (!bufferIdleTrackEraseAllowed(false, false) || !bufferIdleTrackEraseAllowed(false, true) ||
      !bufferIdleTrackEraseAllowed(true, false)) {
    return fail("live streams, and processing streams nobody reads, erase idle tracks");
  }
  if (bufferIdleTrackEraseAllowed(true, true)) {
    return fail("a processing stream must keep its idle tracks while readers still drain them");
  }

  if (realtimeTrackSkipReason("video", 0, true, false).empty() || realtimeTrackSkipReason("audio", 0, false, false).empty() ||
      realtimeTrackSkipReason("meta", 0, false, false).empty()) {
    return fail("a declared track without frames is not registered");
  }
  if (realtimeTrackSkipReason("video", 40, true, false).empty()) {
    return fail("a video track without a keyframe is not registered");
  }
  if (realtimeTrackSkipReason("video", 1, true, true).size() || realtimeTrackSkipReason("audio", 1, true, false).size() ||
      realtimeTrackSkipReason("video", 3, false, false).size()) {
    return fail("a one-frame track, audio, and video whose keyframes the index does not record are registered");
  }

  if (!bufferRetiresReplacedOutput(false, true)) {
    return fail("an output replaced by a registered newer track of its key goes at once");
  }
  if (bufferRetiresReplacedOutput(true, true) || bufferRetiresReplacedOutput(false, false) ||
      bufferRetiresReplacedOutput(true, false)) {
    return fail("an output whose producer still writes it, or whose replacement is not registered, stays");
  }

  for (uint8_t state : {STRMSTAT_WAIT, STRMSTAT_READY, STRMSTAT_SHUTDOWN}) {
    if (!processingReaderAttachesBuffer(true, state, true)) {
      return fail("a reader attaches to a living processing buffer that waits, serves, or drains");
    }
    if (processingReaderAttachesBuffer(true, state, false) || processingReaderAttachesBuffer(false, state, true)) {
      return fail("only a living buffer of a process-controlled stream is attached to directly");
    }
  }
  for (uint8_t state : {STRMSTAT_OFF, STRMSTAT_INIT, STRMSTAT_BOOT, STRMSTAT_OFFLINE, STRMSTAT_INVALID}) {
    if (processingReaderAttachesBuffer(true, state, true)) {
      return fail("a processing stream that is off or still booting goes through input startup");
    }
  }

  if (!processingReaderKeepsBufferAlive(true, PROCESSING_EOF_WAIT, true)) {
    return fail("a progressing recorder must keep a processing buffer alive after source EOF");
  }
  if (processingReaderKeepsBufferAlive(true, PROCESSING_EOF_WAIT, false) ||
      processingReaderKeepsBufferAlive(true, PROCESSING_EOF_NONE, true) ||
      processingReaderKeepsBufferAlive(true, PROCESSING_EOF_DRAIN, true) ||
      processingReaderKeepsBufferAlive(false, PROCESSING_EOF_WAIT, true)) {
    return fail("only a progressing recorder of a waiting processing buffer counts as activity");
  }

  if (!processingRecordingCutShort(true, false, true, true)) {
    return fail("a processing recording the buffer ended before it played out must report the buffer as lost");
  }
  if (processingRecordingCutShort(true, true, true, true)) {
    return fail("a processing recording that reached its end keeps its clean reason");
  }
  if (processingRecordingCutShort(true, false, false, true)) {
    return fail("a recording stopped while its buffer stays up (an operator stop) keeps its clean reason");
  }
  if (processingRecordingCutShort(true, false, true, false)) {
    return fail("a recording that failed by itself keeps its own failure reason");
  }
  if (processingRecordingCutShort(false, false, true, true)) {
    return fail("recordings of ordinary streams keep their reason");
  }

  if (processingTrackEndToleranceMs(0) != PROCESSING_TRACK_END_TOLERANCE_MS ||
      processingTrackEndToleranceMs(1000) != PROCESSING_TRACK_END_TOLERANCE_MS || processingTrackEndToleranceMs(6000) != 6000) {
    return fail("a process output track may end one written key interval before its source, and at least the floor");
  }
  if (!processingRecordingTrackCutShort(true, "video", "H264", 3687, 11979, 2000)) {
    return fail("a rendition that ends seconds before its source cuts the processing recording short");
  }
  if (!processingRecordingTrackCutShort(true, "audio", "AAC", 3000, 12010, 2000)) {
    return fail("a transcoded audio track that ends seconds before its source cuts the processing recording short");
  }
  if (processingRecordingTrackCutShort(true, "video", "H264", 11937, 11979, 2000) ||
      processingRecordingTrackCutShort(true, "video", "H264", 9979, 11979, 2000)) {
    return fail("a rendition that ends within the tolerance of its source is complete");
  }
  if (processingRecordingTrackCutShort(false, "video", "H264", 3687, 11979, 2000)) {
    return fail("an original track is the source itself and is not judged against it");
  }
  if (processingRecordingTrackCutShort(true, "video", "JPEG", 3000, 11979, 2000) ||
      processingRecordingTrackCutShort(true, "meta", "JSON", 3000, 11979, 2000) ||
      processingRecordingTrackCutShort(true, "subtitle", "subtitle", 3000, 11979, 2000)) {
    return fail("thumbnail, metadata and subtitle outputs may end anywhere");
  }
  if (processingRecordingTrackCutShort(true, "video", "H264", 12000, 11979, 2000)) {
    return fail("a rendition that ends after its source is complete");
  }

  if (!seekWaitsForTrack(true, true, false, 1000, 2000)) {
    return fail("a live seek waits for a claimed track to reach the position");
  }
  if (seekWaitsForTrack(true, false, false, 1000, 2000)) {
    return fail("a live seek must not wait for an unclaimed track nobody comes back for: nothing can arrive");
  }
  if (!seekWaitsForTrack(true, false, true, 1000, 2000)) {
    return fail("a live seek waits for a track kept for its returning producer or publisher");
  }
  if (seekWaitsForTrack(false, true, false, 1000, 2000) || seekWaitsForTrack(true, true, false, 2000, 2000)) {
    return fail("a seek waits only on a live track that has not reached the position");
  }

  if (!boundedReadTrackExhausted(true, true, false, false, 1000, 2000)) {
    return fail("a bounded read ends an unclaimed track whose data stops before the stop position");
  }
  if (boundedReadTrackExhausted(true, true, true, false, 1000, 2000)) {
    return fail("a bounded read keeps waiting for a claimed track");
  }
  if (boundedReadTrackExhausted(true, true, false, true, 1000, 2000)) {
    return fail(
      "a bounded read (a scheduled live recording) waits for a publisher or process within its resume window");
  }
  if (boundedReadTrackExhausted(false, true, false, false, 1000, 2000)) {
    return fail("an unbounded read (a viewer or DVR) keeps waiting for an unclaimed track");
  }
  if (boundedReadTrackExhausted(true, true, false, false, 2000, 2000) ||
      boundedReadTrackExhausted(true, false, false, false, 1000, 2000)) {
    return fail("a track that reached the stop position, or a VoD track, ends by the usual rules");
  }

  if (!processingOriginalGatesHeader("video", false) || !processingOriginalGatesHeader("audio", false)) {
    return fail("every original video and audio track must have data before a processing recording header");
  }
  if (processingOriginalGatesHeader("meta", false)) {
    return fail(
      "an unselected original metadata track, which can stay empty for a whole stream, must not hold the header");
  }
  if (!processingOriginalGatesHeader("meta", true)) {
    return fail("a selected original metadata track must have data before the header");
  }

  if (!processingRecordingSkipsLateOriginal(true, true, true, false, "meta") ||
      !processingRecordingSkipsLateOriginal(true, true, true, false, "subtitle")) {
    return fail("an original metadata track that gets data after the recording header must stay out of that recording");
  }
  if (processingRecordingSkipsLateOriginal(true, true, true, false, "video") ||
      processingRecordingSkipsLateOriginal(true, true, true, false, "audio")) {
    return fail("original video and audio joining after the header must reach the producer-replacement path");
  }
  if (processingRecordingSkipsLateOriginal(true, true, true, true, "meta")) {
    return fail("process output tracks joining after the header must keep their usual selection");
  }
  if (processingRecordingSkipsLateOriginal(true, true, false, false, "meta")) {
    return fail("an original metadata track selected before the header is declared by it");
  }
  if (processingRecordingSkipsLateOriginal(true, false, true, false, "meta") ||
      processingRecordingSkipsLateOriginal(false, true, true, false, "meta")) {
    return fail("live outputs and recordings that are not process-controlled keep their usual selection");
  }

  {
    // Track 0 is the original video; tracks 1 and 2 are the two expected
    // process outputs. The selection takes every track with data, and
    // track 2's first packet lands while it runs.
    std::set<size_t> withData = {0, 1};
    std::set<size_t> selected;
    size_t landsDuringSelection = 2;
    const auto select = [&]() {
      selected = withData;
      if (landsDuringSelection != INVALID_TRACK_ID) {
        withData.insert(landsDuringSelection);
        landsDuringSelection = INVALID_TRACK_ID;
      }
    };
    const auto poll = [&]() {
      const std::set<size_t> snapshot = processingRecordingSnapshotThenSelect([&]() { return withData; }, select);
      size_t readyOutputs = 0;
      for (const size_t track : snapshot) {
        if (track != 0) { ++readyOutputs; }
      }
      size_t selectedOutputs = 0;
      size_t readySelectedOutputs = 0;
      for (const size_t track : selected) {
        if (track == 0) { continue; }
        ++selectedOutputs;
        if (snapshot.count(track)) { ++readySelectedOutputs; }
      }
      const size_t readyOriginals = snapshot.count(0);
      return processingRecordingTrackCountsReady(true, 2, readyOutputs, 1, readyOriginals, selectedOutputs, readySelectedOutputs);
    };
    if (poll()) {
      return fail("a process output whose first packet lands during the selection must not complete the recording "
                  "header's count while it is unselected");
    }
    if (!poll() || !selected.count(2)) {
      return fail("the next header check must release with the late process output selected");
    }
  }

  if (processingRecordingTrackCountsReady(true, 2, 2, 0, 0, 0, 0)) {
    return fail(
      "an audio-only recorder must not write an empty header when expected output tracks exist but none are selected");
  }
  if (processingRecordingTrackCountsReady(false, 0, 0, 0, 0, 0, 0)) {
    return fail("a process-controlled recording must remain gated during the unresolved boot window");
  }
  if (processingRecordingTrackCountsReady(true, 2, 1, 1, 1, 1, 1)) {
    return fail("all process-authored outputs must exist before a recording header is written");
  }
  if (processingRecordingTrackCountsReady(true, 2, 2, 2, 1, 1, 1)) {
    return fail("every original track must contain data before recording starts");
  }
  if (processingRecordingTrackCountsReady(true, 2, 2, 1, 1, 2, 1)) {
    return fail("every selected processing track must contain data before recording starts");
  }
  if (!processingRecordingTrackCountsReady(true, 2, 2, 1, 1, 1, 1) ||
      !processingRecordingTrackCountsReady(true, 2, 3, 1, 1, 1, 1)) {
    return fail("recording may start once the published contract and selected track set are both ready");
  }
  if (!processingRecordingTrackCountsReady(true, 3, 3, 1, 1, 0, 0)) {
    return fail("a narrow output selection must still wait for every process-authored stream track");
  }

  if (!waitForProcessingRecordingHeader(false, true, false) || waitForProcessingRecordingHeader(true, true, false) ||
      waitForProcessingRecordingHeader(false, false, false) || waitForProcessingRecordingHeader(false, true, true)) {
    return fail("initial seek and header must wait only while an active first header lacks its complete track set");
  }

  {
    // The gate runs once per output loop iteration: before the header every one runs the whole
    // check, after it a recording writing one packet per millisecond reselects only once per
    // interval and never rebuilds the header's track counts.
    for (uint64_t now = 1000; now < 1100; ++now) {
      if (processingRecordingGateWork(false, now, now - 1) != PROCESSING_GATE_HEADER) {
        return fail("every poll before the recording header must run the whole header check");
      }
    }
    if (processingRecordingGateWork(true, 5000, 0) != PROCESSING_GATE_RESELECT) {
      return fail("a recording that wrote its header must reselect on its first poll");
    }
    size_t reselects = 0;
    size_t headerChecks = 0;
    uint64_t last = 0;
    const uint64_t start = 5000;
    const uint64_t packets = 10 * PROCESSING_RECORDING_RESELECT_MS;
    for (uint64_t now = start; now < start + packets; ++now) {
      const ProcessingRecordingGateWork work = processingRecordingGateWork(true, now, last);
      if (work == PROCESSING_GATE_HEADER) { ++headerChecks; }
      if (work == PROCESSING_GATE_RESELECT) {
        ++reselects;
        last = now;
      }
    }
    if (headerChecks) { return fail("a recording that wrote its header must not rebuild the header's track counts"); }
    if (reselects != packets / PROCESSING_RECORDING_RESELECT_MS) {
      fprintf(stderr, "%zu reselections over %" PRIu64 " packets in %" PRIu64 " ms\n", reselects, packets, packets);
      return fail("a recording that wrote its header must reselect once per reselect interval, not per packet");
    }
    if (processingRecordingGateWork(true, 4000, 5000) != PROCESSING_GATE_RESELECT) {
      return fail("a clock that went backwards must not suppress the reselection");
    }
  }

  {
    ProcessingRecordingWaitLog waitLog;
    if (!waitLog.shouldLog("0/1 0/2", 1000)) { return fail("a recording-header wait must be logged when it starts"); }
    for (uint64_t now = 1100; now < 1000 + PROCESSING_RECORDING_WAIT_LOG_REPEAT_MS; now += 100) {
      if (waitLog.shouldLog("0/1 0/2", now)) {
        return fail("an unchanged recording-header wait polled every loop iteration must not be logged again");
      }
    }
    if (!waitLog.shouldLog("0/1 0/2", 1000 + PROCESSING_RECORDING_WAIT_LOG_REPEAT_MS)) {
      return fail("an unchanged recording-header wait must be logged again after the repeat interval");
    }
    if (!waitLog.shouldLog("1/1 0/2", 1000 + PROCESSING_RECORDING_WAIT_LOG_REPEAT_MS + 100)) {
      return fail("a recording-header wait whose counts change must be logged immediately");
    }
    if (waitLog.shouldLog("1/1 0/2", 1000 + PROCESSING_RECORDING_WAIT_LOG_REPEAT_MS + 200)) {
      return fail("a recording-header wait must not be logged again right after its counts changed");
    }
    if (!waitLog.shouldLog("1/1 0/2", 500)) {
      return fail("a clock that went backwards must not suppress the recording-header wait log");
    }
    waitLog.clear();
    if (!waitLog.shouldLog("1/1 0/2", 600)) {
      return fail("a new recording-header wait after the previous one ended must be logged when it starts");
    }
  }

  return 0;
}
