// Prints the keep-away (measured jitter) of every valid track of a live stream, one track per line:
// "<index> <type> <codec> <source track or -> <minkeepaway ms>".
#include <mist/dtsc.h>

#include <cstdio>

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s stream\n", argv[0]);
    return 2;
  }
  DTSC::Meta meta(argv[1], false);
  if (!meta) {
    fprintf(stderr, "stream %s has no metadata\n", argv[1]);
    return 1;
  }
  for (const size_t track : meta.getValidTracks()) {
    const size_t source = meta.getSourceTrack(track);
    char sourceText[32] = "-";
    if (source != INVALID_TRACK_ID) { snprintf(sourceText, sizeof(sourceText), "%zu", source); }
    printf("%zu %s %s %s %" PRIu64 "\n", track, meta.getType(track).c_str(), meta.getCodec(track).c_str(), sourceText,
           meta.getMinKeepAway(track));
  }
  return 0;
}
