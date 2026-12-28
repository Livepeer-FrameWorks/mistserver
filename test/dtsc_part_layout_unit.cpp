#include <mist/bitfields.h>
#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/util.h>

#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

// Part tables of two layouts meet in one stream: pages and DTSH files of binaries that store a part
// duration in 16 bits and a signed offset in 16 bits, and those of binaries that store 24 and 32
// bits. Every reader reads either layout through its field descriptors and resolves every part
// duration, and a writer that resizes a track of the narrow layout keeps its values.

static int failures = 0;

static void expectEq(const char *what, int64_t got, int64_t want) {
  if (got == want) { return; }
  std::cerr << "FAIL " << what << ": got " << got << ", expected " << want << std::endl;
  ++failures;
}

static const uint64_t GAP_A = 70000;
static const uint64_t GAP_B = 300000;
// The parts before the two outages.
static const size_t BEFORE_A = 19;
static const size_t BEFORE_B = 39;

// Video at 10 fps with a keyframe every second, 70 s and 300 s outages, and an offset per part.
static std::vector<uint64_t> videoTimes() {
  std::vector<uint64_t> times;
  for (uint64_t t = 0; t < 2000; t += 100) { times.push_back(1000 + t); }
  for (uint64_t t = 0; t < 2000; t += 100) { times.push_back(1000 + 2000 + GAP_A + t); }
  for (uint64_t t = 0; t < 2000; t += 100) { times.push_back(1000 + 4000 + GAP_A + GAP_B + t); }
  return times;
}

static int64_t offsetOf(size_t i) {
  return (i % 3 == 1) ? -40 : (i % 3 == 2 ? 200 : 0);
}

static void feed(DTSC::Meta & M, size_t track, const std::vector<uint64_t> & times) {
  for (size_t i = 0; i < times.size(); ++i) {
    M.update(times[i], offsetOf(i), track, 100, 0, (times[i] - 1000) % 1000 == 0 || i == 0, 100);
  }
}

// Checks every part but the last of the track against the timeline.
static void expectTimeline(const char *what, const Util::RelAccX & parts, const Util::RelAccX & keys,
                           const std::vector<uint64_t> & times) {
  DTSC::Parts P(parts, keys);
  const size_t first = P.getFirstValid();
  expectEq(what, P.getValidCount(), times.size());
  for (size_t i = 0; i + 1 < times.size() && i < P.getValidCount(); ++i) {
    const uint64_t want = times[i + 1] - times[i];
    if (P.getDuration(first + i) != want) {
      std::cerr << "FAIL " << what << ": part " << i << " lasts " << P.getDuration(first + i) << ", expected " << want << std::endl;
      ++failures;
      return;
    }
    if (P.getOffset(first + i) != offsetOf(i)) {
      std::cerr << "FAIL " << what << ": part " << i << " has offset " << P.getOffset(first + i) << ", expected "
                << offsetOf(i) << std::endl;
      ++failures;
      return;
    }
  }
}

// Builds a part table in the layout of binaries that store a duration and an offset in 16 bits.
static void legacyLayout(Util::RelAccX & parts, uint32_t rCount) {
  parts.addField("size", RAX_32UINT);
  parts.addField("duration", RAX_16UINT);
  parts.addField("offset", RAX_16INT);
  parts.setRCount(rCount);
  parts.setReady();
}

class LayoutMeta : public DTSC::Meta {
  public:
    // Gives a track the part table of a binary that stores 16-bit durations and offsets, as such
    // a binary creates it in a track page this process then shares.
    void useLegacyParts(size_t idx) {
      DTSC::Track & t = tracks.at(idx);
      char *table = t.track.getPointer("parts");
      const uint32_t rCount = t.parts.getRCount();
      memset(table, 0, TRACK_PART_OFFSET);
      t.parts = Util::RelAccX(table, false);
      legacyLayout(t.parts, rCount);
      t.partSizeField = t.parts.getFieldData("size");
      t.partDurationField = t.parts.getFieldData("duration");
      t.partOffsetField = t.parts.getFieldData("offset");
    }
};

