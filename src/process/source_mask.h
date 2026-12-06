#pragma once

#include <mist/comms.h>
#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/json.h>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>

namespace Mist {
  /// The text of a source_mask option without the spaces around it.
  inline std::string sourceMaskText(const JSON::Value & sourceMask) {
    const std::string & text = sourceMask.asStringRef();
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) { return ""; }
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
  }

  /// Whether a source_mask option has a value. Unset, null, blank text and the label of the unset
  /// choice ("Keep original value", the default several processes' capabilities give, which a
  /// configuration can hold as the value) have none.
  inline bool sourceMaskSet(const JSON::Value & sourceMask) {
    if (sourceMask.isNull()) { return false; }
    if (!sourceMask.isString()) { return true; }
    const std::string text = sourceMaskText(sourceMask);
    return !text.empty() && text != "Keep original value";
  }

  /// Reads a source_mask option that names TRACK_VALID_* consumers: a whole number from 0 to 255,
  /// or such a number as text. False for anything else.
  inline bool sourceMaskNumber(const JSON::Value & sourceMask, uint8_t & mask) {
    int64_t value = -1;
    if (sourceMask.isInt()) {
      value = sourceMask.asInt();
    } else if (sourceMask.isDouble()) {
      const double number = sourceMask.asDouble();
      if (number != (double)(int64_t)number) { return false; }
      value = (int64_t)number;
    } else if (sourceMask.isString()) {
      const std::string text = sourceMaskText(sourceMask);
      if (text.empty() || text.size() > 3 || text.find_first_not_of("0123456789") != std::string::npos) {
        return false;
      }
      value = atoi(text.c_str());
    }
    if (value < 0 || value > 255) { return false; }
    mask = (uint8_t)value;
    return true;
  }

  /// The validity a process leaves on a source track it reads, under its source_mask option. Without
  /// a value the track keeps its validity. A number names the TRACK_VALID_* consumers that may still
  /// use the track: every other consumer stops seeing it, restreams that may send the original
  /// included. True hides the track from viewers, pushes and restreams, leaving it to processes;
  /// false keeps its validity. Any other value was meant to hide the track from something, but
  /// what is unknown: it hides the track as true does, so that it is never shown and never hidden
  /// from the processes that read it.
  inline uint8_t maskedSourceValidity(uint8_t current, const JSON::Value & sourceMask) {
    if (!sourceMaskSet(sourceMask)) { return current; }
    if (sourceMask.isBool() && !sourceMask.asBool()) { return current; }
    uint8_t mask = 0;
    if (!sourceMask.isBool() && sourceMaskNumber(sourceMask, mask)) { return current & mask; }
    return current & ~(TRACK_VALID_EXT_HUMAN | TRACK_VALID_EXT_PUSH | TRACK_VALID_EXT_RESTREAM);
  }

  /// Applies the source_mask option of a process's options to every source track it reads.
  inline void maskSourceTracks(DTSC::Meta & meta, const std::map<size_t, Comms::Users> & userSelect, const JSON::Value & options) {
    const JSON::Value & sourceMask = options["source_mask"];
    uint8_t number = 0;
    if (sourceMaskSet(sourceMask) && !sourceMask.isBool() && !sourceMaskNumber(sourceMask, number)) {
      WARN_MSG("source_mask %s is no mask from 0 to 255: hiding source tracks from viewers, pushes and restreams",
               sourceMask.toString().c_str());
    }
    for (std::map<size_t, Comms::Users>::const_iterator ti = userSelect.begin(); ti != userSelect.end(); ++ti) {
      if (ti->first == INVALID_TRACK_ID) { continue; }
      const uint8_t valid = maskedSourceValidity(meta.trackValid(ti->first), sourceMask);
      if (valid == meta.trackValid(ti->first)) { continue; }
      INFO_MSG("Masking source track %zu to %u", ti->first, (unsigned)valid);
      meta.validateTrack(ti->first, valid);
    }
  }
} // namespace Mist
