#include "../src/output/output.h"

#include <mist/config.h>
#include <mist/defines.h>
#include <mist/timing.h>

#include <cinttypes>
#include <cstdio>
#include <string>
#include <unistd.h>

// A process reads a live source in one thread and writes its own track in another, as Thumbs does.
// The time it spends waiting for its source is no lateness of its track, however much of the source
// it has read by the time it writes its next packet. The time it takes over source it could read
// is lateness, whether the source runs in real time or was handed over at once after a feed pause,
// and whether the process spends it in its reader or in its writer.

namespace {
  const char payload[16] = {0};
  const uint64_t FRAME_MS = 40;
  const uint64_t KEY_MS = 2000;
  int failures = 0;

  /// Writes one video track of a live stream; in a process this measures its jitter as that of a
  /// track the process makes.
  class LiveWriter : public Mist::InOutBase {
    public:
      DTSC::Meta live;
      size_t video;

      explicit LiveWriter(const std::string & name) {
        streamName = name;
        standAlone = true;
        live.reInit(name, true);
        live.setLive(true);
        video = live.addTrack();
        live.setID(video, 1);
        live.setType(video, "video");
        live.setCodec(video, "H264");
        live.setWidth(video, 320);
        live.setHeight(video, 180);
      }

      void put(uint64_t time, bool key) { bufferLivePacket(time, 0, video, payload, sizeof(payload), 0, key, live); }
  };

  class SourceReader : public Mist::Output {
    public:
      SourceReader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::Output(conn, cfg, capa) {}
      void sendNext() override {}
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
        sentHeader = true;
      }

      /// One step of the read loop: whether it read a packet.
      bool step() {
        thisBootMs = Util::bootMS();
        return !prepareNext() && thisPacket;
      }
      uint64_t time() const { return thisTime; }
  };

  /// A source, and a process that read all of its first 10 s and wrote a packet for each key of it and for its end.
  class Process {
    public:
      LiveWriter source;
      Comms::Users sourceUsers;
      IPC::sharedPage sourceState;
      LiveWriter made;
      SourceReader reader;
      uint64_t sourceMs;

      Process(const std::string & name, Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa)
        : source(name), made(name + "made"), reader(conn, cfg, capa), sourceMs(0) {
        sourceUsers.reload(name, true);
        char pageName[NAME_BUFFER_SIZE];
        snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_STATE, name.c_str());
        sourceState.init(pageName, STRMSTATE_PAGE_LEN, true);
        sourceState.mapped[0] = STRMSTAT_READY;
        feed(10000);
        reader.attach(name);
        for (int waits = 0; waits < 3;) {
          if (!reader.step()) {
            ++waits;
            continue;
          }
          if (!(reader.time() % KEY_MS)) { write(reader.time()); }
        }
        write(sourceMs - FRAME_MS);
      }

      /// The source goes on up to `endMs` at once.
      void feed(uint64_t endMs) {
        Util::Config::binaryType = Util::INPUT;
        for (; sourceMs < endMs; sourceMs += FRAME_MS) { source.put(sourceMs, !(sourceMs % KEY_MS)); }
        Util::Config::binaryType = Util::PROCESS;
      }

      /// The process reads whatever its source has.
      void read() {
        for (int waits = 0; waits < 3;) {
          if (!reader.step()) { ++waits; }
        }
      }

      /// The process keeps asking for more of a source that has none, for `ms`.
      void wait(uint64_t ms) {
        const uint64_t end = Util::bootMS() + ms;
        while (Util::bootMS() < end) {
          reader.step();
          Util::sleep(20);
        }
      }

      void write(uint64_t ms) { made.put(ms, true); }
      uint64_t jitter() { return made.live.getMinKeepAway(made.video); }
  };

  void check(bool ok, const char *what, uint64_t jitter) {
    fprintf(stderr, "%s: %s: jitter %" PRIu64 " ms\n", ok ? "OK" : "FAIL", what, jitter);
    if (!ok) { ++failures; }
  }
} // namespace

int main() {
  DTSC::trackValidMask = TRACK_VALID_ALL;
  Util::Config::binaryType = Util::PROCESS;
  Util::Config cfg("process-jitter-source-wait");
  JSON::Value capa;
  Socket::Connection conn;
  const std::string name = "procjitter" + std::to_string(getpid());
  {
    Process p(name + "pause", conn, cfg, capa);
    check(p.jitter() < 1000, "a source read as fast as it comes", p.jitter());
    // Each time the feed resumes the process reads all it gets before it wrote the first of it.
    for (int pause = 0; pause < 2; ++pause) {
      const uint64_t resumedAt = p.sourceMs;
      p.wait(5000);
      p.feed(resumedAt + 10000);
      p.read();
      p.write(resumedAt);
      p.write(resumedAt + 8000);
    }
    check(p.jitter() < 1000, "a feed pause, then a source read ahead of the first packet made of it", p.jitter());
  }
  {
    Process p(name + "slow", conn, cfg, capa);
    p.wait(1000);
    p.feed(14000);
    p.read();
    Util::sleep(2500);
    p.write(10000);
    check(p.jitter() >= 2000 && p.jitter() < 3000, "a packet 2.5 s in the making after a feed pause", p.jitter());
  }
  {
    Process p(name + "live", conn, cfg, capa);
    // The source runs in real time and the process reads along, waiting for each frame.
    for (int frame = 0; frame < 60; ++frame) {
      p.feed(p.sourceMs + FRAME_MS);
      p.read();
      Util::sleep(FRAME_MS);
    }
    p.write(10000);
    check(p.jitter() >= 1900, "a packet 2.4 s behind a source in real time", p.jitter());
  }
  {
    Process p(name + "busy", conn, cfg, capa);
    p.feed(10080);
    while (!p.reader.step()) {}
    // The reader works on one packet while its source goes on in real time.
    Util::sleep(2500);
    p.feed(12600);
    p.read();
    p.write(10040);
    check(p.jitter() >= 1900, "a packet its reader worked on for 2.5 s", p.jitter());
  }
  return failures ? 1 : 0;
}
