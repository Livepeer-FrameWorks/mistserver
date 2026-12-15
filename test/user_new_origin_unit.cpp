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
  // The effective origin is the Origin header, or the Referer's origin when Origin is absent or "null".
  if (Comms::viewerSessionOrigin("https://Embed.Example", "https://other.example/x") != "https://embed.example") {
    return fail("Origin header must win and be lowercased");
  }
  if (Comms::viewerSessionOrigin("null", "https://embed.example:8443/watch?v=1") != "https://embed.example:8443") {
    return fail("a null Origin must fall back to the Referer's origin");
  }
  if (Comms::viewerSessionOrigin("", "") != "" || Comms::viewerSessionOrigin("", "not a url") != "") {
    return fail("no header must yield no origin");
  }

  // USER_NEW carries origin and referer on lines 8 and 9 and the viewer's User-Agent on line 10,
  // always, and ends with a newline so empty trailing lines survive parsing.
  std::string payload =
    Comms::userNewPayload("live+s", "203.0.113.9", "tok", "HLS", "http://edge/x", "sess", false, "https://embed.example",
                          "https://embed.example/watch", "Mozilla/5.0 (X11; Linux x86_64) Firefox/133.0");
  if (payload !=
      "live+s\n203.0.113.9\ntok\nHLS\nhttp://edge/x\nsess\nfalse\nhttps://embed.example\n"
      "https://embed.example/watch\nMozilla/5.0 (X11; Linux x86_64) Firefox/133.0\n") {
    return fail("USER_NEW payload layout changed: " + payload);
  }
  if (Comms::userNewPayload("live+s", "h", "", "RTMP", "u", "sess", true, "", "", "") != "live+s\nh\n\nRTMP\nu\nsess\ntrue\n\n\n\n") {
    return fail("empty origin, referer and User-Agent must still be written");
  }
  // A line break inside the User-Agent must not add or shift lines.
  if (Comms::userNewPayload("live+s", "h", "", "HLS", "u", "sess", false, "", "", "agent\r\nX-Injected: 1") !=
      "live+s\nh\n\nHLS\nu\nsess\nfalse\n\n\nagentX-Injected: 1\n") {
    return fail("line breaks inside the User-Agent must be dropped");
  }

  // Two requests that differ only in origin must not share a session: USER_NEW admitted the first origin only.
  Comms::Connections connections;
  const std::string ip(16, '\0');
  const std::string allowed = connections.generateSession("live+s", ip, "tok", "HLS", 0x0F, "https://allowed.example");
  const std::string other = connections.generateSession("live+s", ip, "tok", "HLS", 0x0F, "https://other.example");
  const std::string none = connections.generateSession("live+s", ip, "tok", "HLS", 0x0F);
  if (allowed == other || allowed == none || other == none) {
    return fail("a different viewer origin must yield a different session");
  }
  if (allowed != connections.generateSession("live+s", ip, "tok", "HLS", 0x0F, "https://allowed.example")) {
    return fail("the same origin must keep its session");
  }
  return 0;
}
