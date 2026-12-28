#include <mist/dtsc.h>

#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unistd.h>
#include <vector>

// Recordings with gaps of 65.536 s or more between packets keep every part's duration, time and
// index, in memory and through a DTSH file. A gap too long for the 24-bit part field still resolves
// from the key times, also after a DTSH file stored the track.

static int failures = 0;

static void expect(bool ok, const char *what, uint64_t got, uint64_t want) {
  if (ok) { return; }
  std::cerr << "FAIL " << what << ": got " << got << ", expected " << want << std::endl;
  ++failures;
}

static void expectEq(const char *what, uint64_t got, uint64_t want) {
  expect(got == want, what, got, want);
}

static std::string tempPath(const char *name) {
  return "/tmp/dtsc_long_gap_" + std::to_string(getpid()) + "_" + name + ".dtsh";
}

static bool exists(const std::string & path) {
  return access(path.c_str(), F_OK) == 0;
}

// The track of a loaded header that has this codec; a header renumbers its tracks.
static size_t trackWithCodec(const DTSC::Meta & M, const char *codec) {
  for (size_t idx : M.getValidTracks()) {
    if (M.getCodec(idx) == codec) { return idx; }
  }
  return INVALID_TRACK_ID;
}

struct Timeline {
    size_t track;
    std::vector<uint64_t> times;
};

// A track written to a DTSH file and read back keeps every part duration and offset in memory.
static void dtshRoundTrip(DTSC::Meta & meta, const std::vector<Timeline> & timelines) {
  // B-frame offsets on either side of the 16-bit range.
  const size_t bframes = meta.addTrack(4, 4, 16, 1, true);
  meta.setType(bframes, "video");
  meta.setCodec(bframes, "HEVC");
  const int64_t offsets[] = {0, 40000, -40, 0};
  for (size_t i = 0; i < 4; ++i) { meta.update(1000 + i * 100, offsets[i], bframes, 100, 0, i == 0, 100); }
  DTSC::Parts written(meta, bframes);
  expectEq("in-memory offset beyond 16 bits", (uint64_t)written.getOffset(written.getFirstValid() + 1), 40000);

  const std::string path = tempPath("roundtrip");
  meta.toFile(path);
  DTSC::Meta loaded("", path);
  unlink(path.c_str());
  expectEq("header version", loaded.version, DTSH_VERSION);
  for (const Timeline & line : timelines) {
    const size_t idx = trackWithCodec(loaded, meta.getCodec(line.track).c_str());
    expect(idx != INVALID_TRACK_ID, "track in the loaded header", idx, line.track);
    if (idx == INVALID_TRACK_ID) { continue; }
    DTSC::Parts parts(loaded, idx);
    const size_t first = parts.getFirstValid();
    expectEq("loaded part count", parts.getValidCount(), line.times.size());
    for (size_t i = 0; i + 1 < line.times.size() && i < parts.getValidCount(); ++i) {
      const uint64_t want = line.times[i + 1] - line.times[i];
      expect(loaded.parts(idx).getInt("duration", first + i) == want, "loaded stored part duration",
             loaded.parts(idx).getInt("duration", first + i), want);
      expect(parts.getDuration(first + i) == want, "loaded part duration", parts.getDuration(first + i), want);
    }
  }
  const size_t idx = trackWithCodec(loaded, "HEVC");
  if (idx != INVALID_TRACK_ID) {
    DTSC::Parts parts(loaded, idx);
    for (size_t i = 0; i < 4; ++i) {
      expect(parts.getOffset(parts.getFirstValid() + i) == offsets[i], "loaded part offset",
             (uint64_t)parts.getOffset(parts.getFirstValid() + i), (uint64_t)offsets[i]);
    }
  } else {
    expect(false, "offset track in the loaded header", 0, 1);
  }
}

