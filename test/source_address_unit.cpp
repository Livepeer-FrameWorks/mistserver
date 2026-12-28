#include "../src/input/rist_address.h"
#include "../src/input/source_rules.h"
#include "../src/input/srt_address.h"

#include <mist/defines.h>
#include <mist/shared_memory.h>
#include <mist/util.h>

#include <arpa/inet.h>
#include <cstdlib>
#include <cstring>
#include <ifaddrs.h>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>

static int failed = 0;

static void check(bool ok, const std::string & what) {
  if (!ok) {
    std::cerr << "FAIL: " << what << std::endl;
    ++failed;
  }
}

static sockaddr_storage parse(const std::string & ip) {
  sockaddr_storage out;
  memset(&out, 0, sizeof(out));
  if (ip.find(':') == std::string::npos) {
    out.ss_family = AF_INET;
    if (inet_pton(AF_INET, ip.c_str(), &((sockaddr_in *)&out)->sin_addr) != 1) { abort(); }
  } else {
    out.ss_family = AF_INET6;
    if (inet_pton(AF_INET6, ip.c_str(), &((sockaddr_in6 *)&out)->sin6_addr) != 1) { abort(); }
  }
  return out;
}

static bool mayConnect(const std::string & url, const std::string & ip) {
  const sockaddr_storage addr = parse(ip);
  return HTTP::sourceMayConnect(HTTP::URL(url), (const sockaddr *)&addr);
}

/// A name whose DNS points at this host, as a source's owner can make it do at any moment.
static int resolveToLoopback(const char *, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
  return ::getaddrinfo("127.0.0.1", service, hints, res);
}

static int resolveToPublic(const char *, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
  return ::getaddrinfo("1.2.3.4", service, hints, res);
}

/// The resolver of a host with no IPv6 address, such as a container on a default Docker bridge:
/// AI_ADDRCONFIG leaves out every IPv6 result, IPv6 literals included.
static int resolveWithoutIPv6(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
  if (!hints || !(hints->ai_flags & AI_ADDRCONFIG)) { return ::getaddrinfo(node, service, hints, res); }
  if (hints->ai_family == AF_INET6) { return EAI_NONAME; }
  struct addrinfo v4 = *hints;
  v4.ai_flags &= ~AI_ADDRCONFIG;
  if (v4.ai_family == AF_UNSPEC) { v4.ai_family = AF_INET; }
  return ::getaddrinfo(node, service, &v4, res);
}

/// Checks what librist gets for an address it parsed from a source; nothing if it may not connect.
static void checkRist(const std::string & source, const std::string & parsed, const std::string & expected) {
  HTTP::restrictToSource(source, true);
  std::string address = parsed;
  if (!Mist::pinRistAddress(address)) { address.clear(); }
  check(address == expected, "RIST address " + parsed + " becomes '" + address + "', not '" + expected + "'");
}

/// Checks which host and port are checked for an address that librist listens on; port 0 if none.
static void checkRistListener(const std::string & address, const std::string & expectedHost, int expectedPort) {
  Mist::RistAddress parsed;
  if (!Mist::parseRistAddress(address, parsed) || !parsed.listen) { parsed = Mist::RistAddress(); }
  check(parsed.host == expectedHost && parsed.port == expectedPort,
        "RIST listener " + address + " is '" + parsed.host + "' port " + std::to_string(parsed.port) + ", not '" +
          expectedHost + "' port " + std::to_string(expectedPort));
}

/// Checks what srt-live-transmit gets for an SRT source; nothing if it may not be read.
static void checkSrt(const std::string & source, const std::string & expected) {
  HTTP::restrictToSource(source, true);
  std::string pinned;
  if (!Mist::pinSrtSource(source, pinned)) { pinned.clear(); }
  check(pinned == expected, "SRT source " + source + " becomes '" + pinned + "', not '" + expected + "'");
}

