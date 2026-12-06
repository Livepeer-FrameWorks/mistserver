#pragma once

#include <mist/comms.h>
#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/json.h>

#include <cstdint>
#include <map>

namespace Mist {
  /// Whether a source_mask option has a value. Unset, null and an empty string ("Keep original
  /// value") have none.
  inline bool sourceMaskSet(const JSON::Value & sourceMask) {
    return !sourceMask.isNull() && !(sourceMask.isString() && sourceMask.asStringRef().empty());
  }

  /// The validity a process leaves on a source track it reads, under its source_mask option. Without
  /// a value the track keeps its validity. A number names the TRACK_VALID_* consumers that may still
  /// use the track: every other consumer stops seeing it, restreams that may send the original
  /// included. True hides the track from viewers, pushes and restreams, leaving it to processes;
  /// false keeps its validity.
  inline uint8_t maskedSourceValidity(uint8_t current, const JSON::Value & sourceMask) {
    if (!sourceMaskSet(sourceMask)) { return current; }
    if (sourceMask.isBool()) {
      return sourceMask.asBool() ? current & ~(TRACK_VALID_EXT_HUMAN | TRACK_VALID_EXT_PUSH | TRACK_VALID_EXT_RESTREAM) : current;
    }
    return current & (uint8_t)sourceMask.asInt();
  }

  /// Applies the source_mask option of a process's options to every source track it reads.
  inline void maskSourceTracks(DTSC::Meta & meta, const std::map<size_t, Comms::Users> & userSelect, const JSON::Value & options) {
    const JSON::Value & sourceMask = options["source_mask"];
    for (std::map<size_t, Comms::Users>::const_iterator ti = userSelect.begin(); ti != userSelect.end(); ++ti) {
      if (ti->first == INVALID_TRACK_ID) { continue; }
      const uint8_t valid = maskedSourceValidity(meta.trackValid(ti->first), sourceMask);
      if (valid == meta.trackValid(ti->first)) { continue; }
      INFO_MSG("Masking source track %zu to %u", ti->first, (unsigned)valid);
      meta.validateTrack(ti->first, valid);
    }
  }
} // namespace Mist
