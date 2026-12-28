// A TS video track whose PTS wraps at 2^33 ticks before its DTS does keeps each frame's decode
// time and presentation offset: every frame decodes 40 ms after the one before it and presents
// 80 ms after it decodes, also the frames whose PTS has wrapped while their DTS has not.
#include <mist/ts_stream.h>

#include <cinttypes>
#include <cstdio>
#include <set>
#include <string>

int main() {
  DTSC::Meta meta;
  meta.reInit("", true);
  const size_t video = meta.addTrack(1, 1, 16, 2, true);
  meta.setID(video, video + 1);
  meta.setType(video, "video");
  meta.setCodec(video, "H264");
  const size_t pid = TS::getUniqTrackID(meta, video);

  TS::Stream stream;
  TS::Packet packet;
  packet.FromPointer(TS::PAT);
  stream.parse(packet, 0);
  std::set<size_t> selected{video};
  packet.FromPointer(TS::createPMT(selected, meta));
  stream.parse(packet, 188);

  const char annexB[] = "\000\000\000\001\147\102\300\012\332\173\001\020\000\000\003\000\020"
                        "\000\000\003\003\040\361\042\152\000\000\000\001\150\316\017\310"
                        "\000\000\000\001\145\210\204";
  const uint64_t wrap = 1ull << 33;
  const uint64_t frameTicks = 3600; // 40 ms at 90 kHz
  const int64_t offsetTicks = 7200; // presented 80 ms after decoding
  const size_t frames = 12;
  // The DTS of the first frame is 6 frames before the wrap; the PTS of frames 4 and 5 has wrapped
  // while their DTS has not, and both have wrapped from frame 6 on.
  const uint64_t firstDts = wrap - 6 * frameTicks;
  int failures = 0;
  for (size_t frame = 0; frame < frames; ++frame) {
    const uint64_t dts = (firstDts + frame * frameTicks) % wrap;
    std::string pes;
    TS::Packet::getPESVideoLeadIn(pes, sizeof(annexB) - 1, dts, offsetTicks, true);
    pes.append(annexB, sizeof(annexB) - 1);
    packet.clear();
    packet.setPID(pid);
    packet.setContinuityCounter(frame % 16);
    packet.setUnitStart(true);
    packet.fillFree(pes.data(), pes.size());
    packet.addStuffing();
    stream.parse(packet, (frame + 2) * 188);
    const uint64_t added = stream.newestAddedMs(pid);
    const uint64_t wantAdded = (firstDts + frame * frameTicks) / 90;
    if (added + 1 < wantAdded || added > wantAdded + 1) {
      fprintf(stderr, "frame %zu: newest added time %" PRIu64 " ms, its decode time is %" PRIu64 " ms\n", frame, added,
              wantAdded);
      ++failures;
    }
  }
  stream.finish();

  DTSC::Packet pack;
  size_t got = 0;
  uint64_t previous = 0;
  while (stream.hasPacket(pid)) {
    stream.getPacket(pid, pack);
    if (!pack) { break; }
    const uint64_t time = pack.getTime();
    const int64_t offset = pack.getInt("offset");
    const uint64_t wantTime = (firstDts + got * frameTicks) / 90;
    printf("frame %zu: time %" PRIu64 " ms, offset %" PRId64 " ms\n", got, time, offset);
    if (time + 1 < wantTime || time > wantTime + 1) {
      fprintf(stderr, "frame %zu: decode time %" PRIu64 " ms, want %" PRIu64 " ms\n", got, time, wantTime);
      ++failures;
    }
    if (got && time <= previous) {
      fprintf(stderr, "frame %zu: decode time %" PRIu64 " ms does not follow %" PRIu64 " ms\n", got, time, previous);
      ++failures;
    }
    if (offset < 79 || offset > 81) {
      fprintf(stderr, "frame %zu: presentation offset %" PRId64 " ms, want 80 ms\n", got, offset);
      ++failures;
    }
    previous = time;
    ++got;
  }
  if (got != frames) {
    fprintf(stderr, "%zu frames out of %zu\n", got, frames);
    ++failures;
  }
  if (failures) { return 1; }
  printf("PASS: %zu frames keep their decode time and offset across the 33-bit wrap\n", got);
  return 0;
}