/// The addresses source_denied_cidrs refuses, for a source that names a public server.
static void checkDenied() {
  const std::string source = "https://origin.example.com/live/index.m3u8";
  const std::string denied = "8.8.4.0/24, 1.0.0.1,2606:4700::1111,2620:fe::/48";
  HTTP::restrictToSource(source, true, "", denied);
  check(mayConnect(source, "1.1.1.1"), "a source reaches an address that is not denied");
  check(mayConnect("https://cdn.example.net/seg.ts", "8.8.8.8"), "and so does what it leads to");
  for (const char *link : {"https://origin.example.com/seg.ts", "https://8.8.4.4/seg.ts", "http://cdn.example.net:8080/key"}) {
    for (const char *ip : {"8.8.4.4", "1.0.0.1", "2606:4700::1111", "2620:fe::9"}) {
      check(!mayConnect(link, ip), std::string(link) + " does not lead to the denied " + ip);
    }
  }
  // An IPv6 address that reaches a denied IPv4 address: mapped, NAT64, 6to4 and compatible.
  for (const char *ip : {"::ffff:8.8.4.4", "64:ff9b::808:404", "2002:808:404::1", "::8.8.4.4"}) {
    check(!mayConnect(source, ip), std::string(ip) + " embeds a denied IPv4 address");
  }
  check(mayConnect(source, "64:ff9b::808:808"), "an embedded IPv4 address that is not denied is reached");

  // A source that names the denied address itself, whatever connects to it.
  for (const char *own : {"http://8.8.4.4/a.ts", "http-hls://8.8.4.4/a", "rtsp://8.8.4.4/a", "dtsc://8.8.4.4/a",
                          "srt://8.8.4.4:9000", "rist://8.8.4.4:8000", "srt-fh://8.8.4.4/a", "/media/local.m3u8"}) {
    HTTP::restrictToSource(own, true, "", denied);
    check(!mayConnect("http://8.8.4.4/a", "8.8.4.4"), std::string(own) + " does not reach a denied address");
    check(mayConnect("http://1.1.1.1/a", "1.1.1.1"), std::string(own) + " reaches another public address");
  }
  // An approved private source, and one that may use private names.
  for (bool publicNames : {true, false}) {
    HTTP::restrictToSource("rtsp://192.168.1.20:554/a", publicNames, "", "192.168.1.0/24");
    check(!mayConnect("rtsp://192.168.1.20:554/a", "192.168.1.20"), "a denied range includes approved private sources");
  }

  // An entry that cannot be read could be any address.
  for (const char *unreadable : {"8.8.4.4,origin.example.com", "8.8.4.4/33", "8.8.4", "[\"8.8.4.4\"]", "null"}) {
    HTTP::restrictToSource(source, false, "", unreadable);
    check(!mayConnect(source, "1.1.1.1"), std::string(unreadable) + " refuses every address");
    HTTP::restrictToSource("/media/local.m3u8", false, "", unreadable);
    check(!mayConnect("http://1.1.1.1/a", "1.1.1.1"), std::string(unreadable) + " also does so for a local source");
  }
  for (const char *empty : {"", " ", ","}) {
    HTTP::restrictToSource(source, true, "", empty);
    check(mayConnect(source, "8.8.4.4"), "an empty list denies nothing");
  }
  // The list is that of the last source.
  HTTP::restrictToSource(source, true, "", "unreadable");
  HTTP::restrictToSource(source, true);
  check(mayConnect(source, "8.8.4.4"), "a source without a list denies nothing");

  // A relay between servers reaches the server it names, and only that one.
  const std::string relay = "dtsc://edge-2.example.com:4200/live?token=relay.abc";
  for (const std::string & list : {denied, std::string("unreadable")}) {
    HTTP::restrictToSource(relay, true, "relay.", list);
    check(mayConnect(relay, "8.8.4.4"), "a relay reaches a server with a denied address");
    check(!mayConnect("dtsc://edge-3.example.com:4200", "8.8.4.4"), "but no other host");
    check(!mayConnect("dtsc://edge-2.example.com:4201", "8.8.4.4"), "nor another port");
    for (const char *other :
         {"dtsc://edge-2.example.com:4200/live?token=other.abc", "dtsc://edge-2.example.com:4200/live?token=xrelay.abc",
          "dtsc://edge-2.example.com:4200/live?token=%72elay.abc",
          "http://edge-2.example.com:4200/a.m3u8?token=relay.abc", "rtsp://edge-2.example.com:4200/a?token=relay.abc"}) {
      HTTP::restrictToSource(other, true, "relay.", list);
      check(!mayConnect(other, "8.8.4.4"), std::string(other) + " is not a relay");
    }
    HTTP::restrictToSource(relay, true, "", list);
    check(!mayConnect(relay, "8.8.4.4"), "without a configured prefix no source is a relay");
  }
  // A link that names a relay does not make its source one: only the configured source counts.
  HTTP::restrictToSource(source, true, "relay.", denied);
  check(!mayConnect(relay, "8.8.4.4"), "a redirect to a relay URL is no relay");

  // librist and srt-live-transmit get no denied address, also when a name resolves to one.
  Socket::setAddrInfoResolver(resolveToPublic);
  for (const char *own : {"rist://origin.example.com:8000", "rist://1.2.3.4:8000"}) {
    HTTP::restrictToSource(own, true, "", "1.2.3.0/24");
    std::string address = own;
    check(!Mist::pinRistAddress(address), std::string(own) + " is not given to librist");
  }
  for (const char *own : {"srt://origin.example.com:9000", "srt://1.2.3.4:9000"}) {
    HTTP::restrictToSource(own, true, "", "1.2.3.0/24");
    std::string pinned;
    check(!Mist::pinSrtSource(own, pinned), std::string(own) + " is not given to srt-live-transmit");
  }
  Socket::setAddrInfoResolver(nullptr);
  HTTP::restrictToSource("", false);
}

