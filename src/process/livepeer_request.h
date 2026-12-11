#pragma once

#include <mist/json.h>

#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <string>

namespace Mist {

  static const uint32_t LIVEPEER_MAX_CONSECUTIVE_REJECTIONS = 5;

  inline bool livepeerFatalUploadStatus(uint32_t status) {
    return status == 401 || status == 403;
  }

  inline bool livepeerShouldFallback(uint32_t consecutiveRejections) {
    return consecutiveRejections >= LIVEPEER_MAX_CONSECUTIVE_REJECTIONS;
  }

  enum class LivepeerRejectionStep { SwitchBroadcaster, RejectSegment };

  /// What to do after a broadcaster rejected a segment (422): try one other broadcaster, or give
  /// the segment up once one already rejected it too. A gateway answers 422 only for a segment
  /// that is itself at fault (orchestrator failures and a spent budget are 503), so the same
  /// broadcaster never gets the segment again; it would only find the segment already inserted.
  inline LivepeerRejectionStep livepeerRejectionStep(bool alreadySwitched) {
    return alreadySwitched ? LivepeerRejectionStep::RejectSegment : LivepeerRejectionStep::SwitchBroadcaster;
  }

  /// A live stream can skip a segment it cannot transcode; a VOD processing
  /// job cannot, because the gap would become a permanent hole in the asset.
  /// It stops Livepeer instead so the local fallback transcodes the whole
  /// source.
  inline bool livepeerRejectedSegmentStopsJob(const JSON::Value & options, const std::string & streamName) {
    if (options.isMember("workload") && options["workload"].isString() && options["workload"].asString() == "vod") {
      return true;
    }
    return streamName.compare(0, 11, "processing+") == 0;
  }

  enum class LivepeerSwitchOutcome { Switched, AlreadySwitched, NoAlternative };

  /// Moves the shared broadcaster `current` off `failedAddr`, the broadcaster
  /// one upload thread just failed a segment on. `failedHere` holds every
  /// broadcaster that segment already failed on. Upload threads share
  /// `current` and call this under one lock: when another thread already
  /// moved `current` to a broadcaster this segment has not failed on, that
  /// choice stands. Otherwise a broadcaster outside `failedHere` (and other
  /// than `failedAddr`) is picked from `candidates` using `pick`; when none is
  /// left, `current` stays as it is.
  inline LivepeerSwitchOutcome livepeerSwitchBroadcaster(std::string & current, const std::string & failedAddr,
                                                         const std::set<std::string> & failedHere,
                                                         const std::set<std::string> & candidates, size_t pick) {
    if (!current.empty() && current != failedAddr && !failedHere.count(current)) {
      return LivepeerSwitchOutcome::AlreadySwitched;
    }
    std::set<std::string> valid;
    for (std::set<std::string>::const_iterator it = candidates.begin(); it != candidates.end(); ++it) {
      if (*it != failedAddr && !failedHere.count(*it)) { valid.insert(*it); }
    }
    if (valid.empty()) { return LivepeerSwitchOutcome::NoAlternative; }
    std::set<std::string>::const_iterator it = valid.begin();
    for (size_t r = pick % valid.size(); r; --r) { ++it; }
    current = *it;
    return LivepeerSwitchOutcome::Switched;
  }

  inline bool livepeerShouldRetryCurrentBroadcaster(bool postSucceeded, bool requestWasSent) {
    return !postSucceeded && requestWasSent;
  }

  /// Largest deadlineMs the gateway accepts.
  static const uint64_t LIVEPEER_MAX_DEADLINE_MS = 3600000;

  /// Extra budget of a segment that starts this process's session on a gateway: the gateway
  /// registers the stream and an orchestrator sets the session up before the segment's own
  /// transcode. The gateway gives the same segment the same allowance (its session setup
  /// allowance), so this process waits as long as the gateway works on it.
  static const uint64_t LIVEPEER_SESSION_SETUP_ALLOWANCE_MS = 2000;

  /// The minimum speed a segment's budget holds the gateway to, or 0: a configured deadline_ms
  /// with a positive min_speed gives every segment at least the time that speed needs, so a
  /// budget it spends without a result shows the job's orchestrators ran below that speed.
  inline double livepeerBudgetMinSpeed(const JSON::Value & options) {
    int64_t configured = options.isMember("deadline_ms") ? options["deadline_ms"].asInt() : 0;
    double minSpeed = options.isMember("min_speed") ? options["min_speed"].asDouble() : 0;
    return configured > 0 && minSpeed > 0 ? minSpeed : 0;
  }

