#pragma once

#include <mist/defines.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Mist {
  /// One track of a holding reader of a process-controlled stream: where that reader is on it.
  struct FeedHoldTrack {
      uint8_t reader; ///< the tracks of one holding reader share this number
      bool process; ///< a process produces the track
      size_t track;
      uint64_t readerMs;
  };

  /// Where the writers of the feed of a process-controlled stream (a pipe input, a push) stop
  /// reading their source. The buffer pauses the feed once the source leads a holding reader by the
  /// hold threshold on every track of it that counts (see holdingReadersLeadMs): a source track
  /// counts while the reader has data ahead on it, a process output always. It publishes the
  /// threshold and the position of each holding reader on each of its tracks with every scan of
  /// its readers, so a writer stops within one read at the point the buffer would pause the feed,
  /// with its own and the stream's newest data, instead of reading on through what its sender
  /// queued until the next scan. That holds whatever the offset between the tracks of its sender:
  /// a sender that sends a file track by track has a trailing track that reaches the hold well
  /// after the leading one, and as the reader needs its data, the writer reads on until both did.
  struct FeedHolds {
      uint64_t thresholdMs = 0; ///< 0 when nothing holds the feed
      std::vector<FeedHoldTrack> tracks; ///< the tracks of one reader are adjacent

      /// Whether the source reached the point the buffer pauses the feed at for any holding reader.
      /// trackMs(track, ms) gives the newest time of a track, for the tracks of the writer how far
      /// it read its source, and returns false for a track it does not know. A source track it
      /// does not know or that has no data ahead of the reader (it ended, or gets data only now
      /// and then) does not count, as the buffer skips it. A process output it does not know is
      /// one the reader waits on.
      template<typename TrackMs> bool reached(TrackMs trackMs) const {
        if (!thresholdMs) { return false; }
        for (size_t first = 0; first < tracks.size();) {
          size_t end = first;
          bool counted = false;
          bool all = true;
          for (; end < tracks.size() && tracks[end].reader == tracks[first].reader; ++end) {
            const FeedHoldTrack & t = tracks[end];
            uint64_t ms = 0;
            if (!trackMs(t.track, ms)) {
              if (t.process) { all = false; }
              continue;
            }
            if (ms <= t.readerMs && !t.process) { continue; }
            counted = true;
            if (ms < t.readerMs + thresholdMs) { all = false; }
          }
          if (counted && all) { return true; }
          first = end;
        }
        return false;
      }

      /// Packs one track into a table entry: reader in the top 4 bits, the process flag, the track
      /// plus one in 11 bits, and the reader position in the low 48 bits; 0 is an empty entry.
      static bool pack(const FeedHoldTrack & t, uint64_t & entry) {
        if (t.reader > 15 || t.track >= 2047 || t.readerMs >= (1ull << 48)) { return false; }
        entry = ((uint64_t)t.reader << 60) | ((uint64_t)t.process << 59) | ((uint64_t)(t.track + 1) << 48) | t.readerMs;
        return true;
      }

      /// Writes what fits on the page; false when the page is too short to hold any of it. The
      /// buffer only adds the tracks of readers that fit as a whole and that pack.
      bool write(char *page, size_t length) const {
        if (!page || length < STRMSTATE_PAGE_LEN) { return false; }
        for (size_t i = 0; i < STRMSTATE_PROCESS_FEED_HOLDS_COUNT; ++i) {
          uint64_t entry = 0;
          if (i < tracks.size() && !pack(tracks[i], entry)) { entry = 0; }
          memcpy(page + STRMSTATE_PROCESS_FEED_HOLDS_OFFSET + 8 * i, &entry, sizeof(entry));
        }
        memcpy(page + STRMSTATE_PROCESS_FEED_HOLD_MS_OFFSET, &thresholdMs, sizeof(thresholdMs));
        return true;
      }

      /// Reads the page; false, with nothing holding, when it is too short to carry the holds.
      bool read(const char *page, size_t length) {
        thresholdMs = 0;
        tracks.clear();
        if (!page || length < STRMSTATE_PAGE_LEN) { return false; }
        memcpy(&thresholdMs, page + STRMSTATE_PROCESS_FEED_HOLD_MS_OFFSET, sizeof(thresholdMs));
        for (size_t i = 0; i < STRMSTATE_PROCESS_FEED_HOLDS_COUNT; ++i) {
          uint64_t entry;
          memcpy(&entry, page + STRMSTATE_PROCESS_FEED_HOLDS_OFFSET + 8 * i, sizeof(entry));
          if (!entry) { break; }
          FeedHoldTrack t;
          t.reader = (uint8_t)(entry >> 60);
          t.process = (entry >> 59) & 1;
          t.track = (size_t)((entry >> 48) & 0x7FF) - 1;
          t.readerMs = entry & ((1ull << 48) - 1);
          tracks.push_back(t);
        }
        return true;
      }
  };

  struct ProcessStreamStateTick {
      uint64_t effectiveSpeed = 0;
      bool hardSlow = false;
      bool regularSlow = false;
      bool ramped = false;
      bool lockout = false;
      bool staleHold = false;
      bool warmup = false;
      bool sourceLimited = false;
      bool processorLimited = false;
      bool nodeLimited = false;
      uint32_t inputSpeedQ16 = 0;
      uint32_t outputSpeedQ16 = 0;
      uint32_t capacitySpeedQ16 = 0;
  };

  /// Process lifecycle and rate-controller diagnostics carried in
  /// SHM_STREAM_STATE. Status and startup bytes remain owned by InputBuffer.
  struct ProcessStreamState {
      bool sourceEof = false;
      bool processProducersFinished = false;
      uint8_t frameRefused = FRAME_REFUSED_NONE; ///< why a frame is missing from the stream
      uint32_t frameRefusedSec = 0; ///< media second of the newest refused frame, plus one; 0 if none
      uint32_t ticks = 0;
      uint32_t speedMin = 0;
      uint32_t speedMax = 0;
      uint32_t hardSlowTicks = 0;
      uint32_t regularSlowTicks = 0;
      uint32_t rampUps = 0;
      uint32_t lockoutTicks = 0;
      uint32_t staleHoldTicks = 0;
      uint64_t speedSum = 0;
      uint32_t warmupTicks = 0;
      uint32_t sourceLimitedTicks = 0;
      uint32_t processorLimitedTicks = 0;
      uint32_t nodeLimitedTicks = 0;
      uint32_t capacitySamples = 0;
      uint64_t inputSpeedSumQ16 = 0;
      uint64_t outputSpeedSumQ16 = 0;
      uint64_t capacitySpeedSumQ16 = 0;

      void recordTick(const ProcessStreamStateTick & tick) {
        ++ticks;
        speedSum += tick.effectiveSpeed;
        if (!speedMin || tick.effectiveSpeed < speedMin) { speedMin = tick.effectiveSpeed; }
        if (tick.effectiveSpeed > speedMax) { speedMax = tick.effectiveSpeed; }
        if (tick.hardSlow) { ++hardSlowTicks; }
        if (tick.regularSlow) { ++regularSlowTicks; }
        if (tick.ramped) { ++rampUps; }
        if (tick.lockout) { ++lockoutTicks; }
        if (tick.staleHold) { ++staleHoldTicks; }
        if (tick.warmup) { ++warmupTicks; }
        if (tick.sourceLimited) { ++sourceLimitedTicks; }
        if (tick.processorLimited) { ++processorLimitedTicks; }
        if (tick.nodeLimited) { ++nodeLimitedTicks; }
        inputSpeedSumQ16 += tick.inputSpeedQ16;
        outputSpeedSumQ16 += tick.outputSpeedQ16;
        if (tick.capacitySpeedQ16) {
          capacitySpeedSumQ16 += tick.capacitySpeedQ16;
          ++capacitySamples;
        }
      }

      bool read(const char *page, size_t length) {
        if (!page || length < STRMSTATE_PAGE_LEN) { return false; }
        sourceEof = page[STRMSTATE_PROCESS_SOURCE_EOF_OFFSET];
        processProducersFinished = page[STRMSTATE_PROCESS_PRODUCERS_FINISHED_OFFSET];
        frameRefused = page[STRMSTATE_FRAME_REFUSED_OFFSET];
        copyFrom(page, STRMSTATE_FRAME_REFUSED_SEC_OFFSET, frameRefusedSec);
        copyFrom(page, STRMSTATE_SPEED_TICKS_OFFSET, ticks);
        copyFrom(page, STRMSTATE_SPEED_MIN_OFFSET, speedMin);
        copyFrom(page, STRMSTATE_SPEED_MAX_OFFSET, speedMax);
        copyFrom(page, STRMSTATE_HARD_SLOW_TICKS_OFFSET, hardSlowTicks);
        copyFrom(page, STRMSTATE_REGULAR_SLOW_TICKS_OFFSET, regularSlowTicks);
        copyFrom(page, STRMSTATE_RAMP_UPS_OFFSET, rampUps);
        copyFrom(page, STRMSTATE_LOCKOUT_TICKS_OFFSET, lockoutTicks);
        copyFrom(page, STRMSTATE_STALE_HOLD_TICKS_OFFSET, staleHoldTicks);
        copyFrom(page, STRMSTATE_SPEED_SUM_OFFSET, speedSum);
        copyFrom(page, STRMSTATE_WARMUP_TICKS_OFFSET, warmupTicks);
        copyFrom(page, STRMSTATE_SOURCE_LIMITED_TICKS_OFFSET, sourceLimitedTicks);
        copyFrom(page, STRMSTATE_PROCESSOR_LIMITED_TICKS_OFFSET, processorLimitedTicks);
        copyFrom(page, STRMSTATE_NODE_LIMITED_TICKS_OFFSET, nodeLimitedTicks);
        copyFrom(page, STRMSTATE_CAPACITY_SAMPLES_OFFSET, capacitySamples);
        copyFrom(page, STRMSTATE_INPUT_SPEED_SUM_OFFSET, inputSpeedSumQ16);
        copyFrom(page, STRMSTATE_OUTPUT_SPEED_SUM_OFFSET, outputSpeedSumQ16);
        copyFrom(page, STRMSTATE_CAPACITY_SPEED_SUM_OFFSET, capacitySpeedSumQ16);
        return true;
      }

      bool writeStatistics(char *page, size_t length) const {
        if (!page || length < STRMSTATE_PAGE_LEN) { return false; }
        copyTo(page, STRMSTATE_SPEED_TICKS_OFFSET, ticks);
        copyTo(page, STRMSTATE_SPEED_MIN_OFFSET, speedMin);
        copyTo(page, STRMSTATE_SPEED_MAX_OFFSET, speedMax);
        copyTo(page, STRMSTATE_HARD_SLOW_TICKS_OFFSET, hardSlowTicks);
        copyTo(page, STRMSTATE_REGULAR_SLOW_TICKS_OFFSET, regularSlowTicks);
        copyTo(page, STRMSTATE_RAMP_UPS_OFFSET, rampUps);
        copyTo(page, STRMSTATE_LOCKOUT_TICKS_OFFSET, lockoutTicks);
        copyTo(page, STRMSTATE_STALE_HOLD_TICKS_OFFSET, staleHoldTicks);
        copyTo(page, STRMSTATE_SPEED_SUM_OFFSET, speedSum);
        copyTo(page, STRMSTATE_WARMUP_TICKS_OFFSET, warmupTicks);
        copyTo(page, STRMSTATE_SOURCE_LIMITED_TICKS_OFFSET, sourceLimitedTicks);
        copyTo(page, STRMSTATE_PROCESSOR_LIMITED_TICKS_OFFSET, processorLimitedTicks);
        copyTo(page, STRMSTATE_NODE_LIMITED_TICKS_OFFSET, nodeLimitedTicks);
        copyTo(page, STRMSTATE_CAPACITY_SAMPLES_OFFSET, capacitySamples);
        copyTo(page, STRMSTATE_INPUT_SPEED_SUM_OFFSET, inputSpeedSumQ16);
        copyTo(page, STRMSTATE_OUTPUT_SPEED_SUM_OFFSET, outputSpeedSumQ16);
        copyTo(page, STRMSTATE_CAPACITY_SPEED_SUM_OFFSET, capacitySpeedSumQ16);
        return true;
      }

    private:
      template<typename T> static void copyFrom(const char *page, size_t offset, T & value) {
        memcpy(&value, page + offset, sizeof(T));
      }
      template<typename T> static void copyTo(char *page, size_t offset, const T & value) {
        memcpy(page + offset, &value, sizeof(T));
      }
  };
} // namespace Mist
