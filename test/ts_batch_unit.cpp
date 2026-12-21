// A byte-stream TS output hands all TS packets of one media packet to its sink in one call, and
// those packets still carry the frame intact: whole 188-byte packets, continuity counters that
// step by one per PID, and a PES payload that is the Annex B form of the frame.
#include "../src/output/output_hls.h"

#include <mist/stream.h>

#include <iostream>
#include <map>
#include <string>
#include <vector>

class Probe : public Mist::OutHLS {
  public:
    std::string bytes;
    size_t calls = 0;
    size_t track = 0;

    Probe(Socket::Connection & conn, Util::Config & cfg, JSON::Value & cap) : Mist::OutHLS(conn, cfg, cap) {
      meta.reInit("", true);
      meta.setLive(false);
      isInitialized = true;
      track = meta.addTrack(32, 32, 1024, 2, true);
      meta.setID(track, track + 1);
      meta.setType(track, "video");
      meta.setCodec(track, "H264");
      meta.setWidth(track, 320);
      meta.setHeight(track, 180);
      for (uint64_t ms = 0; ms < 4000; ms += 40) { meta.update(ms, 0, track, 6000, 0, ms % 2000 == 0, 40); }
      // TSOutput::sendNext revisits the track selection at most every five seconds. Let that
      // first visit happen on a packet of no track, then pin the selection to the probe's track.
      thisIdx = INVALID_TRACK_ID;
      sendNext();
      userSelect.clear();
      userSelect[track];
      packCounter = 0;
      bytes.clear();
      calls = 0;
    }

    void sendTS(const char *tsData, size_t len) override {
      ++calls;
      bytes.append(tsData, len);
    }

    // Sends one non-keyframe H264 packet carrying NAL units of the given sizes. Returns the number
    // of sendTS calls it took and the Annex B form the PES payload must carry.
    size_t sendFrame(uint64_t time, const std::vector<size_t> & nalSizes, std::string & annexB) {
      std::string data;
      annexB.assign("\000\000\000\001\011\360", 6);
      for (size_t n = 0; n < nalSizes.size(); ++n) {
        const size_t size = nalSizes[n];
        std::string nal(1, (char)0x01); // non-IDR slice
        for (size_t i = 1; i < size; ++i) { nal.push_back((char)((i * 7 + n) & 0xFF)); }
        data.push_back((char)(size >> 24));
        data.push_back((char)(size >> 16));
        data.push_back((char)(size >> 8));
        data.push_back((char)size);
        data += nal;
        annexB += std::string("\000\000\000\001", 4) + nal;
      }
      thisPacket.genericFill(time, 0, meta.getID(track), data.data(), data.size(), 0, false);
      thisIdx = track;
      thisTime = time;
      const size_t before = calls;
      sendNext();
      return calls - before;
    }
};

// Collects the payload of every PES on the given PID, checking continuity counters on the way.
static bool pesPayloads(const std::string & ts, std::vector<std::string> & payloads, size_t & videoPid) {
  std::map<uint16_t, int> lastCC;
  videoPid = 0;
  for (size_t at = 0; at + 188 <= ts.size(); at += 188) {
    const unsigned char *p = (const unsigned char *)ts.data() + at;
    if (p[0] != 0x47) {
      std::cerr << "FAIL no sync byte at offset " << at << std::endl;
      return false;
    }
    const uint16_t pid = ((p[1] & 0x1F) << 8) | p[2];
    const bool unitStart = p[1] & 0x40;
    const int cc = p[3] & 0x0F;
    if (lastCC.count(pid) && cc != ((lastCC[pid] + 1) & 0x0F)) {
      std::cerr << "FAIL PID " << pid << " continuity counter " << cc << " follows " << lastCC[pid] << std::endl;
      return false;
    }
    lastCC[pid] = cc;
    size_t payload = 4;
    if (p[3] & 0x20) { payload += 1 + p[4]; }
    if (!(p[3] & 0x10) || payload >= 188) { continue; }
    if (unitStart && p[payload] == 0 && p[payload + 1] == 0 && p[payload + 2] == 1 && (p[payload + 3] & 0xF0) == 0xE0) {
      videoPid = pid;
      payloads.push_back(std::string());
      payload += 9 + p[payload + 8];
    }
    if (pid == videoPid && payloads.size()) { payloads.back().append((const char *)p + payload, 188 - payload); }
  }
  return true;
}

int main() {
  DTSC::trackValidMask = TRACK_VALID_EXT_HUMAN;
  Util::Config cfg("ts-batch-probe");
  JSON::Value cap;
  Mist::OutHLS::init(&cfg, cap);
  Socket::Connection conn;
  Probe output(conn, cfg, cap);

  const std::vector<std::vector<size_t>> frames = {{1500, 30, 9000}, {4000}, {188, 184, 2}};
  std::vector<std::string> expected;
  bool ok = true;
  uint64_t time = 40;
  for (const std::vector<size_t> & frame : frames) {
    std::string annexB;
    const size_t calls = output.sendFrame(time, frame, annexB);
    expected.push_back(annexB);
    if (calls != 1) {
      std::cerr << "FAIL frame at " << time << " ms reached the sink in " << calls << " calls, expected 1" << std::endl;
      ok = false;
    }
    time += 40;
  }
  if (output.bytes.empty() || output.bytes.size() % 188) {
    std::cerr << "FAIL output of " << output.bytes.size() << " bytes is not whole TS packets" << std::endl;
    return 1;
  }
  std::vector<std::string> payloads;
  size_t videoPid = 0;
  if (!pesPayloads(output.bytes, payloads, videoPid)) { return 1; }
  if (payloads.size() != expected.size()) {
    std::cerr << "FAIL found " << payloads.size() << " video PES packets, expected " << expected.size() << std::endl;
    return 1;
  }
  for (size_t i = 0; i < expected.size(); ++i) {
    // Adaptation-field stuffing pads the last packet of a PES, so the payload is exact.
    if (payloads[i] != expected[i]) {
      std::cerr << "FAIL PES " << i << " payload of " << payloads[i].size() << " bytes differs from the "
                << expected[i].size() << "-byte Annex B frame" << std::endl;
      ok = false;
    }
  }
  if (ok) {
    std::cout << "PASS " << frames.size() << " frames, " << output.bytes.size() / 188 << " TS packets" << std::endl;
  }
  return ok ? 0 : 1;
}
