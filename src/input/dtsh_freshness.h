#pragma once

#include <mist/json.h>

#include <cstdint>
#include <sys/stat.h>

namespace Mist {
  /// Keys of the inputLocalVars of a header file that record the source file the header was
  /// generated from. Headers of earlier builds lack them.
  static const char DTSH_SOURCE_SIZE_KEY[] = "source_size";
  static const char DTSH_SOURCE_MTIME_KEY[] = "source_mtime";

  /// A header was written once the source file was complete, so a header file at least this many
  /// seconds younger than its source file describes it. A header written sooner than that can
  /// only be trusted when it records the source it describes.
  static const int64_t DTSH_SOURCE_SETTLE_SECONDS = 15;

  /// Exit code of an input whose cached header, which it cannot remove (read from a URL), does not
  /// describe its source. The parent starts the next input with DTSH_IGNORE_CACHED_HEADER_ENV set.
  static const int INPUT_EXIT_REGENERATE_HEADER = 3;
  /// Set for an input that must not read a cached header: it generates the header from its source and
  /// writes it over the cached one.
  static const char DTSH_IGNORE_CACHED_HEADER_ENV[] = "MIST_IGNORE_CACHED_HEADER";

  /// The size and modification time of a local source file, as stat(2) reports them.
  struct DtshSourceFile {
      bool known = false;
      uint64_t size = 0;
      int64_t mtime = 0;
  };

  inline DtshSourceFile dtshSourceFile(const struct stat & st) {
    DtshSourceFile source;
    source.known = true;
    source.size = (uint64_t)st.st_size;
    source.mtime = (int64_t)st.st_mtime;
    return source;
  }

  /// Records the source file a header describes in that header's inputLocalVars.
  inline void recordDtshSource(JSON::Value & localVars, const DtshSourceFile & source) {
    if (!source.known) { return; }
    localVars[DTSH_SOURCE_SIZE_KEY] = source.size;
    localVars[DTSH_SOURCE_MTIME_KEY] = source.mtime;
  }

  /// Whether a header file read from disk describes the local source file it sits next to.
  /// A header that records a source of another size describes other media, whatever the file
  /// times say. One that records this size and modification time is this source's own header,
  /// however soon after the source it was written. Otherwise (a header of an earlier build, or
  /// a source copied with new file times) the header has to be at least
  /// DTSH_SOURCE_SETTLE_SECONDS younger than the source.
  inline bool dtshDescribesSource(const JSON::Value & localVars, const DtshSourceFile & source, int64_t headerMtime) {
    if (!source.known) { return true; }
    if (localVars.isMember(DTSH_SOURCE_SIZE_KEY)) {
      if ((uint64_t)localVars[DTSH_SOURCE_SIZE_KEY].asInt() != source.size) { return false; }
      if (localVars.isMember(DTSH_SOURCE_MTIME_KEY) && localVars[DTSH_SOURCE_MTIME_KEY].asInt() == source.mtime) {
        return true;
      }
    }
    return headerMtime >= source.mtime + DTSH_SOURCE_SETTLE_SECONDS;
  }
} // namespace Mist
