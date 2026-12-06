#include <mist/dtsc.h>
#include <mist/timing.h>

#include <iostream>
#include <string>

namespace {
  int failures = 0;

  void check(bool ok, const std::string & message) {
    if (ok) { return; }
    std::cerr << "FAIL: " << message << std::endl;
    ++failures;
  }

  /// Writes the 40 ms frames from `from` up to `to` that a process made `delay` ms of source after
  /// each frame; returns the highest jitter measured.
  uint64_t writeFrames(DTSC::jitterTimer & timer, uint64_t from, uint64_t to, uint64_t delay) {
    uint64_t highest = 0;
    for (uint64_t t = from; t < to; t += 40) {
      timer.setSourceClock(t + delay);
      highest = std::max(highest, timer.addPack(t));
    }
    return highest;
  }
} // namespace

/// The jitter of a track a process writes is measured against the newest time of its source: a
/// silence of the source does not count, the delay of the processing itself does.
int main() {
  {
    DTSC::jitterTimer timer;
    check(writeFrames(timer, 0, 20000, 200) <= 120, "steady processing reads as no jitter");
    // The source goes silent for 25 s after 20200 ms; the process writes its next frame from the
    // first source frame after that.
    timer.setSourceClock(20240);
    const uint64_t afterSilence = timer.addPack(20040);
    check(afterSilence <= 120, "a silence of the source reads as jitter of " + std::to_string(afterSilence) + " ms");
  }
  {
    DTSC::jitterTimer timer;
    writeFrames(timer, 0, 20000, 200);
    // The process takes 2 s for one frame while its source goes on.
    timer.setSourceClock(22200);
    const uint64_t slowFrame = timer.addPack(20000);
    check(slowFrame >= 1900, "a frame 2 s late on its source reads as jitter of only " + std::to_string(slowFrame) + " ms");
  }
  {
    DTSC::jitterTimer timer;
    writeFrames(timer, 100000, 120000, 200);
    // The source tracks are replaced by tracks whose times start over.
    const uint64_t restarted = writeFrames(timer, 120000, 125000, 200 - 120000);
    check(restarted <= 120, "a source clock that went back reads as jitter of " + std::to_string(restarted) + " ms");
  }
  {
    // Tracks of anything but a process are measured against the wall clock.
    DTSC::jitterTimer timer;
    timer.addPack(0);
    Util::sleep(300);
    const uint64_t late = timer.addPack(40);
    check(late >= 200, "a frame 260 ms late on the wall clock reads as jitter of only " + std::to_string(late) + " ms");
  }
  return failures ? 1 : 0;
}