// A signed 24-bit field reads back negative values.
static void signedField() {
  std::vector<char> buffer(256, 0);
  Util::RelAccX table(buffer.data(), false);
  table.addField("value", RAX_24INT);
  table.setRCount(4);
  table.setReady();
  const int64_t values[] = {-40, -0x800000, 0x7FFFFF, 0};
  for (size_t i = 0; i < 4; ++i) { table.setInt("value", values[i], i); }
  table.addRecords(4);
  for (size_t i = 0; i < 4; ++i) { expectEq("signed 24-bit field", (int64_t)table.getInt("value", i), values[i]); }
}

static std::string tempPath(const char *name) {
  return "/tmp/dtsc_part_layout_" + std::to_string(getpid()) + "_" + name + ".dtsh";
}

static size_t onlyTrack(const DTSC::Meta & M) {
  std::set<size_t> valid = M.getValidTracks();
  return valid.size() == 1 ? *valid.begin() : INVALID_TRACK_ID;
}

// A header written by a binary with 16-bit part durations holds each duration modulo 65536 in its
// 24-bit fields; this one reads it without regenerating it and restores every duration.
static void legacyHeader(const std::vector<uint64_t> & times) {
  DTSC::Meta M;
  M.reInit("", true);
  const size_t track = M.addTrack(4, 4, 16, 1, true);
  M.setType(track, "video");
  M.setCodec(track, "H264");
  feed(M, track, times);
  const std::string path = tempPath("legacy");
  M.toFile(path);
  std::string data;
  {
    std::ifstream in(path, std::ios::binary);
    data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  const std::string marker("\000\005parts\002", 8);
  const size_t at = data.find(marker);
  if (at == std::string::npos) {
    std::cerr << "FAIL the header holds no part table" << std::endl;
    ++failures;
    unlink(path.c_str());
    return;
  }
  const size_t start = at + marker.size() + 4;
  const size_t count = Bit::btohl(data.data() + at + marker.size()) / DTSH_PART_SIZE;
  for (size_t i = 0; i < count; ++i) {
    char *duration = &data[start + i * DTSH_PART_SIZE + 3];
    Bit::htob24(duration, Bit::btoh24(duration) & 0xFFFF);
  }
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), data.size());
  }
  DTSC::Meta loaded("", path);
  unlink(path.c_str());
  expectEq("version of a header with 16-bit durations", loaded.version, DTSH_VERSION);
  const size_t idx = onlyTrack(loaded);
  if (idx == INVALID_TRACK_ID) {
    std::cerr << "FAIL the header with 16-bit durations holds no track" << std::endl;
    ++failures;
    return;
  }
  expectEq("stored duration from a header with 16-bit durations",
           loaded.parts(idx).getInt("duration", loaded.parts(idx).getDeleted() + BEFORE_A),
           (times[BEFORE_A + 1] - times[BEFORE_A]) & 0xFFFF);
  expectTimeline("a header with 16-bit durations", loaded.parts(idx), loaded.keys(idx), times);
}

