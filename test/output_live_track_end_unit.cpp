#include "../src/output/output.h"

#include <mist/defines.h>
#include <mist/timing.h>

#include <cinttypes>
#include <cstdio>
#include <set>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

// A live stream whose source ended plays out to its last packet. Its audio lasts longer than its
// video: the reader drops the played-out video track while audio packets are still left. A TS
// output reselects the stream's tracks between packets, to add a track that appears mid-stream;
// that must not add the ended video track back, which would play its last frame, and the audio
// packet the reader stands at, a second time.

namespace {
  const char payload[16] = {0};
  const uint64_t VIDEO_END = 400;
  const uint64_t AUDIO_END = 900;

  class LiveWriter : public Mist::InOutBase {
    public:
      DTSC::Meta live;
      size_t video, audio;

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
        audio = live.addTrack();
        live.setID(audio, 2);
        live.setType(audio, "audio");
        live.setCodec(audio, "AAC");
        live.setRate(audio, 48000);
        live.setChannels(audio, 2);
        live.setSize(audio, 16);
      }

      void put(size_t track, uint64_t time, bool key) {
        bufferLivePacket(time, 0, track, payload, sizeof(payload), 0, key, live);
      }
  };

  class EndReader : public Mist::Output {
    public:
      EndReader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::Output(conn, cfg, capa) {}
      void sendNext() override {}
      bool keepGoing() override { return true; }
      void stats(bool) override {}
      bool addsLiveTracksMidStream() const override { return true; }

      void attach(const std::string & name) {
        streamName = name;
        meta.reInit(name, false);
        isInitialized = true;
        targetParams["video"] = "all";
        targetParams["audio"] = "all";
        targetParams["subtitle"] = "none";
        targetParams["meta"] = "none";
        selectDefaultTracks();
        seek(uint64_t(0));
        sentHeader = true;
      }

      bool reading() const { return userSelect.size(); }
      bool selected(size_t track) const { return userSelect.count(track); }

      /// Plays the stream to its end as a TS output does, reselecting the tracks after every
      /// packet. Returns every packet played, as track and time, in order.
      std::vector<std::pair<size_t, uint64_t>> playOut(bool & videoEnded, size_t videoTrack) {
        std::vector<std::pair<size_t, uint64_t>> played;
        videoEnded = false;
        for (int step = 0; step < 2000 && reading(); ++step) {
          thisBootMs = Util::bootMS();
          selectDefaultTracks();
          if (!videoEnded && !selected(videoTrack)) { videoEnded = true; }
          const size_t wait = prepareNext();
          if (!wait && thisPacket) {
            lastSentMs[thisIdx] = thisTime;
            played.push_back(std::make_pair(thisIdx, thisTime));
          }
        }
        return played;
      }
  };

  int fail(const char *message) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
  }
} // namespace

int main() {
  DTSC::trackValidMask = TRACK_VALID_ALL;
  const std::string name = "livetrackend" + std::to_string(getpid());
  LiveWriter writer(name);
  Comms::Users bufferUsers;
  bufferUsers.reload(name, true);
  std::set<std::pair<size_t, uint64_t>> written;
  for (uint64_t t = 0; t <= AUDIO_END; t += 20) {
    if (t <= VIDEO_END && !(t % 40)) {
      writer.put(writer.video, t, !t);
      written.insert(std::make_pair(writer.video, t));
    }
    writer.put(writer.audio, t, true);
    written.insert(std::make_pair(writer.audio, t));
  }
  // The source ended: no producer claims a track of the stream any more, as the buffer leaves them.
  writer.live.breakClaim(writer.video);
  writer.live.breakClaim(writer.audio);

  Util::Config cfg("live-track-end");
  JSON::Value capa;
  Socket::Connection conn;
  EndReader reader(conn, cfg, capa);
  reader.attach(name);
  if (!reader.selected(writer.video) || !reader.selected(writer.audio)) {
    return fail("the reader did not select both tracks");
  }
  bool videoEnded = false;
  const std::vector<std::pair<size_t, uint64_t>> played = reader.playOut(videoEnded, writer.video);
  if (reader.reading()) { return fail("the reader did not end with the stream"); }
  std::set<std::pair<size_t, uint64_t>> seen;
  for (const auto & packet : played) {
    if (!seen.insert(packet).second) {
      fprintf(stderr, "FAIL: the packet at %" PRIu64 " ms of %s track %zu was played twice\n", packet.second,
              packet.first == writer.video ? "video" : "audio", packet.first);
      return 1;
    }
  }
  if (seen != written) {
    fprintf(stderr, "FAIL: played %zu of %zu packets\n", seen.size(), written.size());
    return 1;
  }
  if (!videoEnded) { return fail("the video track did not end before the audio track"); }
  fprintf(stderr, "every packet of a live stream that ended played once: OK\n");
  return 0;
}