  /// The gateway's total budget for one segment, from its receipt of the
  /// upload to the end of the response, sent as deadlineMs on every upload. A
  /// configured deadline_ms (VOD) applies, but never below what the job's
  /// min_speed accepts: the segment duration at that speed plus one second, for
  /// this segment and each of the job's segmentsAhead that the gateway's session
  /// still works on before it. Live gets the segment duration plus one second. A
  /// segment that starts the session on its gateway (livepeerSegmentStartsSession)
  /// gets LIVEPEER_SESSION_SETUP_ALLOWANCE_MS on top.
  inline uint64_t livepeerSegmentDeadlineMs(const JSON::Value & options, uint64_t segmentDurationMs, bool startsSession,
                                            uint32_t segmentsAhead = 0) {
    int64_t configured = options.isMember("deadline_ms") ? options["deadline_ms"].asInt() : 0;
    uint64_t deadlineMs = configured > 0 ? (uint64_t)configured : segmentDurationMs + 1000;
    double minSpeed = livepeerBudgetMinSpeed(options);
    if (minSpeed > 0) {
      double atMinSpeed = ((double)segmentDurationMs / minSpeed + 1000) * (1 + (double)segmentsAhead);
      if (atMinSpeed > (double)LIVEPEER_MAX_DEADLINE_MS) { atMinSpeed = (double)LIVEPEER_MAX_DEADLINE_MS; }
      if ((uint64_t)atMinSpeed > deadlineMs) { deadlineMs = (uint64_t)atMinSpeed; }
    }
    if (startsSession) { deadlineMs += LIVEPEER_SESSION_SETUP_ALLOWANCE_MS; }
    return deadlineMs < LIVEPEER_MAX_DEADLINE_MS ? deadlineMs : LIVEPEER_MAX_DEADLINE_MS;
  }

  // A source at EOF can still have every resend left for each queued segment.
  // Serial accounting also covers a slow uploader while another is idle.
  inline uint64_t livepeerDrainBudgetMs(const JSON::Value & options, uint64_t segmentDurationMs, size_t pendingSegments) {
    const uint64_t oneAttempt = livepeerSegmentDeadlineMs(options, segmentDurationMs, true) + 1000;
    const uint64_t remaining = oneAttempt * LIVEPEER_MAX_CONSECUTIVE_REJECTIONS * pendingSegments + 10000;
    return remaining > 60000 ? remaining : 60000;
  }

  /// Whether segment keyNo, sent to the broadcaster at addr, starts this process's session
  /// there: it is the first segment this process sends that broadcaster. `sessionStarts` holds,
  /// per broadcaster, the segment that started the session; the first call for a broadcaster
  /// claims it for keyNo. Re-sends of that segment to the same broadcaster start it as well.
  /// Segment 0 starts the session on the broadcaster a process begins with, and the first
  /// segment sent to a broadcaster after switching to it starts the session there.
  inline bool livepeerSegmentStartsSession(std::map<std::string, uint64_t> & sessionStarts, const std::string & addr, uint64_t keyNo) {
    std::map<std::string, uint64_t>::iterator it = sessionStarts.find(addr);
    if (it == sessionStarts.end()) {
      sessionStarts[addr] = keyNo;
      return true;
    }
    return it->second == keyNo;
  }

  /// The gateway answers within its deadline, so the upload socket waits one
  /// second longer (whole seconds, rounded up).
  inline uint64_t livepeerSocketTimeoutSeconds(uint64_t deadlineMs) {
    return (deadlineMs + 1000 + 999) / 1000;
  }

  /// One attempt per upload request: the downloader never re-POSTs on its own
  /// and cancels in-flight work; the upload loop decides every re-send.
  static const uint32_t LIVEPEER_DOWNLOADER_RETRY_COUNT = 1;

  /// A 503 means the gateway had no result for the segment yet; its work goes
  /// on until the deadline and a re-POST of the same segment joins it. The
  /// gateway's deadline starts once it has read the whole upload, so the
  /// budget counts from bodySentMs, when the first upload's body was written;
  /// a slow upload does not use it up. The upload itself may take as long as
  /// the budget again: past twice the budget from firstSendMs the segment is
  /// spent however late its body arrived, so it cannot hold up live segments.
  /// Without a written body (bodySentMs 0) the budget counts from firstSendMs.
  inline bool livepeerSegmentBudgetSpent(uint64_t nowMs, uint64_t firstSendMs, uint64_t bodySentMs, uint64_t deadlineMs) {
    if (nowMs - firstSendMs >= 2 * deadlineMs) { return true; }
    return nowMs - (bodySentMs ? bodySentMs : firstSendMs) >= deadlineMs;
  }

  enum class LivepeerBudgetMissStep { SkipSegment, ResendSegment, Fallback };

  /// What to do with a segment whose budget was spent without a result.
  /// `consecutiveMisses` counts it and the misses since the last delivered
  /// segment. Every job falls back once the gateway missed as many
  /// consecutive budgets as it may reject segments. Before that, a live stream
  /// skips the segment, as it does a rejected one; a VOD job cannot leave the
  /// hole, and since its source stays available it sends the same segment
  /// again with a new budget.
  inline LivepeerBudgetMissStep
    livepeerBudgetMissStep(const JSON::Value & options, const std::string & streamName, uint32_t consecutiveMisses) {
    if (livepeerShouldFallback(consecutiveMisses)) { return LivepeerBudgetMissStep::Fallback; }
    if (livepeerRejectedSegmentStopsJob(options, streamName)) { return LivepeerBudgetMissStep::ResendSegment; }
    return LivepeerBudgetMissStep::SkipSegment;
  }

