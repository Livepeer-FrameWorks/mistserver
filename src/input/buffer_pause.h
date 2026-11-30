#pragma once

#include <algorithm>
#include <cstdint>

namespace Mist {
  /// Seconds between two scans of a buffer from which it counts as not having run. The scans are
  /// normally a fraction of a second apart.
  static const uint64_t BUFFER_PAUSE_MIN = 5;

  /// Finds the time in which a buffer did not run, such as on a host that stalls. Its producers and
  /// readers may not have run either, so that time does not show that the stream is inactive.
  ///
  /// A host can stall again and again, so the time left out since the last activity is limited. Once
  /// it reaches the inactivity timeout, all time counts again until there is activity. Without
  /// activity a buffer therefore ends within twice the timeout plus one pause of any length.
  class BufferPauses {
    public:
      /// Call on every scan, with all times in seconds.
      /// \return how much later the last activity must be taken to be, at most up to now.
      uint64_t scan(uint64_t now, uint64_t lastActivity, uint64_t timeout) {
        if (lastActivity != knownActivity) { leftOut = 0; }
        const uint64_t gap = scanned && now > lastScan ? now - lastScan : 0;
        scanned = true;
        lastScan = now;
        uint64_t pause = 0;
        if (gap >= BUFFER_PAUSE_MIN && leftOut < timeout && now > lastActivity) {
          // Activity can be more recent than the previous scan.
          pause = std::min(gap, now - lastActivity);
          leftOut += pause;
        }
        knownActivity = lastActivity + pause;
        return pause;
      }

    private:
      bool scanned = false;
      uint64_t lastScan = 0;
      uint64_t knownActivity = 0; ///< The last activity, including the time left out
      uint64_t leftOut = 0; ///< Time left out since the last activity
  };
} // namespace Mist
