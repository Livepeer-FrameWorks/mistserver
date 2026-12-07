#include "../src/input/input.h"

#include <cinttypes>
#include <iostream>

namespace {
  const uint64_t MiB = 1024 * 1024;
  // The largest a file data page grows before it ends at its next keyframe.
  const uint64_t PAGE_CAP = 64 * MiB;

  class LayoutProbe : public Mist::Input {
    public:
      explicit LayoutProbe(Util::Config *config) : Mist::Input(config) { meta.reInit("", true); }
      bool checkArguments() override { return true; }

      /// Adds a video track with one keyframe of this size every second.
      size_t addTrack(uint64_t keyBytes, uint64_t seconds) {
        const size_t track = meta.addTrack();
        meta.setID(track, track + 1);
        meta.setType(track, "video");
        meta.setCodec(track, "H264");
        meta.setWidth(track, 320);
        meta.setHeight(track, 180);
        for (uint64_t s = 0; s < seconds; ++s) { meta.update(s * 1000, 0, track, keyBytes, s * keyBytes, true); }
        return track;
      }

      void layout() { parseHeader(); }

      /// Prints the pages of a track and checks that no page went over the cap before its last key,
      /// and none had to end early: under the cap, a page still covers at least twenty seconds.
      bool check(size_t track, const char *name) {
        const Util::RelAccX & pages = meta.pages(track);
        DTSC::Keys keys(M.keys(track));
        bool ok = true;
        for (uint64_t i = pages.getDeleted(); i < pages.getEndPos(); ++i) {
          const uint64_t size = pages.getInt("size", i);
          const uint64_t count = pages.getInt("keycount", i);
          const uint64_t first = pages.getInt("firstkey", i);
          const uint64_t last = first + count - 1;
          const uint64_t duration = keys.getTime(last) - pages.getInt("firsttime", i);
          std::cerr << name << " page " << i << ": keys " << first << "-" << last << ", " << size / MiB << " MiB, "
                    << duration << " ms" << std::endl;
          if (count > 1 && size - keys.getSize(last) > PAGE_CAP) {
            std::cerr << "FAIL " << name << " page " << i << " passed " << PAGE_CAP / MiB
                      << " MiB and did not end at its next keyframe" << std::endl;
            ok = false;
          }
          const bool lastPage = i + 1 == pages.getEndPos();
          if (!lastPage && size <= PAGE_CAP && duration <= 20000) {
            std::cerr << "FAIL " << name << " page " << i << " ended under the cap before twenty seconds" << std::endl;
            ok = false;
          }
        }
        return ok;
      }

      uint64_t pageCount(size_t track) {
        const Util::RelAccX & pages = meta.pages(track);
        return pages.getEndPos() - pages.getDeleted();
      }
  };

} // namespace

int main() {
  DTSC::trackValidMask = TRACK_VALID_ALL;
  Util::Config config("vod-page-layout-unit");
  LayoutProbe input(&config);
  // About 124 Mbps, like the file that left a middle segment empty: a twenty second page is 300 MiB.
  const size_t heavy = input.addTrack(15 * MiB, 60);
  // A low bitrate file keeps its long pages.
  const size_t light = input.addTrack(100 * 1024, 60);
  // A single keyframe larger than the cap is a page of its own.
  const size_t huge = input.addTrack(80 * MiB, 4);
  input.layout();

  bool ok = input.check(heavy, "heavy");
  ok = input.check(light, "light") && ok;
  ok = input.check(huge, "huge") && ok;
  if (input.pageCount(light) != 1) {
    std::cerr << "FAIL a low bitrate track of sixty seconds must stay one page" << std::endl;
    ok = false;
  }
  if (input.pageCount(huge) != 4) {
    std::cerr << "FAIL every keyframe larger than the cap must be a page of its own" << std::endl;
    ok = false;
  }
  if (!ok) { return 1; }
  std::cout << "PASS a file data page ends at a keyframe once it passes " << PAGE_CAP / MiB << " MiB" << std::endl;
  return 0;
}
