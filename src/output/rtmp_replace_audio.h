#pragma once
#include <mist/adts.h>
#include <mist/util.h>

#include <cstdint>
#include <string>

namespace Mist {
  /// Whether a comma-separated track selection asks for silence instead of a track.
  inline bool selectsSilence(const std::string & selection) {
    for (size_t start = 0; start <= selection.size();) {
      const size_t end = std::min(selection.find(',', start), selection.size());
      const std::string entry = selection.substr(start, end - start);
      if (entry == "silent" || entry == "silence") { return true; }
      start = end + 1;
    }
    return false;
  }

  /// Truncates AAC data to the ADTS frames it starts with, up to the first that is not whole or not
  /// valid. Every frame that is left has a payload, a duration and a size that ends in the data.
  inline void keepWholeADTSFrames(Util::ResizeablePointer & data) {
    size_t pos = 0;
    while (data.size() - pos >= 7) {
      const uint8_t *head = (const uint8_t *)(const char *)data + pos;
      const size_t size = (head[3] & 0x03) << 11 | head[4] << 3 | head[5] >> 5;
      if (size > data.size() - pos) { break; }
      const aac::adts frame((const char *)head, size);
      if (!frame || !frame.getPayloadSize()) { break; }
      pos += size;
    }
    data.truncate(pos);
  }
} // namespace Mist
