#include <mist/dtsc.h>
#include <mist/url.h>

#include <iostream>
#include <string>

int main() {
  const char *cases[][2] = {
    {"rtmp://live.example.com/app/secretkey", "rtmp://live.example.com"},
    {"rtmps://user:password@live.example.com:443/app/secretkey?auth=secret", "rtmps://live.example.com:443"},
    {"srt://ingest.example.com:9000?streamid=secretkey&passphrase=secret", "srt://ingest.example.com:9000"},
    {"rist://[2001:db8::1]:8000?secret=secretkey", "rist://[2001:db8::1]:8000"},
    {"https://whip.example.com/whip/secretkey#secret", "https://whip.example.com"},
    {"ts-exec:srt-live-transmit file://con srt://host:9000?passphrase=secret", "ts-exec:<command>"},
    {"mkv-exec:send --key secretkey", "mkv-exec:<command>"},
    {"/recordings/stream.mkv?token=secret", "/recordings/stream.mkv"},
    {"file:///recordings/stream.mkv?token=secret", "file:///recordings/stream.mkv"},
    {"http://localhost:18007/triggers?k=secret", "http://localhost:18007"},
    {"http://localhost:18007?k=secret", "http://localhost:18007"},
    {"http://localhost?k=secret:1@x/y", "http://localhost"},
    {"/usr/local/bin/handler", "/usr/local/bin/handler"},
    {"", ""},
  };
  int failed = 0;
  for (const auto & test : cases) {
    const std::string got = HTTP::logTarget(test[0]);
    if (got != test[1] || got.find("secret") != std::string::npos || got.find("password") != std::string::npos) {
      std::cerr << "FAIL: " << test[0] << " is logged as " << got << ", want " << test[1] << std::endl;
      ++failed;
    }
  }

  // A track that is gone, as after its stream lost it, has no newest time and must not be read.
  DTSC::Meta meta;
  meta.reInit("", true);
  if (meta.getNowms(7) || meta.getNowms(INVALID_TRACK_ID)) {
    std::cerr << "FAIL: a missing track has a newest time" << std::endl;
    ++failed;
  }
  if (!failed) {
    std::cout << "push targets are logged without keys, and a missing track has no newest time" << std::endl;
  }
  return failed ? 1 : 0;
}