// A gap of 2^24 ms or more holds the largest 24-bit value in its part; the final part of a key
// still lasts until the next key, and so do the parts of a key with such a gap inside.
static void beyondPartField() {
  const uint64_t gap = 5 * 3600 * 1000ull;
  DTSC::Meta meta;
  meta.reInit("", true);
  const size_t ending = meta.addTrack(4, 4, 16, 1, true);
  meta.setType(ending, "video");
  meta.setCodec(ending, "H264");
  const uint64_t endingTimes[] = {1000, 1100, 1100 + gap, 1200 + gap};
  for (uint64_t t : endingTimes) { meta.update(t, 0, ending, 100, 0, t != 1100, 100); }
  DTSC::Parts parts(meta, ending);
  const size_t first = parts.getFirstValid();
  expectEq("stored duration of a part beyond the 24-bit range", meta.parts(ending).getInt("duration", first + 1), 0xFFFFFF);
  expectEq("final part of a key before a gap beyond the 24-bit range", parts.getDuration(first + 1), gap);

  const size_t inner = meta.addTrack(4, 4, 16, 1, true);
  meta.setType(inner, "video");
  meta.setCodec(inner, "H264");
  const uint64_t innerTimes[] = {1000, 1100, 1100 + gap, 1200 + gap, 1300 + gap};
  for (uint64_t t : innerTimes) { meta.update(t, 0, inner, 100, 0, t == 1000 || t == 1300 + gap, 100); }
  DTSC::Parts innerParts(meta, inner);
  uint64_t sum = innerTimes[0];
  for (size_t p = innerParts.getFirstValid(); p < innerParts.getFirstValid() + 4; ++p) {
    sum += innerParts.getDuration(p);
  }
  expectEq("parts of a key with an inner gap beyond the 24-bit range end at the next key", sum, 1300 + gap);
}

// A packet of a test track: its time, whether it is a keyframe and its size.
struct Packet {
    uint64_t time;
    bool key;
    uint64_t size;
};

static size_t videoTrack(DTSC::Meta & meta, const std::vector<Packet> & packets) {
  const size_t track = meta.addTrack(4, 4, 16, 1, true);
  meta.setType(track, "video");
  meta.setCodec(track, "H264");
  // A send size of zero lets update count the DTSC header of each packet, as inputs do.
  for (const Packet & p : packets) { meta.update(p.time, 0, track, p.size, 0, p.key, 0); }
  return track;
}

static std::string readFile(const std::string & path) {
  std::ifstream in(path.c_str(), std::ios::binary);
  std::stringstream data;
  data << in.rdbuf();
  return data.str();
}

// Writes the track to a DTSH file and checks that the loaded index holds every value of the one in
// memory, and that the loaded index writes the same file again.
static void expectRestored(const char *name, DTSC::Meta & meta, size_t track) {
  const std::string path = tempPath("restored");
  meta.toFile(path);
  if (!exists(path)) {
    std::cerr << "FAIL no header was written for a track with " << name << std::endl;
    ++failures;
    return;
  }
  DTSC::Meta loaded("", path);
  const size_t idx = trackWithCodec(loaded, "H264");
  if (idx == INVALID_TRACK_ID) {
    std::cerr << "FAIL the header of a track with " << name << " has no track" << std::endl;
    ++failures;
    unlink(path.c_str());
    return;
  }
  struct Table {
      const char *table;
      const Util::RelAccX & want;
      const Util::RelAccX & got;
      std::vector<const char *> fields;
  } tables[] = {{"fragment", meta.fragments(track), loaded.fragments(idx), {"duration", "keys", "firstkey", "size"}},
                {"key", meta.keys(track), loaded.keys(idx), {"firstpart", "bpos", "duration", "number", "parts", "time", "size"}},
                {"part", meta.parts(track), loaded.parts(idx), {"size", "duration", "offset"}}};
  for (const Table & t : tables) {
    if (t.got.getPresent() != t.want.getPresent()) {
      std::cerr << "FAIL " << name << ": loaded " << t.got.getPresent() << " " << t.table << "s, expected "
                << t.want.getPresent() << std::endl;
      ++failures;
      continue;
    }
    for (const char *field : t.fields) {
      size_t wrong = 0;
      for (size_t i = 0; i < t.want.getPresent(); ++i) {
        const uint64_t want = t.want.getInt(field, t.want.getStartPos() + i);
        const uint64_t got = t.got.getInt(field, t.got.getStartPos() + i);
        if (got == want) { continue; }
        // One report per field shows the defect.
        if (!wrong++) {
          std::cerr << "FAIL " << name << ": loaded " << t.table << " " << i << " " << field << " is " << got
                    << ", expected " << want << std::endl;
          ++failures;
        }
      }
    }
  }
  DTSC::Parts wantParts(meta, track);
  DTSC::Parts gotParts(loaded, idx);
  for (size_t i = 0; i < wantParts.getValidCount() && i < gotParts.getValidCount(); ++i) {
    const uint64_t want = wantParts.getDuration(wantParts.getFirstValid() + i);
    const uint64_t got = gotParts.getDuration(gotParts.getFirstValid() + i);
    if (got != want) {
      std::cerr << "FAIL " << name << ": loaded part " << i << " lasts " << got << " ms, expected " << want << std::endl;
      ++failures;
      break;
    }
  }
  const std::string again = tempPath("rewritten");
  loaded.toFile(again);
  if (readFile(again) != readFile(path)) {
    std::cerr << "FAIL " << name << ": the loaded header writes another file" << std::endl;
    ++failures;
  }
  unlink(again.c_str());
  unlink(path.c_str());
}