/// Checks what source_denied_cidrs of a stream's configuration comes to.
static void checkDeniedRules() {
  JSON::Value rules;
  check(Mist::deniedSourceRanges("", rules) == "", "a conversion without a stream has no denied ranges");
  rules["source"] = "https://origin.example.com/a.m3u8";
  check(Mist::deniedSourceRanges("stream", rules) == "", "a stream without the option has no denied ranges");
  rules["source_denied_cidrs"] = "8.8.4.4,1.0.0.1";
  check(Mist::deniedSourceRanges("stream", rules) == "8.8.4.4,1.0.0.1", "a stream's denied ranges are used");
  // A value that is no text may not read as an empty list.
  rules["source_denied_cidrs"].null();
  rules["source_denied_cidrs"].append("8.8.4.4");
  const std::string source = "https://origin.example.com/a.m3u8";
  HTTP::restrictToSource(source, true, "", Mist::deniedSourceRanges("stream", rules));
  check(!mayConnect(source, "1.1.1.1"), "a list that is no text refuses every address");

  // Without the configuration of a stream that has one, what it refused is not known.
  const std::string stream = "srcdenied" + std::to_string(getpid());
  const JSON::Value none;
  check(Mist::deniedSourceRanges(stream, none) == "", "a stream that is not configured has no denied ranges");
  IPC::sharedPage global(SHM_GLOBAL_CONF, 0, false, false);
  if (global) {
    std::cout << "SKIP a controller runs on this host: withdrawn configurations are not tested" << std::endl;
  } else {
    global.init(SHM_GLOBAL_CONF, 4096, true, false);
    if (!global) { abort(); }
    Util::RelAccX fields(global.mapped, false);
    fields.addField(GLOBAL_CONF_WITHDRAWN, RAX_STRING, GLOBAL_CONF_WITHDRAWN_LEN);
    fields.setRCount(1);
    fields.setEndPos(1);
    fields.setReady();
    fields.setString(GLOBAL_CONF_WITHDRAWN, stream);
    HTTP::restrictToSource(source, true, "", Mist::deniedSourceRanges(stream + "+one", none));
    check(!mayConnect(source, "1.1.1.1"), "a stream whose configuration was withdrawn reaches no address");
    check(Mist::deniedSourceRanges(stream + "2", none) == "", "but that does not go for another stream");
  }
  HTTP::restrictToSource("", false);
}

