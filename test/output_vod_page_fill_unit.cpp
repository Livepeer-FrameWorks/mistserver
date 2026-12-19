#include "../src/output/output.h"

#include <mist/defines.h>
#include <mist/shared_memory.h>
#include <mist/timing.h>

#include <cinttypes>
#include <cstdio>
#include <string>
#include <unistd.h>
#include <vector>

// A reader of a file reads a page while its input still writes it. When the reader caught up with
// the write on the last key of that page, the next key is on the next page, but the next packet is
// the rest of this one: the reader waits for it instead of reading on at the next page, which would
// skip the end of the page. Here the next page is loaded already, as another reader can have it.

namespace {
  const uint64_t PART_MS = 40;
  const size_t PARTS_PER_KEY = 5;
  const size_t KEYS = 4;
  const size_t KEYS_PER_PAGE = 2;
  const size_t WRITTEN_FIRST = 7; // of the 10 parts of page 0: up to the third part of its last key
  const char payload[64] = {0};

  class FileWriter : public Mist::InOutBase {
    public:
      size_t track;
      IPC::sharedPage pages[KEYS / KEYS_PER_PAGE];
      size_t written[KEYS / KEYS_PER_PAGE] = {0, 0};

      explicit FileWriter(const std::string & name) {
        streamName = name;
        standAlone = true;
        meta.reInit(name, true);
        meta.setVod(true);
        track = meta.addTrack();
        meta.setID(track, 1);
        meta.setType(track, "video");
        meta.setCodec(track, "H264");
        meta.setWidth(track, 320);
        meta.setHeight(track, 180);
        for (size_t part = 0; part < KEYS * PARTS_PER_KEY; ++part) {
          meta.update(part * PART_MS, 0, track, sizeof(payload), part * sizeof(payload), !(part % PARTS_PER_KEY));
        }
        Util::RelAccX & tPages = meta.pages(track);
        DTSC::Keys keys(meta.keys(track));
        for (size_t page = 0; page < KEYS / KEYS_PER_PAGE; ++page) {
          const size_t firstKey = page * KEYS_PER_PAGE;
          tPages.setInt("firstkey", firstKey, page);
          tPages.setInt("firsttime", keys.getTime(firstKey), page);
          tPages.setInt("keycount", KEYS_PER_PAGE, page);
          tPages.setInt("parts", KEYS_PER_PAGE * PARTS_PER_KEY, page);
          tPages.setInt("size", 4096, page);
          tPages.setInt("lastkeytime", keys.getTime(firstKey + KEYS_PER_PAGE - 1), page);
          tPages.addRecords(1);
        }
      }

      bool load(size_t page, size_t parts) {
        if (!pages[page] && !bufferStart(track, page * KEYS_PER_PAGE, pages[page], meta)) { return false; }
        for (; written[page] < parts; ++written[page]) {
          const size_t part = page * KEYS_PER_PAGE * PARTS_PER_KEY + written[page];
          if (!bufferNext(part * PART_MS, 0, track, payload, sizeof(payload), part * sizeof(payload),
                          !(part % PARTS_PER_KEY), pages[page], meta)) {
            return false;
          }
        }
        return true;
      }
  };

  class FileReader : public Mist::Output {
    public:
      FileReader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::Output(conn, cfg, capa) {}
      void sendNext() override {}
      // No viewer connection: the reader runs for as long as the test steps it.
      bool keepGoing() override { return true; }
      void stats(bool) override {}

      void attach(const std::string & name) {
        streamName = name;
        meta.reInit(name, false);
        isInitialized = true;
        targetParams["video"] = "all";
        targetParams["audio"] = "none";
        targetParams["subtitle"] = "none";
        targetParams["meta"] = "none";
        selectDefaultTracks();
        seek(uint64_t(0));
      }

      bool reading() const { return userSelect.size(); }

      /// Steps the reader until it returns a packet (true) or waits for data (false).
      bool next(uint64_t & time) {
        for (int tries = 0; tries < 100; ++tries) {
          thisBootMs = Util::bootMS();
          const size_t wait = prepareNext();
          // The last packet of the file comes with the end of its track.
          if (!wait && thisPacket) {
            time = thisTime;
            return true;
          }
          if (!reading()) { return false; }
          if (wait > 1) { return false; }
        }
        return false;
      }
  };

  int fail(const char *message) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
  }
} // namespace

int main() {
  DTSC::trackValidMask = TRACK_VALID_ALL;
  const std::string name = "vodpagefill" + std::to_string(getpid());
  FileWriter writer(name);
  if (!writer.load(1, KEYS_PER_PAGE * PARTS_PER_KEY)) { return fail("could not load the second page"); }
  if (!writer.load(0, WRITTEN_FIRST)) { return fail("could not start loading the first page"); }
  Comms::Users inputUsers;
  inputUsers.reload(name, true);

  Util::Config cfg("vod-page-fill");
  JSON::Value capa;
  Socket::Connection conn;
  FileReader reader(conn, cfg, capa);
  reader.attach(name);

  std::vector<uint64_t> times;
  uint64_t time = 0;
  for (int round = 0; round < 50 && times.size() < WRITTEN_FIRST; ++round) {
    if (reader.next(time)) { times.push_back(time); }
  }
  if (times.size() != WRITTEN_FIRST) { return fail("reader did not return the written part of the first page"); }
  // The reader reached the write on the first page; it may poll for the rest a while.
  for (int round = 0; round < 5; ++round) {
    if (reader.next(time)) { times.push_back(time); }
  }
  writer.load(0, KEYS_PER_PAGE * PARTS_PER_KEY);
  for (int round = 0; round < 200 && times.size() < KEYS * PARTS_PER_KEY && reader.reading(); ++round) {
    if (reader.next(time)) {
      times.push_back(time);
    } else {
      Util::sleep(10);
    }
  }
  bool ok = times.size() == KEYS * PARTS_PER_KEY;
  for (size_t i = 0; ok && i < times.size(); ++i) { ok = times[i] == i * PART_MS; }
  if (!ok) {
    fprintf(stderr, "reader returned:");
    for (uint64_t t : times) { fprintf(stderr, " %" PRIu64, t); }
    fprintf(stderr, "\n");
    return fail("the reader skipped the rest of the page its input was writing and read on at the next page");
  }
  fprintf(stderr, "reader waited for the rest of the page being written: OK\n");
  return 0;
}
