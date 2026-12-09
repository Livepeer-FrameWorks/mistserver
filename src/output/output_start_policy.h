#pragma once

#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/triggers.h>

#include <string>

namespace Mist {
  enum PlayRewriteOutcome {
    PLAY_REWRITE_UNCHANGED,
    PLAY_REWRITE_CHANGED,
    PLAY_REWRITE_DENIED,
    PLAY_REWRITE_UNAVAILABLE
  };

  class PlayRewriteGate {
    public:
      PlayRewriteGate() : handled(false), unavailable_(false) {}

      bool unavailable() const { return unavailable_; }
      void markUnavailable() { unavailable_ = true; }

      bool begin(bool enabled) {
        if (!enabled || handled) { return false; }
        handled = true;
        return true;
      }

    private:
      bool handled;
      bool unavailable_;
  };

  inline std::string playRewriteTarget(const std::string & current, const Triggers::Result & result) {
    if (result.action == Triggers::ACT_DENY) { return ""; }
    if (result.action == Triggers::ACT_KEEP || result.action == Triggers::ACT_CONFIGURED) { return current; }
    return result.response;
  }

  inline bool statusAllowsFallback(bool startAttemptWasOffline, const std::string & original, const std::string & current) {
    return !startAttemptWasOffline && original == current;
  }

  inline uint8_t effectiveStatus(uint8_t observed, bool startAttemptWasOffline) {
    return startAttemptWasOffline ? STRMSTAT_OFFLINE : observed;
  }

  /// Bound on how long an output waits for a booting buffer: first for its
  /// meta page, then for playable tracks.
  static const uint64_t OUTPUT_BUFFER_BOOT_WAIT_MS = 45000;

  /// The buffer creates its meta page some time after it takes the input lock.
  /// An output that reached a starting stream keeps polling for that page
  /// while the stream is alive or still booting, instead of giving up after a
  /// burst of immediate retries and never reaching the booting-buffer wait.
  inline bool outputWaitsForMetaPage(bool hasMeta, bool streamAlive, uint8_t streamStatus, uint64_t waitedMs) {
    if (hasMeta || waitedMs >= OUTPUT_BUFFER_BOOT_WAIT_MS) { return false; }
    return streamAlive || streamStatus == STRMSTAT_INIT || streamStatus == STRMSTAT_BOOT || streamStatus == STRMSTAT_WAIT;
  }

  /// An output whose metadata could not be read after it joined an input that was already running
  /// asks for the stream once more when that input has gone: the input stopped (for inactivity)
  /// while the output joined it, and the next input serves the output. An input this output
  /// started itself, or one still running, gets no second attempt.
  inline bool outputRejoinsStoppedInput(bool joinedRunningInput, bool streamAlive, bool retrying) {
    return joinedRunningInput && !streamAlive && !retrying;
  }

  /// Which tracks a push may select. A ladder hides the originals it replaces from viewers and
  /// ordinary pushes. A restream that may send the original video sees those as well, but not an
  /// original a process hides on purpose (source_mask).
  inline uint8_t outputPushTrackMask(const std::string & videoMode) {
    if (videoMode == "restream_auto" || videoMode == "restream_source") {
      return TRACK_VALID_EXT_PUSH | TRACK_VALID_EXT_RESTREAM;
    }
    return TRACK_VALID_EXT_PUSH;
  }

  /// How long a booting input may make no progress before its viewers stop waiting for it.
  static const uint64_t OUTPUT_INPUT_BOOT_STALL_MS = 60000;

  /// startInput returns once the input holds its lock, which it takes before it reads its source.
  /// Until the input is ready its metadata holds only part of the file and it accepts no readers,
  /// so a viewer waits for as long as the input keeps making progress. An input that has its lock
  /// but has not published a status yet (OFF) is starting too.
  inline bool outputWaitsForInputBoot(bool streamAlive, uint8_t streamStatus, uint64_t sinceProgressMs) {
    if (!streamAlive || sinceProgressMs >= OUTPUT_INPUT_BOOT_STALL_MS) { return false; }
    return streamStatus == STRMSTAT_OFF || streamStatus == STRMSTAT_INIT || streamStatus == STRMSTAT_BOOT;
  }

  /// A buffer that is still booting can expose its meta page before any track
  /// is valid or the meta is marked live; an output attached in that window
  /// would select nothing and end at once, so it waits for the buffer as well.
  /// That includes READY: an input marks the stream READY when it starts
  /// serving, before the buffer holds any valid track.
  /// Processing readers attach to a waiting buffer on purpose and never wait.
  inline bool outputWaitsForBootingBuffer(uint8_t streamStatus, size_t validTracks, bool processingReader) {
    if (processingReader || validTracks) { return false; }
    return streamStatus == STRMSTAT_INIT || streamStatus == STRMSTAT_BOOT || streamStatus == STRMSTAT_WAIT ||
      streamStatus == STRMSTAT_READY;
  }
} // namespace Mist
