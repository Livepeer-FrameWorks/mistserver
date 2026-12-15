#include <mist/comms.h>

#include <iostream>
#include <string>

namespace {
  int fail(const std::string & message) {
    std::cerr << message << std::endl;
    return 1;
  }
} // namespace

int main() {
  // The four lines older builds send keep their place; Origin, Referer, the session token and the
  // viewer's User-Agent follow on lines 5 to 8, and the payload ends with a newline so empty trailing
  // lines survive parsing.
  const std::string payload =
    Comms::playRewritePayload("pb", "203.0.113.9", "HTTP", "http://edge/json_pb.js?x=1", "https://embed.example",
                              "https://embed.example/watch", "tok", "Mozilla/5.0 (X11; Linux x86_64) Firefox/133.0");
  if (payload !=
      "pb\n203.0.113.9\nHTTP\nhttp://edge/json_pb.js?x=1\nhttps://embed.example\n"
      "https://embed.example/watch\ntok\nMozilla/5.0 (X11; Linux x86_64) Firefox/133.0\n") {
    return fail("PLAY_REWRITE payload layout changed: " + payload);
  }
  if (Comms::playRewritePayload("pb", "h", "RTMP", "u", "", "", "", "") != "pb\nh\nRTMP\nu\n\n\n\n\n") {
    return fail("empty origin, referer, token and User-Agent must still be written");
  }
  // A token decoded from the query string or a User-Agent header can hold line breaks; they must not
  // add or shift lines.
  if (Comms::playRewritePayload("pb", "h", "HTTP", "u", "o\r\n", "r\n", "a\nb\rc", "agent\r\nX-Injected: 1") !=
      "pb\nh\nHTTP\nu\no\nr\nabc\nagentX-Injected: 1\n") {
    return fail("line breaks inside a value must be dropped");
  }
  return 0;
}