static void expectRefused(const char *name, DTSC::Meta & meta) {
  const std::string path = tempPath("refused");
  meta.toFile(path);
  if (exists(path)) {
    std::cerr << "FAIL a header was written for a track with " << name << std::endl;
    ++failures;
    unlink(path.c_str());
  }
}

// A DTSH file holds the low bits of fragment key counts, key durations and part counts and part
// sizes; the values it holds in full restore the rest, so such a track keeps its header file. Only
// a track whose values cannot be restored from the file leaves none: the input then reads its source.
static void restoredHeaders() {
  const uint64_t gap = 5 * 3600 * 1000ull;
  {
    // The part before a gap of five hours holds the largest 24-bit duration and its key lasts longer
    // than 24 bits hold, at a key boundary and inside a key, also in the last key.
    DTSC::Meta meta;
    meta.reInit("", true);
    const size_t track = videoTrack(meta,
                                    {{1000, true, 100},
                                     {1100, false, 100},
                                     {1100 + gap, true, 100},
                                     {1200 + gap, false, 100},
                                     {1300 + gap, false, 100},
                                     {1300 + 2 * gap, false, 100},
                                     {1400 + 2 * gap, true, 100},
                                     {1500 + 2 * gap, false, 100},
                                     {1500 + 3 * gap, false, 100}});
    expectRestored("gaps of five hours", meta, track);
  }
  {
    // Intra-only video at 100 fps and at 500 fps: a fragment of 1.9 s holds 191 and 951 keys.
    for (uint64_t step : {10, 2}) {
      DTSC::Meta meta;
      meta.reInit("", true);
      std::vector<Packet> packets;
      for (uint64_t t = 1000; t < 9000; t += step) { packets.push_back({t, true, 100}); }
      const size_t track = videoTrack(meta, packets);
      expectRestored(step == 10 ? "fragments of 191 keys" : "fragments of 951 keys", meta, track);
    }
  }
  {
    // Keys of 70000 and 131073 parts between short keys, the last one of 65540 parts.
    DTSC::Meta meta;
    meta.reInit("", true);
    std::vector<Packet> packets;
    uint64_t t = 1000;
    for (size_t count : {70000, 2, 131073, 3, 65540}) {
      for (size_t i = 0; i < count; ++i) { packets.push_back({t++, i == 0, 100}); }
    }
    const size_t track = videoTrack(meta, packets);
    expectRestored("keys of 65536 parts or more", meta, track);
  }
  {
    // Parts of 16 MiB and more: every frame of intra-only video, and the keyframe of a longer key.
    DTSC::Meta meta;
    meta.reInit("", true);
    const size_t track = videoTrack(meta,
                                    {{1000, true, 20 << 20},
                                     {1040, true, 100},
                                     {1080, true, 40 << 20},
                                     {1120, false, 100},
                                     {1160, false, 100},
                                     {1200, true, (16 << 20) - 1},
                                     {1240, true, 16 << 20},
                                     {1280, false, 100}});
    expectRestored("parts of 16 MiB or more", meta, track);
  }
  {
    // A part of 16 MiB that is not the first of its key: the key size does not tell which part holds it.
    DTSC::Meta meta;
    meta.reInit("", true);
    videoTrack(meta, {{1000, true, 100}, {1040, false, 16 << 20}, {1080, false, 100}, {1120, true, 100}});
    expectRefused("a part of 16 MiB after the first of its key", meta);
  }
  {
    // A key of 65537 parts whose last 65536 parts share one time: 1 part lasts as long as all of them.
    DTSC::Meta meta;
    meta.reInit("", true);
    std::vector<Packet> packets = {{1000, true, 100}};
    for (size_t i = 0; i < 65536; ++i) { packets.push_back({1100, false, 100}); }
    packets.push_back({1100, true, 100});
    packets.push_back({1200, false, 100});
    videoTrack(meta, packets);
    expectRefused("a key of 65537 parts of which 65536 last no time", meta);
  }
  {
    // A composition offset of more than 2^23 ms.
    DTSC::Meta meta;
    meta.reInit("", true);
    const size_t track = meta.addTrack(4, 4, 16, 1, true);
    meta.setType(track, "video");
    meta.setCodec(track, "H264");
    meta.update(1000, 0, track, 100, 0, true, 0);
    meta.update(1040, 0x800000, track, 100, 0, false, 0);
    meta.update(1080, 0, track, 100, 0, true, 0);
    expectRefused("an offset beyond 24 bits", meta);
  }
}

