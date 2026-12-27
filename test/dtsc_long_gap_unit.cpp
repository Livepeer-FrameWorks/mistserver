#include <mist/dtsc.h>

#include <iostream>
#include <vector>

// A part stores its duration in 16 bits. Recordings with gaps of 65.536 s or more between packets
// must still resolve every part's duration, time and index from the full key timeline.

static int failures = 0;

static void expect(bool ok, const char *what, uint64_t got, uint64_t want) {
  if (ok) { return; }
  std::cerr << "FAIL " << what << ": got " << got << ", expected " << want << std::endl;
  ++failures;
}

static void expectEq(const char *what, uint64_t got, uint64_t want) {
  expect(got == want, what, got, want);
}

int main() {
  // Video at 10 fps, a keyframe every second, with a 70 s gap after 4 s and a 140 s gap after 8 s,
  // as a DVR recording with two outages stores it.
  std::vector<uint64_t> times;
  for (uint64_t t = 0; t < 4000; t += 100) { times.push_back(1000 + t); }
  for (uint64_t t = 74000; t < 78000; t += 100) { times.push_back(1000 + t); }
  for (uint64_t t = 218000; t < 222000; t += 100) { times.push_back(1000 + t); }

  DTSC::Meta meta;
  meta.reInit("", true);
  const size_t video = meta.addTrack(16, 16, 256, 4, true);
  meta.setType(video, "video");
  meta.setCodec(video, "H264");
  for (uint64_t t : times) { meta.update(t, 0, video, 100, 0, (t - 1000) % 1000 == 0, 100); }

  // Audio: 1024-sample AAC at 48 kHz with the same outages.
  const size_t audio = meta.addTrack(16, 64, 2048, 4, true);
  meta.setType(audio, "audio");
  meta.setCodec(audio, "AAC");
  std::vector<uint64_t> audioTimes;
  for (uint64_t n = 0; n * 64 < 4000; ++n) { audioTimes.push_back(1000 + n * 64); }
  for (uint64_t n = 0; n * 64 < 4000; ++n) { audioTimes.push_back(75000 + n * 64); }
  for (uint64_t n = 0; n * 64 < 4000; ++n) { audioTimes.push_back(219000 + n * 64); }
  for (uint64_t t : audioTimes) { meta.update(t, 0, audio, 100, 0, false, 100); }

  struct Case {
      size_t track;
      const std::vector<uint64_t> & times;
      const char *name;
  } cases[] = {{video, times, "video"}, {audio, audioTimes, "audio"}};

  for (const Case & c : cases) {
    DTSC::Parts parts(meta, c.track);
    const size_t first = parts.getFirstValid();
    expectEq(c.name, parts.getValidCount(), c.times.size());
    // Every part but the last lasts until the next packet, and starts at its own packet time.
    uint64_t decode = c.times.front();
    for (size_t i = 0; i + 1 < c.times.size(); ++i) {
      const uint64_t want = c.times[i + 1] - c.times[i];
      expect(parts.getDuration(first + i) == want, c.name, parts.getDuration(first + i), want);
      expect(meta.getPartTime(first + i, c.track) == c.times[i], "part time", meta.getPartTime(first + i, c.track), c.times[i]);
      if (decode != c.times[i]) {
        // Every later part is off by the same amount; one report shows it.
        expect(false, "summed part durations", decode, c.times[i]);
        decode = c.times[i];
      }
      decode += parts.getDuration(first + i);
      expect(meta.getPartIndex(c.times[i], c.track) == first + i, "part index", meta.getPartIndex(c.times[i], c.track), first + i);
    }
  }

  // A time inside a gap belongs to the key after the gap, which the reader waits for, not to the
  // key before it, whose parts have all been read.
  DTSC::Keys keys(meta.getKeys(video));
  const size_t afterFirstGap = meta.getKeyNumForTime(video, 1000 + 4000 + 10000);
  expectEq("key time for a time 10 s into the 70 s gap", keys.getTime(afterFirstGap), 1000 + 74000);
  const size_t afterSecondGap = meta.getKeyNumForTime(video, 1000 + 78000 + 20000);
  expectEq("key time for a time 20 s into the 140 s gap", keys.getTime(afterSecondGap), 1000 + 218000);

  // A cut that starts before the first gap and stops after the second one keeps all media between.
  meta.applyLimiter(1000 + 3000, 1000 + 219000);
  DTSC::Keys limited(meta.getKeys(video));
  uint64_t limitedDuration = 0;
  for (size_t k = limited.getFirstValid(); k < limited.getEndValid(); ++k) {
    limitedDuration += limited.getDuration(k);
  }
  expectEq("limited key span", limitedDuration, 216000);
  DTSC::Parts parts(meta, video);
  uint64_t limitedParts = 0;
  const size_t firstPart = limited.getFirstPart(limited.getFirstValid());
  for (size_t p = firstPart; p < firstPart + limited.getTotalPartCount(); ++p) { limitedParts += parts.getDuration(p); }
  expectEq("limited part span", limitedParts, 216000);
  meta.removeLimiter();

  // An outage that does not end at a keyframe wraps a part inside a key. The key's parts still sum to
  // the key's duration, so every later key keeps its place for outputs that sum part durations.
  DTSC::Meta inner;
  inner.reInit("", true);
  const size_t innerTrack = inner.addTrack(4, 4, 16, 1, true);
  inner.setType(innerTrack, "video");
  inner.setCodec(innerTrack, "H264");
  const uint64_t innerTimes[] = {1000, 1100, 71100, 71200, 71300, 71400};
  for (uint64_t t : innerTimes) { inner.update(t, 0, innerTrack, 100, 0, t == 1000 || t == 71300, 100); }
  DTSC::Parts innerParts(inner, innerTrack);
  uint64_t innerSum = innerTimes[0];
  for (size_t p = innerParts.getFirstValid(); p < innerParts.getFirstValid() + 4; ++p) {
    innerSum += innerParts.getDuration(p);
  }
  expectEq("parts of a key with an inner outage end at the next key", innerSum, 71300);

  // A live track's final key still grows: its parts keep their stored durations.
  DTSC::Meta live;
  live.reInit("", true);
  const size_t liveTrack = live.addTrack(4, 4, 16, 1, true);
  live.setType(liveTrack, "video");
  live.setCodec(liveTrack, "H264");
  live.update(1000, 0, liveTrack, 100, 0, true, 100);
  live.update(1100, 0, liveTrack, 100, 0, false, 100);
  live.update(1100 + 70000, 0, liveTrack, 100, 0, true, 100);
  DTSC::Parts liveParts(live, liveTrack);
  expectEq("part before a gap in a live track", liveParts.getDuration(liveParts.getFirstValid() + 1), 70000);
  expectEq("final part of a live track", liveParts.getDuration(liveParts.getEndValid() - 1), 70000 & 0xFFFF);

  if (failures) {
    std::cerr << failures << " failure(s)" << std::endl;
    return 1;
  }
  std::cout << "PASS part durations, times and key lookups span gaps of 65.536 s or more" << std::endl;
  return 0;
}