int main() {
  checkDenied();
  checkDeniedRules();

  // librist takes the first colon after the host, which brackets end, and any number as a port. An
  // address that could be read in another way is refused.
  checkRistListener("rist://@127.0.0.1:5000", "127.0.0.1", 5000);
  checkRistListener("rist://1.2.3.4:8000/@127.0.0.1:5000", "127.0.0.1", 5000);
  checkRistListener("@:5000", "0.0.0.0", 5000);
  checkRistListener("@[]:5000", "::", 5000);
  checkRistListener("@[::1]:5000", "::1", 5000);
  checkRistListener("@::1:5000", "", 0);
  checkRistListener("@::5000", "", 0);
  checkRistListener("@127.0.0.1:5000:6000", "", 0);
  checkRistListener("@127.0.0.1:5000x", "", 0);
  checkRistListener("@127.0.0.1:+5000", "", 0);
  checkRistListener("@127.0.0.1:70536", "", 0);
  checkRistListener("@127.0.0.1:0", "", 0);
  checkRistListener("@127.0.0.1:", "", 0);
  checkRistListener("@127.0.0.1", "", 0);
  checkRistListener("@[::1:5000", "", 0);
  checkRistListener("@[::1]x:5000", "", 0);
  checkRistListener("@[::1]", "", 0);
  checkRistListener("@", "", 0);
  checkRistListener("127.0.0.1:5000", "", 0);

  const char *publicAddresses[] = {
    "1.1.1.1",     "8.8.8.8",      "100.63.255.255", "100.128.0.1",     "172.15.0.1",     "172.32.0.1",
    "192.167.1.1", "198.17.1.1",   "223.1.1.1",      "2606:4700::1111", "::ffff:1.1.1.1", "64:ff9b::101:101",
    "192.88.98.1", "192.88.100.1", "168.63.129.15",  "2001:200::1",     "3ffe::1"};
  for (const char *ip : publicAddresses) {
    const sockaddr_storage a = parse(ip);
    check(Socket::isPublicAddress((const sockaddr *)&a), std::string(ip) + " is public");
  }
  const char *internal[] = {"0.0.0.0",
                            "0.1.2.3",
                            "10.0.0.1",
                            "100.64.0.1",
                            "100.127.255.255",
                            "127.0.0.1",
                            "127.8.9.1",
                            "168.63.129.16",
                            "169.254.169.254",
                            "172.16.0.1",
                            "172.31.255.1",
                            "192.0.0.1",
                            "192.88.99.1",
                            "192.168.1.1",
                            "198.18.0.1",
                            "198.19.255.1",
                            "224.0.0.1",
                            "255.255.255.255",
                            "::",
                            "::1",
                            "::127.0.0.1",
                            "::ffff:127.0.0.1",
                            "::ffff:10.0.0.1",
                            "64:ff9b::7f00:1",
                            "64:ff9b::a9fe:a9fe",
                            "64:ff9b::a83f:8110",
                            "2002:7f00:1::",
                            "2002:a00:1::1",
                            "2001::1",
                            "2001:2::1",
                            "2001:20::1",
                            "2001:1ff::1",
                            "2001:db8::1",
                            "3fff::1",
                            "3fff:fff::1",
                            "fc00::1",
                            "fd12::1",
                            "fe80::1",
                            "fec0::1",
                            "ff02::1",
                            "100::1"};
  for (const char *ip : internal) {
    const sockaddr_storage a = parse(ip);
    check(!Socket::isPublicAddress((const sockaddr *)&a), std::string(ip) + " is not public");
  }

  // A public source may spread over other public hosts (CDNs, redirects, keys) and nothing else.
  HTTP::restrictToSource("https://origin.example.com/live/index.m3u8", false);
  check(mayConnect("https://origin.example.com/seg.ts", "1.1.1.1"), "a source reaches its own public host");
  check(mayConnect("https://cdn.example.net:8443/seg.ts", "8.8.8.8"), "a source reaches a public CDN on another host and port");
  check(mayConnect("http://keys.example.org/key", "2606:4700::1111"), "a source reaches a public key server");
  check(!mayConnect("http://127.0.0.1:4242/", "127.0.0.1"), "a source does not reach another service on this host");
  check(!mayConnect("http://cdn.example.net/", "10.0.0.1"), "another host does not lead to a private address");
  check(!mayConnect("https://origin.example.com/seg.ts", "127.0.0.1"), "the source's own name does not lead to this host");
  check(!mayConnect("https://origin.example.com/seg.ts", "::ffff:127.0.0.1"), "nor as an IPv4-mapped address");
  check(!mayConnect("https://origin.example.com/seg.ts", "169.254.169.254"), "nor to a metadata service");
  check(mayConnect("https://origin.example.com/seg.ts", "10.0.0.1"), "a source's own name may be a private host by default");
  check(!mayConnect("https://origin.example.com:8443/seg.ts", "10.0.0.1"), "but not on another port");
  HTTP::restrictToSource("https://origin.example.com/live/index.m3u8", true);
  check(!mayConnect("https://origin.example.com/seg.ts", "10.0.0.1"), "a source that must have a public name may not");
  check(mayConnect("https://cdn.example.net/seg.ts", "8.8.8.8"), "and still reaches a public CDN");
  check(!HTTP::sourceMayOpen(HTTP::URL("file:///etc/hostname")), "a network source does not open a local file");
  check(!HTTP::sourceMayOpen(HTTP::URL("s3+https://bucket.example.com/x")), "nor uses this server's storage credentials");
  check(HTTP::sourceMayOpen(HTTP::URL("https://cdn.example.net/seg.ts")), "a network source opens other network resources");

  // Literal sources are chosen as they are: the artifact relay on this host, or an approved private host.
  HTTP::restrictToSource("http://127.0.0.1:18007/internal/artifact/vod/a.mkv", true);
  check(mayConnect("http://127.0.0.1:18007/internal/artifact/vod/a.mkv.dtsh", "127.0.0.1"), "a local relay source keeps working");
  check(!mayConnect("http://127.0.0.1:4242/api2", "127.0.0.1"), "a local relay source reaches no other local port");
  HTTP::restrictToSource("http://[::1]:18007/a.mkv", true);
  check(mayConnect("http://[::1]:18007/a.mkv", "::1"), "a local IPv6 relay source keeps working");
  HTTP::restrictToSource("http://localhost:18007/a.mkv", true);
  check(mayConnect("http://localhost:18007/a.mkv", "127.0.0.1"), "a relay source on localhost keeps working");
  HTTP::restrictToSource("rtsp://192.168.1.20:554/stream", true);
  check(mayConnect("rtsp://192.168.1.20:554/stream", "192.168.1.20"), "an approved private camera keeps working");
  // A relay between servers may use a private name, but only with the configured token prefix.
  const std::string relay = "dtsc://edge-2.example.com:4200/live?a=1&token=relay.abc";
  HTTP::restrictToSource(relay, true, "relay.");
  check(mayConnect(relay, "10.0.0.1"), "a relay reaches a server with a private address");
  check(!mayConnect(relay, "127.0.0.1"), "a relay does not reach this host");
  check(!mayConnect(relay, "169.254.169.254"), "nor a metadata service");
  check(!mayConnect("dtsc://edge-3.example.com:4200", "10.0.0.1"), "nor another host with a private address");
  HTTP::restrictToSource(relay, true, "");
  check(!mayConnect(relay, "10.0.0.1"), "without a configured prefix no source is a relay");
  for (const char *other :
       {"dtsc://edge-2.example.com:4200/live?token=other.abc", "dtsc://edge-2.example.com:4200/live?token=xrelay.abc",
        "dtsc://edge-2.example.com:4200/live?xtoken=relay.abc", "http://edge-2.example.com:4200/a.m3u8?token=relay.abc"}) {
    HTTP::restrictToSource(other, true, "relay.");
    check(!mayConnect(other, "10.0.0.1"), std::string(other) + " is not a relay");
  }
  HTTP::restrictToSource("srt://origin.example.com:9000?streamid=a", true);
  check(mayConnect("srt://origin.example.com:9000", "1.1.1.1"), "an SRT source reaches its public host");
  check(!mayConnect("srt://origin.example.com:9000", "127.0.0.1"), "an SRT source's name does not lead to this host");
  check(!mayConnect("srt://origin.example.com:9000", "10.0.0.1"), "nor to a private address");
  HTTP::restrictToSource("srt://192.168.1.20:9000", true);
  check(mayConnect("srt://192.168.1.20:9000", "192.168.1.20"), "an approved private SRT source keeps working");
  // A forced container is still the same HTTP source.
  HTTP::restrictToSource("https-hls://origin.example.com/live", true);
  check(!mayConnect("http://127.0.0.1:4242/", "127.0.0.1"), "a source with a forced container is restricted too");
  check(mayConnect("https://cdn.example.net/seg.ts", "8.8.8.8"), "and still reaches a public CDN");
  // Numeric names that some resolvers read as addresses are names.
  for (const char *host : {"2130706433", "0x7f000001", "127.1", "0177.0.0.1"}) {
    HTTP::restrictToSource(std::string("http://") + host + ":4242/a.m3u8", false);
    check(!mayConnect(std::string("http://") + host + ":4242/a.m3u8", "127.0.0.1"), std::string(host) + " does not reach this host");
  }
  HTTP::restrictToSource("/media/local.m3u8", false);
  check(HTTP::sourceMayOpen(HTTP::URL("file:///media/seg.ts")), "a local source opens local files");

  // librist gets a checked numeric address, and the host it would use is the one that is checked.
  Socket::setAddrInfoResolver(resolveToPublic);
  checkRist("rist://origin.example.com:8000", "rist://origin.example.com:8000", "1.2.3.4:8000");
  Socket::setAddrInfoResolver(resolveToLoopback);
  checkRist("rist://origin.example.com:8000", "rist://origin.example.com:8000", "");
  checkRist("rist://1.2.3.4:8000/origin.example.com:5000", "rist://1.2.3.4:8000/origin.example.com:5000", "");
  // A numeric address is pinned as it is, whether or not this host has an address of its family:
  // reaching it is up to the network, as it is for librist with the address unpinned.
  for (Socket::AddrInfoResolver resolver : {(Socket::AddrInfoResolver)resolveWithoutIPv6, (Socket::AddrInfoResolver)0}) {
    Socket::setAddrInfoResolver(resolver);
    const std::string host = resolver ? " on a host without IPv6" : "";
    checkRist("rist://192.168.1.20:8000", "rist://192.168.1.20:8000", "192.168.1.20:8000");
    checkRist("rist://[2606:4700::1111]:8000", "rist://[2606:4700::1111]:8000", "[2606:4700::1111]:8000");
    check(Socket::getAddrs("2606:4700::1111", 8000, AF_UNSPEC, false).size() == 1, "an IPv6 literal resolves to itself" + host);
    check(Socket::getAddrs("1.2.3.4", 8000, AF_UNSPEC, false).size() == 1, "an IPv4 literal resolves to itself" + host);
    Socket::UDPConnection udp;
    check(udp.bind(0, "::ffff:127.0.0.1"), "a UDP socket binds to an IPv4-mapped IPv6 literal" + host);
    udp.close();
  }
  // A TCP connection reaches a literal the same way, and a rule on an IPv4 address also refuses that
  // address written as IPv6.
  {
    Socket::setAddrInfoResolver(resolveWithoutIPv6);
    Socket::Server server(0, "127.0.0.1", true);
    std::string bound;
    uint32_t port = 0;
    Socket::getSocketName(server.getSocket(), bound, port);
    const std::string literal = "::ffff:127.0.0.1";
    const HTTP::URL url("http://[" + literal + "]:" + std::to_string(port) + "/live.ts");
    const auto rule = [&url](const sockaddr *addr) { return HTTP::sourceMayConnect(url, addr); };
    for (const char *denied : {"127.0.0.0/8", "127.0.0.1", "::ffff:127.0.0.1"}) {
      HTTP::restrictToSource(url.getUrl(), false, "", denied);
      Socket::Connection refused;
      refused.open(literal, port, false, false, "", false, "", rule);
      check(!refused && refused.getError() == "address not allowed for this source",
            "an IPv4-mapped literal is refused by the rule on " + std::string(denied) + ", not with: " + refused.getError());
    }
    check(!server.accept(true), "and nothing arrives");
    HTTP::restrictToSource(url.getUrl(), false);
    Socket::Connection reached;
    reached.open(literal, port, false, false, "", false, "", rule);
    check(reached, "a TCP connection reaches an IPv4-mapped IPv6 literal on a host without IPv6: " + reached.getError());
    reached.setHost("2606:4700::1111");
    check(reached.isAddress("2606:4700::1111"), "a connection takes an IPv6 literal as its host on a host without IPv6");
    reached.close();
    server.close();
  }
  // A name still only resolves to the families this host has.
  Socket::setAddrInfoResolver(resolveWithoutIPv6);
  bool namedIPv6 = false;
  for (const Socket::Address & addr : Socket::getAddrs("localhost", 8000, AF_UNSPEC, false)) {
    namedIPv6 |= addr.family() == AF_INET6;
  }
  check(!namedIPv6, "a name is not resolved to IPv6 on a host without it");
  Socket::setAddrInfoResolver(nullptr);
  checkRist("rist://1.2.3.4:8000/127.0.0.1:5000", "rist://1.2.3.4:8000/127.0.0.1:5000", "");
  checkRist("rist://1.2.3.4:8000/:5000", "rist://1.2.3.4:8000/:5000", "");
  checkRist("rist://1.2.3.4:8000", "rist://[1.2.3.4:8000", "");
  checkRist("rist://@0.0.0.0:8000", "rist://@0.0.0.0:8000", "rist://@0.0.0.0:8000");

  // srt-live-transmit gets a checked numeric address for the host it connects to, in caller and in
  // rendezvous mode. An address it listens on is given as it is.
  Socket::setAddrInfoResolver(resolveToPublic);
  checkSrt("srt://origin.example.com:9000?streamid=live", "srt://1.2.3.4:9000?streamid=live");
  checkSrt("srt://origin.example.com", "srt://1.2.3.4:8889");
  Socket::setAddrInfoResolver(resolveToLoopback);
  checkSrt("srt://origin.example.com:9000", "");
  checkSrt("srt://origin.example.com:9000?mode=caller", "");
  checkSrt("srt://origin.example.com:9000?mode=rendezvous", "");
  checkSrt("srt://origin.example.com:9000?adapter=0.0.0.0", "");
  checkSrt("srt://origin.example.com:9000?bind=:5000", "");
  checkSrt("srt://:9000", "srt://:9000");
  checkSrt("srt://0.0.0.0:9000?mode=listener", "srt://0.0.0.0:9000?mode=listener");
  // A mode that srt-live-transmit could read in another way than this check is refused.
  checkSrt("srt://origin.example.com:9000?mode=listener&mode=caller", "");
  checkSrt("srt://origin.example.com:9000?mode=Caller", "");
  Socket::setAddrInfoResolver(nullptr);
  checkSrt("srt://127.0.0.1:9000", "srt://127.0.0.1:9000");
  checkSrt("srt://127.1:9000", "");
  checkSrt("srt://192.168.1.20:9000?latency=200", "srt://192.168.1.20:9000?latency=200");
  checkSrt("srt://[2606:4700::1111]:9000", "srt://[2606:4700::1111]:9000");

  // The check is on the connected address: a name that resolves elsewhere when connecting is refused.
  Socket::Server server(0, "127.0.0.1", true);
  std::string host;
  uint32_t port = 0;
  Socket::getSocketName(server.getSocket(), host, port);
  Socket::setAddrInfoResolver(resolveToLoopback);
  const std::string rebound = "http://origin.example.com:" + std::to_string(port) + "/index.m3u8";
  HTTP::restrictToSource(rebound, false);
  HTTP::Downloader restricted;
  restricted.retryCount = 1;
  restricted.dataTimeout = 1;
  restricted.get(rebound);
  check(!server.accept(true), "a name that now resolves to this host is not connected to");
  // Without the rule the same request does arrive, so the refusal above is the rule's.
  HTTP::Downloader trusted;
  trusted.followSourceRules = false;
  trusted.retryCount = 1;
  trusted.dataTimeout = 1;
  std::thread request([&]() { trusted.get(rebound); });
  bool arrived = false;
  for (int i = 0; i < 100 && !arrived; ++i) {
    Socket::Connection c = server.accept(true);
    arrived = c;
    c.close();
    usleep(20000);
  }
  server.close();
  request.join();
  check(arrived, "a destination configured for the server itself is not restricted");
  Socket::setAddrInfoResolver(nullptr);

  // A source that must have a public name never reaches this host by an address of its own
  // interfaces, public or private, also when it names that address literally. A source the
  // server's own configuration gives keeps reaching it.
  std::deque<std::string> own;
  struct ifaddrs *interfaces = 0;
  if (!getifaddrs(&interfaces)) {
    for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
      if (!i->ifa_addr || Socket::isHostOrLinkAddress(i->ifa_addr)) { continue; }
      char text[INET6_ADDRSTRLEN];
      if (i->ifa_addr->sa_family == AF_INET) {
        inet_ntop(AF_INET, &((const sockaddr_in *)i->ifa_addr)->sin_addr, text, sizeof(text));
      } else if (i->ifa_addr->sa_family == AF_INET6) {
        inet_ntop(AF_INET6, &((const sockaddr_in6 *)i->ifa_addr)->sin6_addr, text, sizeof(text));
      } else {
        continue;
      }
      own.push_back(text);
    }
    freeifaddrs(interfaces);
  }
  if (own.empty()) { std::cout << "SKIP this host has no address beyond loopback and link-local" << std::endl; }
  for (const std::string & ip : own) {
    const std::string host = ip.find(':') == std::string::npos ? ip : "[" + ip + "]";
    const sockaddr_storage a = parse(ip);
    check(Socket::isOwnAddress((const sockaddr *)&a), ip + " is an address of this host");
    HTTP::restrictToSource("rtsp://origin.example.com:554/stream", true);
    check(!mayConnect("rtsp://origin.example.com:554/stream", ip), "a public source name does not lead to this host's " + ip);
    HTTP::restrictToSource("rtsp://" + host + ":554/stream", true);
    check(!mayConnect("rtsp://" + host + ":554/stream", ip), "a source that names this host's " + ip + " does not reach it");
    HTTP::restrictToSource("rtsp://" + host + ":554/stream", false);
    check(mayConnect("rtsp://" + host + ":554/stream", ip), "a configured source on this host's " + ip + " keeps working");
  }
  for (const char *ip : {"1.1.1.1", "10.255.255.254", "2606:4700::1111"}) {
    const sockaddr_storage a = parse(ip);
    check(!Socket::isOwnAddress((const sockaddr *)&a), std::string(ip) + " is not an address of this host");
  }

  if (!failed) { std::cout << "sources reach public hosts and their own host only" << std::endl; }
  return failed ? 1 : 0;
}
