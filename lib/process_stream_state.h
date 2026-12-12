#pragma once

#include <mist/defines.h>

#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <map>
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
        if (!page || length < STRMSTATE_MEDIA_GAPS_OFFSET) { return false; }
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
        if (!page || length < STRMSTATE_MEDIA_GAPS_OFFSET) { return false; }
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
        if (!page || length < STRMSTATE_MEDIA_GAPS_OFFSET) { return false; }
        sourceEof = page[STRMSTATE_PROCESS_SOURCE_EOF_OFFSET];
        processProducersFinished = page[STRMSTATE_PROCESS_PRODUCERS_FINISHED_OFFSET];
        frameRefused = page[STRMSTATE_FRAME_REFUSED_OFFSET];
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
        if (!page || length < STRMSTATE_MEDIA_GAPS_OFFSET) { return false; }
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

  /// A run of frames a live stream lost: frames its writer refused or dropped instead of storing.
  struct MediaGap {
      uint32_t seq = 0; ///< numbers the runs of a stream from 1
      uint32_t frames = 0;
      uint64_t firstMs = 0; ///< the frame before the first lost one on its track, or that lost frame
      uint64_t lastMs = 0; ///< the last lost frame
  };

  /// The runs of lost frames of a live stream on its state page, in a ring of the newest
  /// STRMSTATE_MEDIA_GAPS_COUNT. Its writer adds every lost frame; a recording reads them to report
  /// what is missing from the time it recorded.
  struct MediaGaps {
      /// A lost frame this close to the newest run, in milliseconds, extends it.
      static const uint64_t mergeMs = 1000;

      /// Adds a frame lost at ms to the page. fromMs is where the hole starts: the frame stored
      /// before it on its track, or ms itself.
      static bool record(char *page, size_t length, uint64_t fromMs, uint64_t ms) {
        if (!page || length < STRMSTATE_PAGE_LEN) { return false; }
        if (fromMs > ms) { fromMs = ms; }
        const uint32_t newestSeq = newest(page, length);
        MediaGap gap;
        if (newestSeq && entry(page, length, newestSeq, gap) && ms + mergeMs >= gap.firstMs && ms <= gap.lastMs + mergeMs) {
          gap.firstMs = std::min(gap.firstMs, fromMs);
          gap.lastMs = std::max(gap.lastMs, ms);
          ++gap.frames;
          write(page, gap);
          return true;
        }
        gap.seq = newestSeq + 1;
        gap.frames = 1;
        gap.firstMs = fromMs;
        gap.lastMs = ms;
        write(page, gap);
        memcpy(page + STRMSTATE_MEDIA_GAPS_OFFSET, &gap.seq, sizeof(gap.seq));
        return true;
      }

      /// The number of the newest run, 0 if the stream lost no frame.
      static uint32_t newest(const char *page, size_t length) {
        if (!page || length < STRMSTATE_PAGE_LEN) { return 0; }
        uint32_t seq;
        memcpy(&seq, page + STRMSTATE_MEDIA_GAPS_OFFSET, sizeof(seq));
        return seq;
      }

      /// Reads run seq; false once the ring no longer holds it.
      static bool entry(const char *page, size_t length, uint32_t seq, MediaGap & gap) {
        if (!page || length < STRMSTATE_PAGE_LEN || !seq) { return false; }
        const char *at = slot(page, seq);
        memcpy(&gap.seq, at, 4);
        memcpy(&gap.frames, at + 4, 4);
        memcpy(&gap.firstMs, at + 8, 8);
        memcpy(&gap.lastMs, at + 16, 8);
        return gap.seq == seq;
      }

    private:
      static const char *slot(const char *page, uint32_t seq) {
        return page + STRMSTATE_MEDIA_GAPS_OFFSET + 8 + STRMSTATE_MEDIA_GAP_LEN * ((seq - 1) % STRMSTATE_MEDIA_GAPS_COUNT);
      }
      static void write(char *page, const MediaGap & gap) {
        char *at = page + (slot(page, gap.seq) - page);
        memcpy(at + 4, &gap.frames, 4);
        memcpy(at + 8, &gap.firstMs, 8);
        memcpy(at + 16, &gap.lastMs, 8);
        memcpy(at, &gap.seq, 4);
      }
  };

  /// What a recording learned of the lost frames of its stream. It collects the runs from the
  /// state page while it records, as the ring only holds the newest, and at its end reports those
  /// within the time it recorded.
  struct RecordingGaps {
      std::map<uint32_t, MediaGap> runs;
      uint32_t seen = 0; ///< the newest run read so far, which may still grow
      bool incomplete = false; ///< runs left the ring before they were read

      void collect(const char *page, size_t length) {
        const uint32_t newestSeq = MediaGaps::newest(page, length);
        if (!newestSeq) { return; }
        // A restarted writer numbers its runs from 1 again.
        if (newestSeq < seen) { seen = 0; }
        uint32_t from = seen ? seen : 1;
        if (newestSeq - from >= STRMSTATE_MEDIA_GAPS_COUNT) {
          if (seen) { incomplete = true; }
          from = newestSeq - STRMSTATE_MEDIA_GAPS_COUNT + 1;
        }
        for (uint32_t seq = from; seq <= newestSeq; ++seq) {
          MediaGap gap;
          if (MediaGaps::entry(page, length, seq, gap)) { runs[seq] = gap; }
        }
        seen = newestSeq;
      }

      /// The runs that overlap fromMs to toMs, cut to that time, with their frames and the
      /// milliseconds they span.
      struct Totals {
          uint64_t frames = 0;
          uint64_t missingMs = 0;
          std::vector<MediaGap> ranges;
      };
      Totals within(uint64_t fromMs, uint64_t toMs) const {
        Totals totals;
        for (const auto & it : runs) {
          const MediaGap & run = it.second;
          if (run.lastMs < fromMs || run.firstMs > toMs) { continue; }
          MediaGap cut = run;
          cut.firstMs = std::max(run.firstMs, fromMs);
          cut.lastMs = std::min(run.lastMs, toMs);
          totals.frames += cut.frames;
          totals.missingMs += cut.lastMs - cut.firstMs;
          totals.ranges.push_back(cut);
        }
        return totals;
      }
  };
} // namespace Mist
