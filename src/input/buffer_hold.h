#pragma once

#include <mist/dtsc.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace Mist {
  /// A holding reader that showed no progress for this long stops pinning the
  /// buffer, so a wedged or abandoned reader can neither block eviction nor
  /// pause the feed indefinitely. See BufferHoldTracker::endScan for what counts
  /// as progress.
  static const uint64_t BUFFER_HOLD_STALE_MS = 60000;

  /// Collects, per track, the lowest key that a holding reader has not consumed
  /// yet. Holding readers are the HOLDBUFFER records of recorders and the
  /// records of the consequential processes of a processing stream. Fed once
  /// per user-page scan: beginScan, observe for every active holding record,
  /// trackData (and trackProducer, when a process produces it) for every track
  /// observedTracks names, readerAlive for every process that published its
  /// state, then endScan.
  class BufferHoldTracker {
    public:
      /// One live (not stale) holding record: a reader's read position on one
      /// track. keyNum npos means waiting at that track's live point.
      struct Position {
          uint64_t reader;
          size_t track;
          uint64_t keyNum;
      };

      void beginScan() {
        seen.clear();
        seenTracks.clear();
        producers.clear();
      }

      /// keyNum is the reader's absolute key number; a freshly selected reader
      /// sits at 0 (hold from the first key). std::string::npos marks a reader
      /// waiting at the live point: it has consumed everything and holds nothing.
      /// reader identifies the reading process (its pid): one reader holds one
      /// record per selected track.
      void observe(size_t userId, uint64_t reader, size_t track, uint64_t keyNum, uint64_t nowMs) {
        seen.insert(userId);
        seenTracks.insert(track);
        std::map<size_t, Record>::iterator it = records.find(userId);
        if (it == records.end() || it->second.track != track || it->second.keyNum != keyNum) {
          Record & r = records[userId];
          r.track = track;
          r.keyNum = keyNum;
          r.changedMs = nowMs;
        }
        records[userId].reader = reader;
      }

      /// The tracks the records of this scan read.
      const std::set<size_t> & observedTracks() const { return seenTracks; }

      /// Reports the last timestamp of a track the records of this scan read.
      /// A change of it is data received on that track.
      void trackData(size_t track, uint64_t lastMs, uint64_t nowMs) {
        std::map<size_t, TrackData>::iterator it = trackEnds.find(track);
        if (it == trackEnds.end()) {
          trackEnds[track] = {lastMs, 0};
        } else if (it->second.lastMs != lastMs) {
          it->second.lastMs = lastMs;
          it->second.changedMs = nowMs;
        }
      }

      /// Reports that a reading process published its processing state at
      /// updateMs (its ProcState heartbeat).
      void readerAlive(uint64_t reader, uint64_t updateMs) {
        ReaderState & s = readerStates[reader];
        if (updateMs > s.aliveMs) { s.aliveMs = updateMs; }
      }

      /// Reports the process (its pid) that produces a track the records of
      /// this scan read.
      void trackProducer(size_t track, uint64_t producer) { producers[track] = producer; }

      /// Decides which readers still hold. A reader holds while it showed
      /// progress within BUFFER_HOLD_STALE_MS: one of its records moved, or its
      /// process published its state. A reader also keeps holding while it waits
      /// on a producer that still works: a track it reads received data within
      /// that window, or the producer of such a track holds keys it has not
      /// processed yet. A recorder gated on a slow producer moves its keys only
      /// once per produced keyframe, and a producer that returns whole segments
      /// adds data only once per segment. Waiting alone does not restore a
      /// reader that went stale: the tracks of a stuck reader grow and their
      /// producers work whenever the feed runs, so only its own progress
      /// restores its hold.
      void endScan(uint64_t nowMs) {
        minKeys.clear();
        live.clear();
        for (std::map<size_t, Record>::iterator it = records.begin(); it != records.end();) {
          if (!seen.count(it->first)) {
            records.erase(it++);
          } else {
            ++it;
          }
        }
        for (std::map<size_t, TrackData>::iterator it = trackEnds.begin(); it != trackEnds.end();) {
          if (!seenTracks.count(it->first)) {
            trackEnds.erase(it++);
          } else {
            ++it;
          }
        }
        std::map<uint64_t, Progress> progress;
        for (std::map<size_t, Record>::const_iterator it = records.begin(); it != records.end(); ++it) {
          Progress & p = progress[it->second.reader];
          if (it->second.changedMs > p.movedMs) { p.movedMs = it->second.changedMs; }
          std::map<size_t, TrackData>::const_iterator data = trackEnds.find(it->second.track);
          if (data != trackEnds.end() && data->second.changedMs > p.dataMs) { p.dataMs = data->second.changedMs; }
        }
        for (std::map<uint64_t, ReaderState>::iterator it = readerStates.begin(); it != readerStates.end();) {
          if (!progress.count(it->first)) {
            readerStates.erase(it++);
          } else {
            ++it;
          }
        }
        std::set<uint64_t> holding;
        for (std::map<uint64_t, Progress>::const_iterator it = progress.begin(); it != progress.end(); ++it) {
          const ReaderState & s = readerStates[it->first];
          const uint64_t ownMs = std::max(it->second.movedMs, s.aliveMs);
          const uint64_t waitedMs = std::max(it->second.dataMs, s.waitedMs);
          if (recent(ownMs, nowMs) || (!s.stale && recent(waitedMs, nowMs))) { holding.insert(it->first); }
        }
        // Producers that still have input: they hold a key they have not processed yet.
        std::set<uint64_t> working;
        for (std::map<size_t, Record>::const_iterator it = records.begin(); it != records.end(); ++it) {
          if (holding.count(it->second.reader) && !atLivePoint(it->second.keyNum)) {
            working.insert(it->second.reader);
          }
        }
        for (std::map<size_t, Record>::const_iterator it = records.begin(); it != records.end(); ++it) {
          const uint64_t reader = it->second.reader;
          ReaderState & s = readerStates[reader];
          if (s.stale) { continue; }
          std::map<size_t, uint64_t>::const_iterator producer = producers.find(it->second.track);
          if (producer != producers.end() && producer->second != reader && working.count(producer->second)) {
            s.waitedMs = nowMs;
            holding.insert(reader);
          }
        }
        for (std::map<uint64_t, ReaderState>::iterator it = readerStates.begin(); it != readerStates.end(); ++it) {
          it->second.stale = !holding.count(it->first);
        }
        for (std::map<size_t, Record>::const_iterator it = records.begin(); it != records.end(); ++it) {
          const Record & r = it->second;
          if (!holding.count(r.reader)) { continue; }
          live.push_back({r.reader, r.track, r.keyNum});
          if (atLivePoint(r.keyNum)) { continue; }
          std::map<size_t, uint64_t>::iterator m = minKeys.find(r.track);
          if (m == minKeys.end() || r.keyNum < m->second) { minKeys[r.track] = r.keyNum; }
        }
      }

      /// True when a live holding reader still needs keys of this track;
      /// minKey is then the lowest key any of them still needs.
      bool held(size_t track, uint64_t & minKey) const {
        std::map<size_t, uint64_t>::const_iterator it = minKeys.find(track);
        if (it == minKeys.end()) { return false; }
        minKey = it->second;
        return true;
      }

      const std::map<size_t, uint64_t> & heldTracks() const { return minKeys; }

      /// Every live holding record of the last scan.
      const std::vector<Position> & positions() const { return live; }

      static bool atLivePoint(uint64_t keyNum) {
        return keyNum == (uint64_t)std::string::npos || keyNum == 0xFFFFFFFFull;
      }

    private:
      struct Record {
          uint64_t reader;
          size_t track;
          uint64_t keyNum;
          uint64_t changedMs;
      };
      struct TrackData {
          uint64_t lastMs;
          uint64_t changedMs; ///< 0 until the last timestamp changed while observed
      };
      struct ReaderState {
          uint64_t aliveMs = 0;
          uint64_t waitedMs = 0; ///< last scan it waited on a producer that still had input
          bool stale = false;
      };
      struct Progress {
          uint64_t movedMs = 0;
          uint64_t dataMs = 0;
      };

      static bool recent(uint64_t atMs, uint64_t nowMs) {
        return atMs && (nowMs <= atMs || nowMs - atMs <= BUFFER_HOLD_STALE_MS);
      }

      std::map<size_t, Record> records;
      std::set<size_t> seen;
      std::set<size_t> seenTracks;
      std::map<size_t, TrackData> trackEnds;
      std::map<uint64_t, ReaderState> readerStates;
      std::map<size_t, uint64_t> producers;
      std::map<size_t, uint64_t> minKeys;
      std::vector<Position> live;
  };

  /// How far the feed leads one holding reader: the smallest lead over the
  /// tracks it reads. A reader waiting at the live point of a track a process
  /// produces (for a recorder typically a rendition) is waiting on that
  /// producer, not lagging behind the source, and pausing the feed would starve
  /// that producer. That producer's own reader paces the feed instead.
  /// trackLeads maps each of its tracks to lastms minus the read position.
  inline uint64_t recorderLeadMs(const std::map<size_t, uint64_t> & trackLeads) {
    uint64_t lead = 0;
    bool first = true;
    for (std::map<size_t, uint64_t>::const_iterator it = trackLeads.begin(); it != trackLeads.end(); ++it) {
      if (first || it->second < lead) { lead = it->second; }
      first = false;
    }
    return lead;
  }

  /// How far the source leads the slowest holding reader (see recorderLeadMs
  /// for how one reader's tracks combine). targetDurationMs receives the
  /// largest target duration among the held tracks (the biggest fragment,
  /// rounded up to whole seconds). Tracks this process has not loaded are skipped.
  /// processTracks are the tracks a process produces. A reader with no data
  /// ahead of it on any other track (at its live point, or at its last key) has
  /// read all of it, which says nothing about how far behind it is: a track that
  /// gets data only now and then (the metadata track of an RTMP push) has none
  /// ahead of a recorder that lags far behind on video. Such a record is skipped.
  inline uint64_t holdingReadersLeadMs(const DTSC::Meta & M, const std::vector<BufferHoldTracker::Position> & positions,
                                       const std::set<size_t> & processTracks, uint64_t & targetDurationMs) {
    targetDurationMs = 0;
    std::map<uint64_t, std::map<size_t, uint64_t>> recorders;
    for (const BufferHoldTracker::Position & p : positions) {
      // A recorder can select a track that is valid in the shared track list before this process
      // loaded it (a producer's new output, or a page its writer is replacing); its bounds are
      // read once it is loaded, on a later scan.
      if (!M.trackLoaded(p.track)) { continue; }
      uint64_t lastMs = M.getLastms(p.track);
      uint64_t readerMs = lastMs;
      if (!BufferHoldTracker::atLivePoint(p.keyNum)) {
        DTSC::Keys keys(M.keys(p.track));
        if (!keys.getValidCount()) { continue; }
        if (p.keyNum <= keys.getFirstValid()) {
          readerMs = keys.getTime(keys.getFirstValid());
        } else if (p.keyNum < keys.getEndValid()) {
          readerMs = keys.getTime(p.keyNum);
        }
      }
      uint64_t trackLead = lastMs > readerMs ? lastMs - readerMs : 0;
      if (!trackLead && !processTracks.count(p.track)) { continue; }
      if (!BufferHoldTracker::atLivePoint(p.keyNum)) {
        uint64_t target = (M.biggestFragment(p.track) / 1000 + 1) * 1000;
        if (target > targetDurationMs) { targetDurationMs = target; }
      }
      std::map<size_t, uint64_t> & leads = recorders[p.reader];
      if (!leads.count(p.track) || trackLead < leads[p.track]) { leads[p.track] = trackLead; }
    }
    uint64_t lead = 0;
    for (std::map<uint64_t, std::map<size_t, uint64_t>>::const_iterator it = recorders.begin(); it != recorders.end(); ++it) {
      uint64_t recorderLead = recorderLeadMs(it->second);
      if (recorderLead > lead) { lead = recorderLead; }
    }
    return lead;
  }

  /// The buffer may evict its first key only while every holding reader is
  /// already past it.
  inline bool keyRemovalAllowed(uint64_t firstKey, bool held, uint64_t minHeldKey) {
    return !held || firstKey < minHeldKey;
  }

  /// Lead at which the feed must wait for its slowest holding reader: two
  /// target durations short of the buffer window, so eviction never has to
  /// choose between the window and a reader.
  inline uint64_t consumerHoldThreshold(uint64_t bufferTimeMs, uint64_t targetDurationMs) {
    if (bufferTimeMs <= 4 * targetDurationMs) { return bufferTimeMs / 2; }
    return bufferTimeMs - 2 * targetDurationMs;
  }

  /// Source time at which the writers of the feed stop reading their source: where the slowest
  /// holding reader, sourceMs - leadMs, lags the feed by thresholdMs. A writer that stops there
  /// leads that reader by the threshold, as the pause does, whatever its sender has queued for it.
  /// Zero, no limit, when nothing holds the feed.
  inline uint64_t feedLimitMs(uint64_t sourceMs, uint64_t leadMs, uint64_t thresholdMs) {
    if (!thresholdMs) { return 0; }
    return (sourceMs > leadMs ? sourceMs - leadMs : 0) + thresholdMs;
  }

  /// Hysteresis on the feed lead over the slowest holding reader: hold at the
  /// threshold, release once the reader has caught up to half of it.
  class ConsumerLagHold {
    public:
      bool update(uint64_t leadMs, uint64_t thresholdMs) {
        if (!thresholdMs) {
          holding = false;
        } else if (!holding && leadMs >= thresholdMs) {
          holding = true;
        } else if (holding && leadMs < thresholdMs / 2) {
          holding = false;
        }
        return holding;
      }
      void reset() { holding = false; }
      bool held() const { return holding; }

    private:
      bool holding = false;
  };
} // namespace Mist
