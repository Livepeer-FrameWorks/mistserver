#include <mist/dtsc.h>
#include <mist/timing.h>

#include <algorithm>
#include <iostream>

// Readers look up keys by time every few seconds of media, and every getKeys() of a limited
// stream (a file recording always is) resolves the limiter's key range. Both run per packet or per
// few packets over every key of a track, so on a six hour track a linear scan makes a recording
// quadratic in its length. They must stay logarithmic and give the answers the scans gave. The
// cost is compared between a track and one four times as long, so that a slow or instrumented
// build (coverage, sanitizers) measures the same growth as an optimized one.
namespace {
  // The linear lookups these must agree with.
  size_t scanKeyNumForTime(const DTSC::Meta & meta, size_t track, uint64_t time) {
    DTSC::Keys keys(meta.getKeys(track, false));
    DTSC::Parts parts(meta.parts(track));
    size_t res = keys.getFirstValid();
    for (size_t i = res; i < keys.getEndValid(); i++) {
      if (keys.getTime(i) > time) {
        if (keys.getFirstPart(i) > parts.getFirstValid()) {
          uint64_t dur = parts.getDuration(keys.getFirstPart(i) - 1);
          if (keys.getTime(i) - dur < time) { res = i; }
        }
        continue;
      }
      res = i;
    }
    return res;
  }

  size_t scanKeyIndexForTime(const DTSC::Meta & meta, size_t track, uint64_t time) {
    DTSC::Keys keys(meta.getKeys(track));
    for (size_t i = keys.getFirstValid(); i < keys.getEndValid(); i++) {
      uint64_t t = keys.getTime(i);
      if (t == time || t + keys.getDuration(i) > time) { return i; }
    }
    return keys.getEndValid() > keys.getFirstValid() ? keys.getEndValid() - 1 : keys.getEndValid();
  }

  size_t scanFragmentIndexForTime(const DTSC::Meta & meta, size_t track, uint64_t time) {
    DTSC::Fragments fragments(meta.fragments(track));
    DTSC::Keys keys(meta.getKeys(track));
    for (size_t i = fragments.getFirstValid(); i < fragments.getEndValid(); i++) {
      uint32_t duration = fragments.getDuration(i);
      if (time < keys.getTime(fragments.getFirstKey(i)) + duration) { return i; }
    }
    if (fragments.getEndValid() > fragments.getFirstValid() && time < meta.getLastms(track)) {
      return fragments.getEndValid() - 1;
    }
    return fragments.getEndValid();
  }

  uint64_t scanPartTime(const DTSC::Meta & meta, size_t track, size_t partIndex) {
    DTSC::Keys keys(meta.getKeys(track));
    DTSC::Parts parts(meta.parts(track));
    if (partIndex < parts.getFirstValid() || partIndex >= parts.getEndValid()) { return 0; }
    for (size_t k = keys.getFirstValid(); k < keys.getEndValid(); ++k) {
      size_t part = keys.getFirstPart(k);
      if (partIndex < part) { return 0; }
      if (part + keys.getParts(k) > partIndex) {
        uint64_t res = keys.getTime(k);
        while (part < partIndex) { res += parts.getDuration(part++); }
        return res;
      }
    }
    return 0;
  }

  // Every time lookup against its scan, at the given probe times and part indices.
  bool lookupsAgree(const DTSC::Meta & meta, size_t track, uint64_t probe, size_t part, const char *limiter) {
    if (meta.getKeyIndexForTime(track, probe) != scanKeyIndexForTime(meta, track, probe)) {
      std::cerr << "key index for time " << probe << limiter << " is " << meta.getKeyIndexForTime(track, probe)
                << ", the scan gives " << scanKeyIndexForTime(meta, track, probe) << std::endl;
      return false;
    }
    if (meta.getFragmentIndexForTime(track, probe) != scanFragmentIndexForTime(meta, track, probe)) {
      std::cerr << "fragment for time " << probe << limiter << " is " << meta.getFragmentIndexForTime(track, probe)
                << ", the scan gives " << scanFragmentIndexForTime(meta, track, probe) << std::endl;
      return false;
    }
    if (meta.getPartTime(part, track) != scanPartTime(meta, track, part)) {
      std::cerr << "time of part " << part << limiter << " is " << meta.getPartTime(part, track) << ", the scan gives "
                << scanPartTime(meta, track, part) << std::endl;
      return false;
    }
    return true;
  }

