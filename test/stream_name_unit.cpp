#include <mist/stream.h>

#include <iostream>
#include <string>

/// The part of a stream name after the + is chosen by whoever opens the stream. It keeps its text,
/// but holds no line break and no way out of the folder that a source or recording puts it in.
int main() {
  int failed = 0;
  const std::string cases[][2] = {
    {"live+Name", "live+Name"},
    {"vod+dir/My film.mp4", "vod+dir/My film.mp4"},
    {"vod dir/file.mp4", "vod+dir/file.mp4"},
    {"vod+film..mp4", "vod+film..mp4"},
    {"vod+..film/...", "vod+..film/..."},
    {"vod+\xC3\xA9\xE2\x9C\x93.mp4", "vod+\xC3\xA9\xE2\x9C\x93.mp4"},
    {"vod+../../secret.mp4", "vod+secret.mp4"},
    {"vod+dir/../../secret.mp4", "vod+dir/secret.mp4"},
    {"vod+dir/..", "vod+dir/"},
    {"vod+..", "vod+"},
    {"vod+.\n./secret.mp4", "vod+secret.mp4"},
    {"live+a\r\nforged", "live+aforged"},
    {std::string("live+a\0b", 8), "live+ab"},
  };
  for (const auto & c : cases) {
    std::string name = c[0];
    Util::sanitizeName(name);
    if (name != c[1]) {
      std::cerr << "'" << c[0] << "' became '" << name << "' instead of '" << c[1] << "'" << std::endl;
      ++failed;
    }
  }
#ifndef NAMES_ONLY
  for (const char *name : {"live", "live+abc", "live+a-b_c.d/e", "live+", "live+\xC3\xA9"}) {
    if (!Util::nameFitsCommand(name)) {
      std::cerr << "'" << name << "' should fit a command" << std::endl;
      ++failed;
    }
  }
  for (const char *name : {"live+a b", "live+-y", "live+a'b", "live+a\"b", "live+a\\b", "live+$source"}) {
    if (Util::nameFitsCommand(name)) {
      std::cerr << "'" << name << "' should not fit a command" << std::endl;
      ++failed;
    }
  }
#endif
  return failed;
}
