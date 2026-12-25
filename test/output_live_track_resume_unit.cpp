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

// A live stream whose source ended plays out: the reader drops its video track, which ends first,
// and sends the last audio packet. Then the producer claims the stream's tracks again, before it
// writes new data. The reader adds the video track back and seeks its tracks again; once new
// packets arrive it continues with them. It never sends a packet it already sent: not the last
// video packet, which the video track resumes after, and not the last audio packet, at which the
// audio track waits for more.

namespace {
  const char payload[16] = {0};
  const uint64_t VIDEO_END = 400;
  const uint64_t AUDIO_END = 900;
  const uint64_t RESUME_START = 920;
  const uint64_t RESUME_END = 1300;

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

  class ResumeReader : public Mist::Output {
    public:
      ResumeReader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::Output(conn, cfg, capa) {}
      void sendNext() override {}
      bool keepGoing() override { return true; }
      void stats(bool) override {}
      bool addsLiveTracksMidStream() const override { return true; }

      std::vector<std::pair<size_t, uint64_t>> played;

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

      /// One step of a TS output: reselect the tracks, then send the next packet if there is one.
      void step() {
        thisBootMs = Util::bootMS();
        selectDefaultTracks();
        const size_t wait = prepareNext();
        if (!wait && thisPacket) {
          lastSentMs[thisIdx] = thisTime;
          played.push_back(std::make_pair(thisIdx, thisTime));
        }
      }

      bool sent(size_t track, uint64_t time) const {
        for (const auto & packet : played) {
          if (packet.first == track && packet.second == time) { return true; }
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
  const std::string name = "livetrackresume" + std::to_string(getpid());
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

  Util::Config cfg("live-track-resume");
  JSON::Value capa;
  Socket::Connection conn;
  ResumeReader reader(conn, cfg, capa);
  reader.attach(name);
  if (!reader.selected(writer.video) || !reader.selected(writer.audio)) {
    return fail("the reader did not select both tracks");
  }
  // Play out up to and including the last audio packet; the video track ends before it.
  for (int step = 0; step < 2000 && reader.reading() && !reader.sent(writer.audio, AUDIO_END); ++step) {
    reader.step();
  }
  if (!reader.sent(writer.audio, AUDIO_END)) { return fail("the reader did not send the last audio packet"); }
  if (reader.selected(writer.video)) { return fail("the reader did not drop the played-out video track"); }

  // The producer comes back and claims the tracks; no new data has arrived yet.
  writer.live.claimTrack(writer.video, true);
  writer.live.claimTrack(writer.audio, true);
  for (int step = 0; step < 50 && reader.reading(); ++step) { reader.step(); }
  if (!reader.reading()) { return fail("the reader ended while the producer was back"); }
  if (!reader.selected(writer.video)) { return fail("the reader did not add the video track back"); }

  // New data arrives.
  for (uint64_t t = RESUME_START; t <= RESUME_END; t += 20) {
    if (!(t % 40)) {
      writer.put(writer.video, t, t == RESUME_START);
      written.insert(std::make_pair(writer.video, t));
    }
    writer.put(writer.audio, t, true);
    written.insert(std::make_pair(writer.audio, t));
  }
  // The producer ends again, so the reader plays the new data out to its end.
  writer.live.breakClaim(writer.video);
  writer.live.breakClaim(writer.audio);
  for (int step = 0; step < 4000 && reader.reading(); ++step) { reader.step(); }
  if (reader.reading()) { return fail("the reader did not end with the stream"); }

  std::set<std::pair<size_t, uint64_t>> seen;
  bool playedTwice = false;
  for (const auto & packet : reader.played) {
    if (!seen.insert(packet).second) {
      fprintf(stderr, "FAIL: the packet at %" PRIu64 " ms of %s track %zu was played twice\n", packet.second,
              packet.first == writer.video ? "video" : "audio", packet.first);
      playedTwice = true;
    }
  }
  if (playedTwice) { return 1; }
  for (const auto & packet : written) {
    if (!seen.count(packet)) {
      fprintf(stderr, "FAIL: the packet at %" PRIu64 " ms of %s track %zu was never played (played %zu of %zu)\n",
              packet.second, packet.first == writer.video ? "video" : "audio", packet.first, seen.size(), written.size());
      return 1;
    }
  }
  if (seen.size() != written.size()) {
    fprintf(stderr, "FAIL: played %zu packets that were never written\n", seen.size() - written.size());
    return 1;
  }
  fprintf(stderr, "every packet of a live stream whose producer came back played once: OK\n");
  return 0;
}
