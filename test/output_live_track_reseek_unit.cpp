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

// A live stream with a video and an audio track whose producer goes on, and an Opus track a
// process transcodes from the audio. The process stops: the reader plays the Opus track's last
// packet and waits at its end. A reader that does not add tracks between packets (RTMP, FLV, WebM
// and other progressive outputs) still reselects the stream's tracks: a new track appears and
// the reader seeks its tracks again at their buffered positions; then the process comes back and
// writes more. None of this plays a packet a second time, and no packet is left out. A viewer
// seek back to an earlier time starts a new pass, which plays the media from there once more.

namespace {
  const char payload[16] = {0};
  const uint64_t OPUS_END = 600;
  const uint64_t FIRST_END = 1000;
  const uint64_t OPUS_BACK = 620;
  const uint64_t SECOND_END = 1400;
  const uint64_t SEEK_BACK = 200;

  class LiveWriter : public Mist::InOutBase {
    public:
      DTSC::Meta live;
      size_t video, audio, opus;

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
        audio = addAudio(2, "AAC");
        opus = addAudio(3, "opus");
        live.setSourceTrack(opus, audio);
      }

      size_t addAudio(size_t id, const char *codec) {
        const size_t track = live.addTrack();
        live.setID(track, id);
        live.setType(track, "audio");
        live.setCodec(track, codec);
        live.setRate(track, 48000);
        live.setChannels(track, 2);
        live.setSize(track, 16);
        return track;
      }

      void put(size_t track, uint64_t time, bool key) {
        bufferLivePacket(time, 0, track, payload, sizeof(payload), 0, key, live);
      }
  };

  class ReseekReader : public Mist::Output {
    public:
      ReseekReader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::Output(conn, cfg, capa) {}
      void sendNext() override {}
      bool keepGoing() override { return true; }
      void stats(bool) override {}

      /// Per pass (a viewer seek starts the next one), the packets the reader sent.
      std::vector<std::vector<std::pair<size_t, uint64_t>>> passes;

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
        passes.resize(1);
      }

      bool reading() const { return userSelect.size(); }
      bool selected(size_t track) const { return userSelect.count(track); }

      /// A viewer seek: a new pass starts at pos.
      void seekTo(uint64_t pos) {
        seek(pos);
        passes.resize(passes.size() + 1);
      }

      /// One step of a progressive output: follow the stream's metadata, reselect its tracks, then
      /// send the next packet if there is one.
      void step() {
        thisBootMs = Util::bootMS();
        meta.reloadReplacedPagesIfNeeded();
        selectDefaultTracks();
        const size_t wait = prepareNext();
        if (!wait && thisPacket) { passes.back().push_back(std::make_pair(thisIdx, thisTime)); }
      }

      bool sent(size_t track, uint64_t time) const {
        for (const auto & packet : passes.back()) {
          if (packet.first == track && packet.second == time) { return true; }
        }
        return false;
      }

      void steps(int count) {
        for (int step = 0; step < count && reading(); ++step) { this->step(); }
      }
  };

  int fail(const char *message) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
  }

  const char *trackName(const LiveWriter & writer, size_t track) {
    if (track == writer.video) { return "video"; }
    if (track == writer.audio) { return "audio"; }
    if (track == writer.opus) { return "opus"; }
    return "added";
  }

  /// Fails on a packet sent twice in one pass, or on a packet of want that the pass left out.
  bool checkPass(const LiveWriter & writer, size_t pass, const std::vector<std::pair<size_t, uint64_t>> & played,
                 const std::set<std::pair<size_t, uint64_t>> & want) {
    bool ok = true;
    std::set<std::pair<size_t, uint64_t>> seen;
    for (const auto & packet : played) {
      if (!seen.insert(packet).second) {
        fprintf(stderr, "FAIL: pass %zu played the packet at %" PRIu64 " ms of the %s track a second time\n", pass,
                packet.second, trackName(writer, packet.first));
        ok = false;
      }
    }
    for (const auto & packet : want) {
      if (!seen.count(packet)) {
        fprintf(stderr, "FAIL: pass %zu never played the packet at %" PRIu64 " ms of the %s track\n", pass,
                packet.second, trackName(writer, packet.first));
        ok = false;
      }
    }
    return ok;
  }
} // namespace