// A binary with 16-bit part fields reads a header this one writes into its own fields.
static void legacyReader(const std::vector<uint64_t> & times) {
  DTSC::Meta M;
  M.reInit("", true);
  const size_t track = M.addTrack(4, 4, 16, 1, true);
  M.setType(track, "video");
  M.setCodec(track, "H264");
  feed(M, track, times);
  const std::string path = tempPath("reader");
  M.toFile(path);
  DTSC::Meta loaded("", path);
  unlink(path.c_str());
  const size_t idx = onlyTrack(loaded);
  if (idx == INVALID_TRACK_ID) {
    std::cerr << "FAIL the header holds no track" << std::endl;
    ++failures;
    return;
  }
  const Util::RelAccX & parts = loaded.parts(idx);
  const size_t count = parts.getPresent();
  std::vector<char> buffer(TRACK_PART_OFFSET + 8 * count, 0);
  Util::RelAccX narrow(buffer.data(), false);
  legacyLayout(narrow, count);
  // The 24-bit values of the file, as the loader of such a binary stores them in its fields.
  std::vector<uint64_t> vals(count);
  const char *names[] = {"size", "duration", "offset"};
  for (const char *name : names) {
    for (size_t i = 0; i < count; ++i) { vals[i] = parts.getInt(name, parts.getDeleted() + i) & 0xFFFFFF; }
    narrow.setInts(name, vals.data(), count);
  }
  narrow.addRecords(count);
  expectTimeline("a header read into 16-bit fields", narrow, loaded.keys(idx), times);
}

// Readers attach pages of either layout; a writer that grows a narrow track page moves it to the
// current layout and keeps every value.
static void sharedPages(const std::vector<uint64_t> & times) {
  const std::string stream = "pl" + std::to_string(getpid());
  LayoutMeta writer;
  writer.reInit(stream, true);
  // Room for every part and key of the timeline: an automatic resize would move the narrow page
  // to the current layout before the reader attaches.
  const size_t legacy = writer.addTrack(16, 16, 64, 4, true);
  writer.setType(legacy, "video");
  writer.setCodec(legacy, "H264");
  writer.useLegacyParts(legacy);
  const size_t current = writer.addTrack(16, 16, 64, 4, true);
  writer.setType(current, "video");
  writer.setCodec(current, "H264");
  // The timeline up to the 300 s outage, whose part the writer stores after the resize.
  const std::vector<uint64_t> half(times.begin(), times.begin() + BEFORE_B + 1);
  feed(writer, legacy, half);
  feed(writer, current, half);

  DTSC::Meta reader;
  reader.reInit(stream, false, false);
  reader.reloadReplacedPagesIfNeeded();
  expectEq("reader's duration width of the narrow page", reader.parts(legacy).getFieldData("duration").size, 2);
  expectEq("reader's duration width of the current page", reader.parts(current).getFieldData("duration").size, 3);
  expectTimeline("reader of the narrow page", reader.parts(legacy), reader.keys(legacy), half);
  expectTimeline("reader of the current page", reader.parts(current), reader.keys(current), half);

  const uint32_t parts = writer.parts(legacy).getRCount();
  writer.resizeTrack(legacy, writer.fragments(legacy).getRCount(), writer.keys(legacy).getRCount(), parts * 2,
                     writer.pages(legacy).getRCount(), "test");
  for (size_t i = BEFORE_B + 1; i < times.size(); ++i) {
    writer.update(times[i], offsetOf(i), legacy, 100, 0, (times[i] - 1000) % 1000 == 0, 100);
    writer.update(times[i], offsetOf(i), current, 100, 0, (times[i] - 1000) % 1000 == 0, 100);
  }
  reader.reloadReplacedPagesIfNeeded();
  expectEq("reader's duration width of the resized page", reader.parts(legacy).getFieldData("duration").size, 3);
  expectEq("stored duration of the 300 s gap after the resize",
           reader.parts(legacy).getInt("duration", reader.parts(legacy).getDeleted() + BEFORE_B),
           times[BEFORE_B + 1] - times[BEFORE_B]);
  expectTimeline("reader of the resized page", reader.parts(legacy), reader.keys(legacy), times);
  expectTimeline("reader of the current page after both grew", reader.parts(current), reader.keys(current), times);
}

int main() {
  const std::vector<uint64_t> times = videoTimes();
  signedField();
  legacyHeader(times);
  legacyReader(times);
  sharedPages(times);
  if (failures) {
    std::cerr << failures << " failure(s)" << std::endl;
    return 1;
  }
  std::cout << "PASS part tables of either layout resolve every part duration and offset" << std::endl;
  return 0;
}