int main() {
  // Video at 10 fps, a keyframe every second, with a 70 s gap after 4 s and a 300 s gap after 8 s,
  // as a DVR recording with two outages stores it.
  std::vector<uint64_t> times;
  for (uint64_t t = 0; t < 4000; t += 100) { times.push_back(1000 + t); }
  for (uint64_t t = 74000; t < 78000; t += 100) { times.push_back(1000 + t); }
  for (uint64_t t = 378000; t < 382000; t += 100) { times.push_back(1000 + t); }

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
  for (uint64_t n = 0; n * 64 < 4000; ++n) { audioTimes.push_back(379000 + n * 64); }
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
      const uint64_t stored = meta.parts(c.track).getInt("duration", first + i);
      expect(stored == want, "stored part duration", stored, want);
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
  expectEq("key time for a time 20 s into the 300 s gap", keys.getTime(afterSecondGap), 1000 + 378000);

  // A cut that starts before the first gap and stops after the second one keeps all media between.
  meta.applyLimiter(1000 + 3000, 1000 + 379000);
  DTSC::Keys limited(meta.getKeys(video));
  uint64_t limitedDuration = 0;
  for (size_t k = limited.getFirstValid(); k < limited.getEndValid(); ++k) {
    limitedDuration += limited.getDuration(k);
  }
  expectEq("limited key span", limitedDuration, 376000);
  DTSC::Parts parts(meta, video);
  uint64_t limitedParts = 0;
  const size_t firstPart = limited.getFirstPart(limited.getFirstValid());
  for (size_t p = firstPart; p < firstPart + limited.getTotalPartCount(); ++p) { limitedParts += parts.getDuration(p); }
  expectEq("limited part span", limitedParts, 376000);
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
  expectEq("final part of a live track", liveParts.getDuration(liveParts.getEndValid() - 1), 70000);
  // The final key of a live track grows across a gap inside it by the full gap.
  const size_t openTrack = live.addTrack(4, 4, 16, 1, true);
  live.setType(openTrack, "video");
  live.setCodec(openTrack, "H264");
  live.update(1000, 0, openTrack, 100, 0, true, 100);
  live.update(1100, 0, openTrack, 100, 0, false, 100);
  live.update(1100 + 70000, 0, openTrack, 100, 0, false, 100);
  expectEq("open key duration across an inner gap", DTSC::Keys(live.getKeys(openTrack)).getDuration(0), 70100);

  dtshRoundTrip(meta, {{video, times}, {audio, audioTimes}});
  beyondPartField();
  restoredHeaders();

  if (failures) {
    std::cerr << failures << " failure(s)" << std::endl;
    return 1;
  }
  std::cout << "PASS part durations, times and key lookups span gaps of 65.536 s or more" << std::endl;
  return 0;
}