  void scanLimitedRange(const DTSC::Meta & meta, size_t track, uint64_t min, uint64_t max, size_t & limMin, size_t & limMax) {
    DTSC::Keys keys(meta.getKeys(track, false));
    limMin = keys.getFirstValid();
    limMax = keys.getEndValid();
    for (size_t i = limMin; i < limMax; i++) {
      if (keys.getTime(i) <= min) { limMin = i; }
      if (keys.getTime(i) >= max) {
        limMax = i;
        break;
      }
    }
    if (limMin >= limMax) { limMax = limMin + 1; }
  }

  /// Fills a track with the given minutes of 30 fps video with a two second GOP, with a ten minute
  /// gap after every gapEvery minutes, like a DVR chapter with recording gaps.
  size_t buildTrack(DTSC::Meta & meta, uint64_t minutes, uint64_t gapEvery) {
    const uint64_t frames = minutes * 60 * 30;
    meta.reInit("", true);
    size_t track = meta.addTrack(frames / 60 / 5 + 8, frames / 60 + 8, frames + 8, 8, true);
    meta.setType(track, "video");
    meta.setCodec(track, "H264");
    uint64_t time = 0;
    for (uint64_t frame = 0; frame < frames; ++frame) {
      meta.update(time, 0, track, 100, 0, frame % 60 == 0, 100);
      time += (frame + 1) % 30 ? 33 : 34;
      if (frame && frame % (gapEvery * 60 * 30) == 0) { time += 600000; }
    }
    return track;
  }

  /// A recording's or playlist's lookups: a limited getKeys() and one lookup of each kind per
  /// packet. Their best time of three runs, in microseconds.
  uint64_t lookupMicros(DTSC::Meta & meta, size_t track, uint64_t lookups, size_t & checksum) {
    const uint64_t lastms = meta.getLastms(track);
    meta.applyLimiter(0, lastms + 1);
    uint64_t best = 0xFFFFFFFFFFFFFFFFull;
    for (int run = 0; run < 3; ++run) {
      const uint64_t start = Util::getMicros();
      uint64_t probe = 0;
      for (uint64_t frame = 0; frame < lookups; ++frame) {
        DTSC::Keys limited(meta.getKeys(track));
        checksum += limited.getEndValid();
        checksum += meta.getKeyNumForTime(track, probe);
        checksum += meta.getKeyIndexForTime(track, probe) + meta.getFragmentIndexForTime(track, probe);
        checksum += meta.getPartTime(probe * 30 / 1000, track);
        // Spread over the whole track, whatever its length.
        probe = (probe + 7919 * 37) % (lastms + 1);
      }
      best = std::min(best, Util::getMicros(start));
    }
    meta.applyLimiter(0, 0xFFFFFFFFFFFFFFFFull);
    return best ? best : 1;
  }
} // namespace

