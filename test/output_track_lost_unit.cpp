#include "../src/output/output.h"

#include <mist/defines.h>
#include <mist/shared_memory.h>
#include <mist/timing.h>

#include <cstdio>
#include <memory>
#include <string>
#include <unistd.h>

// An input that dies while a viewer waits for one of its pages is started again. The viewer then
// reloads the metadata of the new input, which has no tracks yet. It gives up on the page; it used to
// look the missing track up and end in an uncaught exception.

namespace {
  const uint64_t PART_MS = 40;
  const size_t KEYS = 4;
  const size_t KEYS_PER_PAGE = 2;
  const size_t PARTS_PER_KEY = 5;
  const char payload[64] = {0};

  /// A file input whose pages are listed and never loaded.
  class FileWriter : public Mist::InOutBase {
    public:
      size_t track;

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
  };

  class FileReader : public Mist::Output {
    public:
      std::unique_ptr<FileWriter> writer;
      DTSC::Meta restarted;
      Comms::Users inputUsers;
      size_t polls = 0;

      FileReader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::Output(conn, cfg, capa) {}
      void sendNext() override {}
      bool keepGoing() override { return true; }

      /// Called on every poll for the page: the input is replaced while the reader waits.
      void stats(bool) override {
        if (++polls != 3) { return; }
        writer.reset();
        restarted.reInit(streamName, true);
      }

      void attach(const std::string & name) {
        streamName = name;
        writer.reset(new FileWriter(name));
        inputUsers.reload(name, true);
        meta.reInit(name, false);
        isInitialized = true;
        targetParams["video"] = "all";
        targetParams["audio"] = "none";
        targetParams["subtitle"] = "none";
        targetParams["meta"] = "none";
        selectDefaultTracks();
      }

      bool reading() const { return userSelect.size(); }
  };

  int fail(const char *message) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
  }
} // namespace

int main() {
  DTSC::trackValidMask = TRACK_VALID_ALL;
  Util::Config cfg("track-lost");
  JSON::Value capa;
  Socket::Connection conn;
  FileReader reader(conn, cfg, capa);
  reader.attach("vodtracklost" + std::to_string(getpid()));
  if (!reader.reading()) { return fail("the reader selected no track"); }

  const uint64_t started = Util::bootMS();
  if (reader.seek(uint64_t(0))) { return fail("the reader sought into a track that is gone"); }
  if (reader.polls < 3) { return fail("the reader did not wait for the page"); }
  if (Util::bootMS() - started > 10000) { return fail("the reader waited for a track that is gone"); }
  fprintf(stderr, "reader gave up on a page of a lost track: OK\n");
  return 0;
}
