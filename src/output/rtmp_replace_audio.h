#pragma once
#include <mist/adts.h>
#include <mist/defines.h>
#include <mist/downloader.h>
#include <mist/timing.h>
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

  /// Downloads the AAC audio that the target of a push names, and keeps its whole frames. Whoever
  /// chose the target chose this address too: only HTTP and HTTPS are read, every connection of the
  /// download passes the rules for push destinations, and it ends unfinished at deadline
  /// (Util::bootMS) or at more than maxBytes. Returns whether there is any audio.
  inline bool fetchReplaceAudio(const std::string & source, Util::ResizeablePointer & audio, uint64_t deadline,
                                size_t maxBytes = 8 * 1024 * 1024) {
    audio.truncate(0);
    const HTTP::URL url(source);
    if (url.protocol != "http" && url.protocol != "https") {
      WARN_MSG("Custom audio is read over HTTP or HTTPS only");
      return false;
    }
    HTTP::Downloader dl;
    dl.destinationCheck = HTTP::pushMayConnect;
    dl.retryCount = 1;
    dl.dataTimeout = 5;
    dl.progressCallback = [deadline]() { return Util::bootMS() < deadline; };
    bool tooMuch = false;
    if (!dl.getNonBlocking(url, 6)) { return false; }
    const auto size = [&]() { return audio.size(); };
    const auto store = [&](const char *data, size_t len) {
      // Until a response is complete it can still turn out to be a redirect or an error.
      if (tooMuch || dl.getStatusCode() != 200) { return; }
      if (audio.size() + len > maxBytes) {
        tooMuch = true;
      } else {
        audio.append(data, len);
      }
    };
    while (!dl.continueNonBlocking(size, store)) {
      // What arrives outside of a body, such as headers without end, counts as well.
      if (dl.getSocket().dataDown() > maxBytes + 256 * 1024) { tooMuch = true; }
      if (tooMuch || Util::bootMS() >= deadline) { break; }
      Util::sleep(2);
    }
    if (tooMuch || !dl.completed() || dl.getStatusCode() != 200) { audio.truncate(0); }
    keepWholeADTSFrames(audio);
    return audio.size();
  }
} // namespace Mist