  /// Seconds the session warm-up waits for the gateway's answer. The gateway answers a warm-up
  /// before it does the work.
  static const uint32_t LIVEPEER_SESSION_WARMUP_TIMEOUT_S = 2;

  /// Whether this job sends the session warm-up: the stream's first keyframe, posted to the
  /// gateway's /live/<id>/session so it sets the orchestrator session up while segment 0 is still
  /// being read. Only a live stream needs it (a VOD job's budget absorbs the setup), and only a
  /// gateway configured through hardcoded_broadcasters offers the endpoint; the hosted Livepeer
  /// API (access_token) does not.
  inline bool livepeerSessionWarmupWanted(const JSON::Value & options, const std::string & streamName) {
    if (options.isMember("access_token") && options["access_token"].isString() && options["access_token"]) {
      return false;
    }
    return !livepeerRejectedSegmentStopsJob(options, streamName);
  }

  /// The deadlineMs the warm-up carries: only a configured deadline_ms. Without an auth webhook
  /// the gateway takes the deadline of the stream's first request as the stream's deadline, and a
  /// live segment's own deadline depends on its duration, which the warm-up does not know.
  inline uint64_t livepeerSessionWarmupDeadlineMs(const JSON::Value & options) {
    int64_t configured = options.isMember("deadline_ms") ? options["deadline_ms"].asInt() : 0;
    if (configured <= 0) { return 0; }
    return (uint64_t)configured < LIVEPEER_MAX_DEADLINE_MS ? (uint64_t)configured : LIVEPEER_MAX_DEADLINE_MS;
  }

  /// The duration of the warm-up keyframe in ms: one frame at fpks (frames per 1000 s), or 40 ms
  /// (one frame at 25 fps) when the frame rate is unknown.
  inline uint64_t livepeerSessionWarmupFrameMs(uint64_t fpks) {
    if (!fpks) { return 40; }
    uint64_t ms = (1000000 + fpks / 2) / fpks;
    return ms ? ms : 1;
  }

  /// The source frame rate the warm-up reports in Content-Frame-Rate, in frames per second with
  /// three decimals, or empty when unknown. The gateway cannot probe it from a single frame, and
  /// the stream it registers is checked against the job's profiles at that rate.
  inline std::string livepeerSessionWarmupFrameRate(uint64_t fpks) {
    if (!fpks) { return ""; }
    char rate[32];
    snprintf(rate, sizeof(rate), "%" PRIu64 ".%03" PRIu64, fpks / 1000, fpks % 1000);
    return rate;
  }

  /// The profile names a comma-separated list (MIST_RENDITION_DROPPED) names.
  inline std::set<std::string> livepeerDroppedOutputs(const std::string & list) {
    std::set<std::string> names;
    size_t start = 0;
    while (start < list.size()) {
      size_t end = list.find(',', start);
      if (end == std::string::npos) { end = list.size(); }
      if (end > start) { names.insert(list.substr(start, end - start)); }
      start = end + 1;
    }
    return names;
  }

  /// Gives a profile without its own frame rate the source's: sourceFpks (frames per 1000 s) when
  /// the track's rate is known, otherwise fps 0. The gateway's transcoder adds no fps filter for
  /// fps 0 and keeps the source timing, and the auth webhook resolves it to the rate the gateway
  /// measured; any fixed guess would resample the renditions and differ from that rate.
  inline void livepeerApplyProfileFps(JSON::Value & profile, uint64_t sourceFpks) {
    if (profile.isMember("fps") && profile["fps"].asDouble() != 0.0) { return; }
    if (!sourceFpks) {
      profile["fps"] = 0;
      profile.removeMember("fpsDen");
      return;
    }
    profile["fps"] = sourceFpks;
    profile["fpsDen"] = 1000;
  }

  inline JSON::Value buildLivepeerTranscodeConfiguration(const JSON::Value & options, uint64_t deadlineMs) {
    JSON::Value configuration;
    configuration["profiles"] = options["target_profiles"];
    // The gateway decodes profiles strictly; the rendition selectors are Mist's own.
    jsonForEach (configuration["profiles"], profile) {
      profile->removeMember("track_inhibit");
      profile->removeMember("track_retain");
    }
    if (options.isMember("workload") && options["workload"].isString()) {
      configuration["workload"] = options["workload"];
    }
    if (deadlineMs > 0) { configuration["deadlineMs"] = deadlineMs; }
    if (options.isMember("min_speed")) { configuration["minSpeed"] = options["min_speed"]; }
    if (options.isMember("job_token") && options["job_token"].isString()) {
      configuration["jobToken"] = options["job_token"];
    }
    return configuration;
  }

} // namespace Mist
