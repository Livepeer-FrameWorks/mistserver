#include "../src/output/output_mp4.h"

#include <mist/mp4_generic.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>
#include <unistd.h>

class MP4InitProbe : public Mist::OutMP4 {
  public:
    bool recordingProbe = false;
    bool isRecording() override { return recordingProbe; }
    MP4InitProbe(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::OutMP4(conn, cfg, capa) {}
    void fileHeaderWaitsForAudio(bool arrives, bool selected) {
      recordingProbe = true;
      streamName = "mp4initwait" + std::to_string(getpid()) + (arrives ? "ready" : "missing") + (selected ? "selected" : "none");
      DTSC::Meta writer;
      writer.reInit(streamName, true);
      writer.setLive(true);
      const size_t video = writer.addTrack();
      writer.setID(video, 1);
      writer.setType(video, "video");
      writer.setCodec(video, "H264");
      writer.setWidth(video, 320);
      writer.setHeight(video, 180);
      writer.update(0, 0, video, 100, 0, true, 100);
      const size_t audio = writer.addTrack();
      writer.setID(audio, 2);
      writer.setType(audio, "audio");
      writer.setCodec(audio, "EAC-3");
      writer.setRate(audio, 48000);
      writer.setChannels(audio, 6);
      writer.validateTrack(audio);
      Comms::Users bufferUsers;
      bufferUsers.reload(streamName, true);
      meta.reInit(streamName, false);
      meta.ignorePid(0);
      isInitialized = true;
      targetParams["video"] = "all";
      targetParams["audio"] = selected ? "all" : "none";
      targetParams["subtitle"] = "none";
      targetParams["meta"] = "none";
      userSelect[video];
      std::thread arrive([&]() {
        if (!arrives) { return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        writer.setInit(audio, std::string("\x02\x00\x20\x3f\x00", 5));
        writer.update(0, 0, audio, 100, 0, true, 32);
      });
      const auto start = std::chrono::steady_clock::now();
      sendHeader();
      const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
      arrive.join();
      assert(elapsed < 2500);
      if (!selected) { assert(elapsed < 500); }
      if (!arrives && selected) { assert(elapsed >= 1400); }
      if (fileHeaderTracks.count(audio) != (arrives && selected)) {
        fprintf(stderr, "recording selected the wrong EAC-3 tracks after its bounded setup wait\n");
        exit(1);
      }
    }
    void vodSelectionAfterSeek() {
      streamName = "vodseek" + std::to_string(getpid());
      DTSC::Meta writer;
      writer.reInit(streamName, true);
      writer.setVod(true);
      size_t video = INVALID_TRACK_ID;
      for (const std::string & type : {std::string("video"), std::string("audio")}) {
        const size_t track = writer.addTrack(0, 0, 0, 0, true, 4);
        writer.setID(track, track + 1);
        writer.setType(track, type);
        writer.setCodec(track, type == "video" ? "H264" : "AAC");
        if (type == "video") { video = track; }
        writer.storeFrame(track, 0, "data", 4);
        writer.storeFrame(track, 40, "data", 4);
        writer.validateTrack(track);
      }
      Comms::Users bufferUsers;
      bufferUsers.reload(streamName, true);
      meta.reInit(streamName, false);
      meta.ignorePid(0);
      isInitialized = true;
      targetParams["video"] = "all";
      targetParams["audio"] = "all";
      targetParams["subtitle"] = "none";
      targetParams["meta"] = "none";
      selectDefaultTracks();
      assert(userSelect.count(video));
      vodDrainedTracks.insert(video);
      dropTrack(video, "end of non-live track reached", false);
      selectDefaultTracks();
      assert(!userSelect.count(video));
      seek(uint64_t(0));
      if (!userSelect.count(video)) {
        fprintf(stderr, "an explicit VOD seek must immediately restore its consumed video track\n");
        exit(1);
      }
      userSelect.clear();
      stop();
      isInitialized = false;
    }
    void missingSampleOrderFails() {
      recordingProbe = true;
      assert(isRecording());
      meta.reInit("", true);
      meta.setVod(true);
      const size_t video = meta.addTrack();
      meta.setID(video, 1);
      meta.setType(video, "video");
      meta.setCodec(video, "H264");
      meta.update(0, 0, video, 4, 0, true, 40);
      thisIdx = video;
      thisPacket.genericFill(0, 0, 1, "data", 4, 0, true);
      sortSet.clear();
      fileSize = 100;
      currPos = 20;
      Util::exitReason[0] = 0;
      sendNext();
      if (std::string(Util::exitReason).find("MP4 packet order is unavailable") == std::string::npos) {
        fprintf(stderr, "missing MP4 sample order silently truncated a recording before its declared end\n");
        exit(1);
      }
    }
    void bframeDuration(bool preroll = false) {
      meta.reInit("", true);
      meta.setVod(true);
      const size_t video = meta.addTrack();
      meta.setID(video, 1);
      meta.setType(video, "video");
      meta.setCodec(video, "H264");
      meta.setWidth(video, 320);
      meta.setHeight(video, 180);
      if (preroll) {
        const uint64_t decode[] = {0, 1, 2, 40, 80, 120, 160};
        const uint64_t presentation[] = {0, 120, 40, 80, 240, 160, 200};
        for (size_t part = 0; part < 7; ++part) {
          meta.update(decode[part], presentation[part] - decode[part], video, 4, part * 4, !part, 40);
        }
      } else {
        for (int part = 0; part < 4; ++part) { meta.update(part * 40, 80, video, 4, part * 4, !part, 40); }
      }
      userSelect[video];
      Util::ResizeablePointer head;
      uint64_t size = 0;
      assert(mp4Header(head, size, 0));
      MP4::Box ftyp((char *)head, false);
      MP4::Box moov((char *)head + ftyp.boxedSize(), false);
      MP4::TRAK track = ((MP4::MOOV &)moov).getChild<MP4::TRAK>();
      MP4::MDIA media = track.getChild<MP4::MDIA>();
      MP4::STTS stts = media.getChild<MP4::MINF>().getChild<MP4::STBL>().getChild<MP4::STTS>();
      uint64_t samplesDuration = 0;
      for (size_t i = 0; i < stts.getEntryCount(); ++i) {
        const MP4::STTSEntry entry = stts.getSTTSEntry(i);
        samplesDuration += uint64_t(entry.sampleCount) * entry.sampleDelta;
        if (preroll && entry.sampleDelta != 40) {
          fprintf(stderr, "MP4 startup sample duration=%u, expected 40 ms\n", entry.sampleDelta);
          exit(1);
        }
      }
      const uint64_t mediaDuration = media.getChild<MP4::MDHD>().getDuration();
      const uint64_t expectedMedia = preroll ? 280 : 160;
      const uint64_t expectedPresentation = preroll ? 280 : 160;
      const uint64_t trackDuration = track.getChild<MP4::TKHD>().getDuration();
      MP4::ELST edits = track.getChild<MP4::EDTS>().getChild<MP4::ELST>();
      if (preroll && edits.getMediaTime(0) != 80) {
        fprintf(stderr, "MP4 startup decode lead is missing from the edit list\n");
        exit(1);
      }
      if (mediaDuration != expectedMedia || samplesDuration != mediaDuration || trackDuration != expectedPresentation ||
          edits.getSegmentDuration(0) != expectedPresentation) {
        fprintf(stderr, "MP4 decode/presentation duration mismatch: media=%llu samples=%llu track=%llu expectedTrack=%llu\n",
                (unsigned long long)mediaDuration, (unsigned long long)samplesDuration,
                (unsigned long long)trackDuration, (unsigned long long)expectedPresentation);
        exit(1);
      }
    }
    /// Builds the progressive header of a limited VOD stream of a video track and a primed AAC
    /// track of the given number of seconds, and returns how long that took in microseconds.
    uint64_t limitedHeaderMicros(size_t seconds) {
      userSelect.clear();
      meta.reInit("", true);
      meta.setVod(true);
      const size_t videoFrames = seconds * 25;
      const size_t audioFrames = seconds * 48000 / 1024;
      const size_t video = meta.addTrack(videoFrames / 50 + 4, videoFrames / 50 + 4, videoFrames + 4, 4);
      meta.setID(video, 1);
      meta.setType(video, "video");
      meta.setCodec(video, "H264");
      meta.setWidth(video, 320);
      meta.setHeight(video, 180);
      for (size_t frame = 0; frame < videoFrames; ++frame) {
        meta.update(frame * 40, 0, video, 4, frame * 4, !(frame % 50), 40);
      }
      const size_t audio = meta.addTrack(audioFrames / 94 + 4, audioFrames / 94 + 4, audioFrames + 4, 4);
      meta.setID(audio, 2);
      meta.setType(audio, "audio");
      meta.setCodec(audio, "AAC");
      meta.setRate(audio, 48000);
      meta.setChannels(audio, 2);
      meta.setInit(audio, std::string("\x11\x90", 2));
      meta.setCodecDelay(audio, 21333333);
      for (size_t frame = 0; frame < audioFrames; ++frame) {
        meta.update(frame * 1024 * 1000 / 48000, 0, audio, 4, frame * 4, !(frame % 94), 32);
      }
      // A file push limits the stream to its recording range.
      meta.applyLimiter(0, 0xFFFFFFFFFFFFFFFFull);
      userSelect[video];
      userSelect[audio];
      Util::ResizeablePointer head;
      uint64_t size = 0;
      const auto start = std::chrono::steady_clock::now();
      assert(mp4Header(head, size, 0));
      const uint64_t elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
      meta.removeLimiter();
      return elapsed ? elapsed : 1;
    }
    /// The header of a long recording costs time in proportion to its samples, not to the square of
    /// its length: a push of hours of media must not spend minutes before its first byte.
    void longHeaderScalesLinearly() {
      uint64_t shortMicros = 0xFFFFFFFFFFFFFFFFull, longMicros = 0xFFFFFFFFFFFFFFFFull;
      for (int attempt = 0; attempt < 2; ++attempt) {
        shortMicros = std::min(shortMicros, limitedHeaderMicros(600));
        longMicros = std::min(longMicros, limitedHeaderMicros(2400));
      }
      fprintf(stderr, "MP4 header: 10 min in %llu us, 40 min in %llu us\n", (unsigned long long)shortMicros,
              (unsigned long long)longMicros);
      // Four times the media is four times the samples; a per-sample cost that scans the whole
      // index makes it sixteen times the work.
      if (longMicros > shortMicros * 8 + 20000) {
        fprintf(stderr, "MP4 header time grows with the square of the recording length\n");
        exit(1);
      }
    }
    void check() {
      meta.reInit("", true);
      meta.setLive(true);
      const size_t video = meta.addTrack();
      meta.setID(video, 1);
      meta.setType(video, "video");
      meta.setCodec(video, "H264");
      meta.setWidth(video, 320);
      meta.setHeight(video, 180);
      meta.update(0, 0, video, 100, 0, true, 100);
      const size_t audio = meta.addTrack();
      meta.setID(audio, 2);
      meta.setType(audio, "audio");
      meta.setCodec(audio, "EAC-3");
      meta.setRate(audio, 48000);
      meta.setChannels(audio, 6);
      meta.update(0, 0, audio, 100, 0, true, 32);
      userSelect[video];
      userSelect[audio];
      Util::ResizeablePointer head;
      uint64_t size = 0;
      if (!mp4Header(head, size, 1)) {
        fprintf(stderr, "unready EAC-3 suppressed ready MP4 video\n");
        exit(1);
      }
      MP4::Box ftyp((char *)head, false);
      MP4::Box moov((char *)head + ftyp.boxedSize(), false);
      assert(ftyp.isType("ftyp") && moov.isType("moov"));
      assert(((MP4::MOOV &)moov).getChildren("trak").size() == 1);
      assert(getSupportedTracks().count(video) && !getSupportedTracks().count(audio));
      meta.setInit(audio, std::string("\x02\x00\x20\x3f\x00", 5));
      assert(getSupportedTracks().count(audio));
      sentHeader = true;
      fileHeaderTracks.insert(video);
      assert(!getSupportedTracks().count(audio));
      sentHeader = false;
      assert(getSupportedTracks().count(audio));
    }
};

int main(int argc, char **argv) {
  Util::Config cfg("mp4-init-probe");
  JSON::Value capa;
  Mist::OutMP4::init(&cfg, capa);
  Socket::Connection conn;
  MP4InitProbe probe(conn, cfg, capa);
  if (argc > 1 && std::string(argv[1]) == "missing-order") {
    probe.missingSampleOrderFails();
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "bframe-preroll-duration") {
    probe.bframeDuration(true);
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "long-header") {
    probe.longHeaderScalesLinearly();
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "bframe-duration") {
    probe.bframeDuration();
    return 0;
  }
  probe.vodSelectionAfterSeek();
  probe.check();
  for (unsigned int scenario = 0; scenario < 3; ++scenario) {
    const bool arrives = scenario == 0;
    const bool selected = scenario != 2;
    int fds[2];
    assert(pipe(fds) == 0);
    Socket::Connection output(fds[1], -1);
    MP4InitProbe recording(output, cfg, capa);
    Util::Config::is_active = true;
    recording.fileHeaderWaitsForAudio(arrives, selected);
    output.close();
    std::string bytes;
    char buffer[4096];
    ssize_t count;
    while ((count = read(fds[0], buffer, sizeof(buffer))) > 0) { bytes.append(buffer, count); }
    close(fds[0]);
    MP4::Box ftyp((char *)bytes.data(), false);
    MP4::Box moov((char *)bytes.data() + ftyp.boxedSize(), false);
    assert(((MP4::MOOV &)moov).getChildren("trak").size() == (arrives && selected ? 2 : 1));
  }
}
