#pragma once

#include <mist/json.h>

#include <cstdint>

namespace Mist {
  /// The validity a process leaves on a source track it reads, under its source_mask option. Without
  /// a value (unset, null or empty) the track keeps its validity. A value names the TRACK_VALID_*
  /// consumers that may still use the track, as in MistProcAV and MistProcLivepeer: every other
  /// consumer stops seeing it, restreams that may send the original included.
  inline uint8_t maskedSourceValidity(uint8_t current, const JSON::Value & sourceMask) {
    if (sourceMask.isNull() || (sourceMask.isString() && sourceMask.asStringRef().empty())) { return current; }
    return current & (uint8_t)sourceMask.asInt();
  }
}// namespace Mist