int main() {
  // The frame rate of the fixture alternates between 33 and 34 ms frames, which the metadata logs.
  Util::printDebugLevel = DLVL_WARN;
  // Agreement with the scans, on an hour with a gap every twenty minutes: at key starts, inside
  // keys, inside gaps and past both ends.
  {
    DTSC::Meta meta;
    const size_t track = buildTrack(meta, 60, 20);
    DTSC::Keys keys(meta.getKeys(track, false));
    if (keys.getValidCount() != 3600 * 30 / 60) {
      std::cerr << "fixture holds " << keys.getValidCount() << " keys, expected " << 3600 * 30 / 60 << std::endl;
      return 1;
    }
    const uint64_t lastms = meta.getLastms(track);
    for (uint64_t probe = 0; probe <= lastms + 5000; probe += 7919) {
      const size_t want = scanKeyNumForTime(meta, track, probe);
      const size_t got = meta.getKeyNumForTime(track, probe);
      if (got != want) {
        std::cerr << "key for time " << probe << " is " << got << ", the scan gives " << want << std::endl;
        return 1;
      }
    }
    for (size_t key = keys.getFirstValid(); key < keys.getEndValid(); key += 17) {
      for (uint64_t probe : {keys.getTime(key) - 1, keys.getTime(key), keys.getTime(key) + 1}) {
        if (meta.getKeyNumForTime(track, probe) != scanKeyNumForTime(meta, track, probe)) {
          std::cerr << "key for time " << probe << " around key " << key << " differs from the scan" << std::endl;
          return 1;
        }
      }
    }
    const size_t partCount = DTSC::Parts(meta.parts(track)).getEndValid();
    for (uint64_t probe = 0, part = 0; probe <= lastms + 5000; probe += 7919, part += 7919 * 30 / 1000) {
      if (!lookupsAgree(meta, track, probe, part, "")) { return 1; }
    }
    for (size_t key = keys.getFirstValid(); key < keys.getEndValid(); key += 17) {
      for (uint64_t probe : {keys.getTime(key) - 1, keys.getTime(key), keys.getTime(key) + 1}) {
        if (!lookupsAgree(meta, track, probe, keys.getFirstPart(key) + probe % 3, " around a key start")) { return 1; }
      }
    }
    if (!lookupsAgree(meta, track, 0, partCount, " past the last part")) { return 1; }
    for (uint64_t min = 0; min <= lastms + 5000; min += 104729) {
      for (uint64_t span : {0ull, 1ull, 2000ull, 3600000ull, 100000000ull}) {
        size_t wantMin = 0, wantMax = 0;
        scanLimitedRange(meta, track, min, min + span, wantMin, wantMax);
        meta.applyLimiter(min, min + span);
        DTSC::Keys limited(meta.getKeys(track));
        if (limited.getFirstValid() != wantMin || limited.getEndValid() != wantMax) {
          std::cerr << "limiter " << min << "-" << min + span << " keeps keys " << limited.getFirstValid() << "-"
                    << limited.getEndValid() << ", the scan keeps " << wantMin << "-" << wantMax << std::endl;
          return 1;
        }
        for (uint64_t probe : {min, min + span / 2, min + span}) {
          if (!lookupsAgree(meta, track, probe, probe * 30 / 1000, " under a limiter")) { return 1; }
        }
      }
      meta.applyLimiter(0, 0xFFFFFFFFFFFFFFFFull);
    }
  }

  // The same number of lookups on an hour and a half and on six hours, with a gap every hour. A
  // scan of every key costs four times as much on the long track; a bisection two more steps.
  const uint64_t lookups = 3000;
  size_t checksum = 0;
  uint64_t shortMicros = 0, longMicros = 0;
  size_t shortKeys = 0, longKeys = 0;
  {
    DTSC::Meta meta;
    const size_t track = buildTrack(meta, 90, 60);
    shortKeys = DTSC::Keys(meta.getKeys(track, false)).getValidCount();
    shortMicros = lookupMicros(meta, track, lookups, checksum);
  }
  {
    DTSC::Meta meta;
    const size_t track = buildTrack(meta, 360, 60);
    longKeys = DTSC::Keys(meta.getKeys(track, false)).getValidCount();
    longMicros = lookupMicros(meta, track, lookups, checksum);
  }
  std::cout << lookups << " limited key lists and key lookups took " << shortMicros / 1000 << " ms over " << shortKeys << " keys and "
            << longMicros / 1000 << " ms over " << longKeys << " keys (checksum " << checksum << ")" << std::endl;
  if (longMicros > shortMicros * 2) {
    std::cerr << "per-packet key lookups scale with the track length" << std::endl;
    return 1;
  }
  return 0;
}