int main() {
  DTSC::trackValidMask = TRACK_VALID_ALL;
  const std::string name = "livetrackreseek" + std::to_string(getpid());
  LiveWriter writer(name);
  Comms::Users bufferUsers;
  bufferUsers.reload(name, true);
  std::set<std::pair<size_t, uint64_t>> written;
  auto write = [&](size_t track, uint64_t time, bool key) {
    writer.put(track, time, key);
    written.insert(std::make_pair(track, time));
  };
  for (uint64_t t = 0; t <= FIRST_END; t += 20) {
    if (!(t % 40)) { write(writer.video, t, !t); }
    write(writer.audio, t, true);
    if (t <= OPUS_END) { write(writer.opus, t, true); }
  }
  // The transcoding process stops; the producer of the video and audio tracks goes on.
  writer.live.breakClaim(writer.opus);

  Util::Config cfg("live-track-reseek");
  JSON::Value capa;
  Socket::Connection conn;
  ReseekReader reader(conn, cfg, capa);
  reader.attach(name);
  if (!reader.selected(writer.video) || !reader.selected(writer.audio) || !reader.selected(writer.opus)) {
    return fail("the reader did not select all three tracks");
  }
  for (int step = 0; step < 2000 && reader.reading() && !reader.sent(writer.opus, OPUS_END); ++step) { reader.step(); }
  if (!reader.sent(writer.opus, OPUS_END)) { return fail("the reader did not send the last Opus packet"); }
  // The Opus track waits at its end.
  reader.steps(50);
  if (!reader.selected(writer.opus)) { return fail("the reader dropped the Opus track while the stream went on"); }

  // Another track appears: the reader adds it and seeks its tracks again where they stand.
  const size_t added = writer.addAudio(4, "AAC");
  for (uint64_t t = 0; t <= FIRST_END; t += 20) { writer.put(added, t, true); }
  reader.steps(50);
  if (!reader.selected(added)) { return fail("the reader did not add the new track"); }
  if (!checkPass(writer, 0, reader.passes[0], {})) {
    return fail("seeking the tracks again for the new track played a packet a second time");
  }

  // The process comes back and writes more Opus packets, then all producers write on.
  writer.live.claimTrack(writer.opus, true);
  for (uint64_t t = OPUS_BACK; t <= FIRST_END; t += 20) { write(writer.opus, t, true); }
  reader.steps(200);
  for (uint64_t t = FIRST_END + 20; t <= SECOND_END; t += 20) {
    if (!(t % 40)) { write(writer.video, t, false); }
    write(writer.audio, t, true);
    write(writer.opus, t, true);
    writer.put(added, t, true);
  }
  reader.steps(1000);
  std::set<std::pair<size_t, uint64_t>> wantFirst;
  for (const auto & packet : written) {
    if (packet.second < SECOND_END) { wantFirst.insert(packet); }
  }
  bool ok = checkPass(writer, 0, reader.passes[0], wantFirst);

  // The viewer seeks back; the stream's source ends, so the reader plays out to the end.
  reader.seekTo(SEEK_BACK);
  writer.live.breakClaim(writer.video);
  writer.live.breakClaim(writer.audio);
  writer.live.breakClaim(writer.opus);
  writer.live.breakClaim(added);
  reader.steps(4000);
  if (reader.reading()) { return fail("the reader did not end with the stream"); }
  std::set<std::pair<size_t, uint64_t>> wantSecond;
  for (const auto & packet : written) {
    if (packet.second >= SEEK_BACK) { wantSecond.insert(packet); }
  }
  ok &= checkPass(writer, 1, reader.passes[1], wantSecond);
  if (!ok) { return 1; }
  fprintf(stderr, "a live reader that seeks its tracks again played every packet once per pass: OK\n");
  return 0;
}
