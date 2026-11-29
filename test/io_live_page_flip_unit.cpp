#include "../src/data_page_growth.h"
#include "../src/io.h"

#include <cstdio>
#include <stdexcept>
#include <string>
#include <unistd.h>

// A provider input buffers into the stream's live meta, whose track indexes
// differ from its own file meta. The live-page flip must read keys from the
// meta it is buffering into.
class PageFlipHarness : public Mist::InOutBase {
  public:
    DTSC::Meta liveMeta;
    using InOutBase::videoPageReserve;

    explicit PageFlipHarness(const std::string & name) {
      streamName = name;
      standAlone = true;
      meta.reInit(name + "_file", true);
      size_t own = meta.addTrack();
      meta.setType(own, "video");
      meta.setCodec(own, "H264");

      liveMeta.reInit(name, true);
      for (int i = 0; i < 3; ++i) {
        size_t idx = liveMeta.addTrack();
        liveMeta.setType(idx, i ? "audio" : "video");
        liveMeta.setCodec(idx, i ? "AAC" : "H264");
        liveMeta.setID(idx, i + 1);
      }
    }
};

int main(int argc, char **argv) {
  std::string name = "ioflip" + std::to_string(getpid());
  PageFlipHarness h(name);
  if (argc > 1 && std::string(argv[1]) == "subtitle") {
    const size_t subtitle = h.liveMeta.addTrack();
    h.liveMeta.setType(subtitle, "meta");
    h.liveMeta.setCodec(subtitle, "subtitle");
    h.liveMeta.setID(subtitle, 4);
    const char cue[] = "hello";
    h.bufferLivePacket(2500, 0, subtitle, cue, sizeof(cue) - 1, 0, false, h.liveMeta, 1000);
    DTSC::Keys keys(h.liveMeta.keys(subtitle));
    if (keys.getEndValid() == keys.getFirstValid() || !h.liveMeta.pages(subtitle).getEndPos()) {
      fprintf(stderr, "first live subtitle packet was dropped without a producer key flag\n");
      return 1;
    }
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "full") {
    // The size of a true live key is unknown, so it can outgrow its page. Readers find frames
    // through the index: it may only list frames that are on a page.
    char stateName[NAME_BUFFER_SIZE];
    snprintf(stateName, sizeof(stateName), SHM_STREAM_STATE, name.c_str());
    IPC::sharedPage state(stateName, STRMSTATE_PAGE_LEN, true, false);
    const std::string frame(1024 * 1024, 'x');
    const size_t frames = DEFAULT_DATA_PAGE_SIZE / frame.size() + 10;
    for (size_t i = 0; i < frames; ++i) {
      h.bufferLivePacket(i * 40, 0, 0, frame.data(), frame.size(), 0, !i, h.liveMeta);
    }
    const Util::RelAccX & tPages = h.liveMeta.pages(0);
    const size_t stored = tPages.getInt("avail", tPages.getEndPos() - 1) / frame.size();
    const size_t listed = DTSC::Parts(h.liveMeta.parts(0)).getValidCount();
    if (!stored || stored >= frames || listed != stored || h.liveMeta.getLastms(0) != (stored - 1) * 40) {
      fprintf(stderr, "FAIL: sent %zu frames, the page holds %zu, the index lists %zu up to %" PRIu64 "ms\n", frames,
              stored, listed, h.liveMeta.getLastms(0));
      return 1;
    }
    if (state.mapped[STRMSTATE_FRAME_REFUSED_OFFSET] != FRAME_REFUSED_PAGE_FULL) {
      fprintf(stderr, "FAIL: the stream state does not say a frame was refused\n");
      return 1;
    }
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "growth") {
    const uint64_t MiB = 1024 * 1024;
    const struct {
        uint64_t total, used, end;
        uint8_t refusal;
    } cases[] = {
      {1024 * MiB, 512 * MiB, 512 * MiB, FRAME_REFUSED_NONE},
      {1024 * MiB, 512 * MiB + 4096, 100 * MiB, FRAME_REFUSED_SHM_BUSY},
      {1024 * MiB, 1024 * MiB, 100 * MiB, FRAME_REFUSED_SHM_BUSY},
      {1024 * MiB, 0, 512 * MiB + 1, FRAME_REFUSED_SHM_SMALL},
      {1024 * MiB, 1024 * MiB, 600 * MiB, FRAME_REFUSED_SHM_SMALL},
      {1024 * MiB, 768 * MiB, 40 * MiB, FRAME_REFUSED_NONE},
      {1024 * MiB, 768 * MiB + 4096, 40 * MiB, FRAME_REFUSED_SHM_BUSY},
      {1024 * MiB, 768 * MiB, 40 * MiB + 1, FRAME_REFUSED_SHM_BUSY},
      {48 * MiB, 0, 40 * MiB, FRAME_REFUSED_SHM_SMALL},
      {0, 900 * MiB, 600 * MiB, FRAME_REFUSED_NONE},
    };
    for (const auto & c : cases) {
      const uint8_t got = Mist::dataPageGrowthRefusal(c.total, c.used, c.end);
      if (got != c.refusal) {
        fprintf(stderr, "FAIL: %" PRIu64 " of %" PRIu64 " bytes in use, page up to %" PRIu64 ": refusal %u instead of %u\n",
                c.used, c.total, c.end, got, c.refusal);
        return 1;
      }
    }
    return 0;
  }
  if (argc > 1 && std::string(argv[1]) == "reserve") {
    // The page list holds 32-bit sizes: a larger reservation must not wrap around to a small page.
    const std::string frame(1024 * 1024, 'x');
    const uint64_t reserves[] = {0, 3ull << 30, (1ull << 32) + 4096};
    const uint64_t wanted[] = {DEFAULT_DATA_PAGE_SIZE, 3ull << 30, UINT32_MAX};
    for (size_t i = 0; i < 3; ++i) {
      PageFlipHarness r(name + "_" + std::to_string(i));
      r.videoPageReserve = reserves[i];
      const size_t frames = DEFAULT_DATA_PAGE_SIZE / frame.size() + 10;
      for (size_t j = 0; j < frames; ++j) {
        r.bufferLivePacket(j * 40, 0, 0, frame.data(), frame.size(), 0, !j, r.liveMeta);
      }
      r.bufferLivePacket(0, 0, 1, frame.data(), 16, 0, false, r.liveMeta);
      const uint64_t video = r.liveMeta.pages(0).getInt("size", 0), audio = r.liveMeta.pages(1).getInt("size", 0);
      const size_t listed = DTSC::Parts(r.liveMeta.parts(0)).getValidCount();
      if (video != wanted[i] || audio != DEFAULT_DATA_PAGE_SIZE || (reserves[i] ? listed != frames : listed >= frames)) {
        fprintf(stderr, "FAIL: reserving %" PRIu64 " gave a %" PRIu64 " byte video page with %zu of %zu frames and a %" PRIu64 " byte audio page\n",
                reserves[i], video, listed, frames, audio);
        return 1;
      }
    }
    return 0;
  }
  const char payload[16] = {0};
  const uint32_t track = 2; // exists only in the live meta
  try {
    h.bufferLivePacket(0, 0, track, payload, sizeof(payload), 0, true, h.liveMeta);
    h.bufferLivePacket(1000, 0, track, payload, sizeof(payload), 0, true, h.liveMeta);
    // More than FLIP_TARGET_DURATION later: forces a live page transition.
    h.bufferLivePacket(FLIP_TARGET_DURATION + 2000, 0, track, payload, sizeof(payload), 0, true, h.liveMeta);
  } catch (const std::exception & e) {
    fprintf(stderr, "FAIL: live page flip read the wrong meta: %s\n", e.what());
    return 1;
  }
  const Util::RelAccX & pages = h.liveMeta.pages(track);
  if (pages.getEndPos() - pages.getDeleted() < 2) {
    fprintf(stderr, "FAIL: expected a second live page after the flip, have %zu\n",
            (size_t)(pages.getEndPos() - pages.getDeleted()));
    return 1;
  }
  fprintf(stderr, "live page flip: OK\n");
  return 0;
}
