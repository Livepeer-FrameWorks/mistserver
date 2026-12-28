#include <mist/downloader.h>
#include <mist/json.h>
#include <mist/socket.h>

#include <arpa/inet.h>
#include <cstdlib>
#include <cstring>
#include <ifaddrs.h>
#include <iostream>
#include <string>

static int failed = 0;

static void check(bool ok, const std::string & what) {
  if (!ok) {
    std::cerr << "FAIL: " << what << std::endl;
    ++failed;
  }
}

static bool allowed(const std::string & ip) {
  sockaddr_storage out;
  memset(&out, 0, sizeof(out));
  if (ip.find(':') == std::string::npos) {
    out.ss_family = AF_INET;
    if (inet_pton(AF_INET, ip.c_str(), &((sockaddr_in *)&out)->sin_addr) != 1) { abort(); }
  } else {
    out.ss_family = AF_INET6;
    if (inet_pton(AF_INET6, ip.c_str(), &((sockaddr_in6 *)&out)->sin6_addr) != 1) { abort(); }
  }
  return HTTP::pushMayConnect((const sockaddr *)&out);
}

static JSON::Value rules(bool publicTargets) {
  JSON::Value r;
  r["source"] = "push://";
  if (publicTargets) { r["public_push_targets"] = true; }
  return r;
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

/// A name whose DNS points at this host, as a push target's owner can make it do at any moment.
static int resolveToLoopback(const char *, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
  return ::getaddrinfo("127.0.0.1", service, hints, res);
}

int main() {
  // A stream without the setting pushes anywhere, as the server's operator configured it.
  HTTP::restrictPushTargets(rules(false));
  for (const char *ip : {"127.0.0.1", "10.0.0.1", "169.254.169.254", "1.1.1.1"}) {
    check(allowed(ip), std::string("an unrestricted push reaches ") + ip);
  }

  HTTP::restrictPushTargets(rules(true));
  for (const char *ip : {"1.1.1.1", "8.8.8.8", "2606:4700::1111", "::ffff:1.1.1.1", "64:ff9b::101:101"}) {
    check(allowed(ip), std::string("a restricted push reaches public ") + ip);
  }
  for (const char *ip : {"127.0.0.1",
                         "::1",
                         "10.0.0.1",
                         "172.16.0.1",
                         "192.168.1.1",
                         "100.64.0.1",
                         "169.254.169.254",
                         "fe80::1",
                         "fd12::1",
                         "0.0.0.0",
                         "::",
                         "224.0.0.1",
                         "ff02::1",
                         "255.255.255.255",
                         "::ffff:127.0.0.1",
                         "64:ff9b::7f00:1",
                         "64:ff9b::a00:1",
                         "2002:a00:1::1",
                         "2001:db8::1",
                         "168.63.129.16",
                         "192.88.99.1",
                         "3fff::1"}) {
    check(!allowed(ip), std::string("a restricted push does not reach ") + ip);
  }

  // Operator exceptions, in the form RESTREAM_ALLOWED_PRIVATE_CIDRS and friends have.
  JSON::Value r = rules(true);
  r["push_allowed_cidrs"] = " 10.1.0.0/16, fd00:1::/32,192.168.5.5";
  HTTP::restrictPushTargets(r);
  check(allowed("10.1.2.3") && allowed("::ffff:10.1.2.3"), "an allowed range is reached");
  check(allowed("fd00:1::5") && allowed("192.168.5.5"), "an allowed IPv6 range and single address are reached");
  check(!allowed("10.2.0.1") && !allowed("192.168.5.6"), "addresses outside the allowed ranges are not");
  check(allowed("64:ff9b::a01:203"), "a NAT64 address reaches the allowed address it embeds");
  r["push_allowed_cidrs"] = "169.254.0.0/16,224.0.0.0/4,0.0.0.0/0";
  HTTP::restrictPushTargets(r);
  check(!allowed("169.254.169.254") && !allowed("169.254.170.2") && !allowed("100.100.100.200"),
        "no exception reaches a cloud metadata service");
  check(!allowed("168.63.129.16") && !allowed("64:ff9b::a83f:8110"), "no exception reaches the Azure host endpoint");
  check(!allowed("224.0.0.1") && !allowed("0.0.0.0"), "no exception reaches multicast or unspecified addresses");
  check(allowed("169.254.1.1") && allowed("127.0.0.2"), "an exception reaches other addresses it names");
  r["push_allowed_cidrs"] = "10.1.0.0/16,bogus,10.0.0.0/33";
  HTTP::restrictPushTargets(r);
  check(allowed("10.1.0.1") && !allowed("10.0.0.1"), "invalid allowed entries are ignored, valid ones kept");

  r = rules(true);
  r["push_allow_private"] = true;
  r["push_denied_cidrs"] = "10.9.0.0/16, 8.8.8.0/24";
  HTTP::restrictPushTargets(r);
  check(allowed("10.1.1.1") && allowed("172.31.1.1") && allowed("192.168.1.1") && allowed("fd12::1"),
        "push_allow_private reaches the private ranges");
  check(!allowed("fd00:ec2::254") && !allowed("fd20:ce::254") && allowed("fd20:ce::253"),
        "push_allow_private reaches no cloud metadata service");
  check(!allowed("100.64.0.1") && !allowed("127.0.0.1") && !allowed("169.254.1.1"),
        "push_allow_private reaches no shared, loopback or link-local addresses");
  check(!allowed("10.9.1.1") && !allowed("8.8.8.8") && allowed("8.8.4.4"), "denied ranges are refused");
  r["push_denied_cidrs"] = "10.9.0.0/16,nonsense";
  HTTP::restrictPushTargets(r);
  check(!allowed("1.1.1.1"), "a denied range that cannot be read refuses every destination");

  // A stream whose configuration cannot be read only pushes to public addresses.
  HTTP::restrictPushTargets(JSON::Value());
  check(allowed("1.1.1.1") && !allowed("10.0.0.1") && !allowed("127.0.0.1"), "a missing configuration allows public only");

  // This host's own addresses are refused, also where an exception covers them.
  r = rules(true);
  r["push_allowed_cidrs"] = "0.0.0.0/0,::/0";
  HTTP::restrictPushTargets(r);
  size_t own = 0;
  struct ifaddrs *interfaces = 0;
  if (!getifaddrs(&interfaces)) {
    for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
      if (!i->ifa_addr || (i->ifa_addr->sa_family != AF_INET && i->ifa_addr->sa_family != AF_INET6)) { continue; }
      char text[INET6_ADDRSTRLEN];
      const void *bytes = i->ifa_addr->sa_family == AF_INET ? (const void *)&((const sockaddr_in *)i->ifa_addr)->sin_addr
                                                            : (const void *)&((const sockaddr_in6 *)i->ifa_addr)->sin6_addr;
      inet_ntop(i->ifa_addr->sa_family, bytes, text, sizeof(text));
      check(!HTTP::pushMayConnect(i->ifa_addr), std::string("a push does not reach this host's own ") + text);
      ++own;
    }
    freeifaddrs(interfaces);
  }
  check(own > 0, "this host has interface addresses to check");
  check(allowed("10.255.255.254"), "an exception still reaches other hosts");

  // The check is on the address that is connected to: a name that resolves to this host is refused.
  HTTP::restrictPushTargets(rules(true));
  Socket::Server server(0, "127.0.0.1", true);
  std::string host;
  uint32_t port = 0;
  Socket::getSocketName(server.getSocket(), host, port);
  Socket::setAddrInfoResolver(resolveToLoopback);
  Socket::Connection c;
  c.open("target.example.com", port, false, false, "", false, "", HTTP::pushMayConnect);
  check(!c, "a push target name that resolves to this host is not connected to");
  check(!server.accept(true), "and nothing arrives");
  HTTP::Downloader dl;
  dl.retryCount = 1;
  dl.dataTimeout = 1;
  dl.destinationCheck = HTTP::pushMayConnect;
  dl.get("http://target.example.com:" + std::to_string(port) + "/whip");
  check(!server.accept(true), "a request with the push check does not reach this host either");
  Socket::UDPConnection udp;
  udp.SetDestination("target.example.com", port, HTTP::pushMayConnect);
  check(!udp.connectDestination(), "a UDP push to a name that resolves to this host gets no destination");
  // Written as IPv6, on a host without IPv6 as well, this host's address is refused by the rule.
  for (Socket::AddrInfoResolver resolver : {(Socket::AddrInfoResolver)resolveWithoutIPv6, (Socket::AddrInfoResolver)0}) {
    Socket::setAddrInfoResolver(resolver);
    c.open("::ffff:127.0.0.1", port, false, false, "", false, "", HTTP::pushMayConnect);
    check(!c && c.getError() == "address not allowed for this source",
          "an IPv4-mapped literal of this host is refused by the rule, not with: " + c.getError());
    check(!server.accept(true), "and nothing arrives");
  }
  Socket::setAddrInfoResolver(resolveToLoopback);
  HTTP::restrictPushTargets(rules(false));
  c.open("target.example.com", port, false, false, "", false, "", HTTP::pushMayConnect);
  check(c, "without the setting the same push connects, so the refusal is the setting's");
  c.close();
  server.close();
  Socket::setAddrInfoResolver(nullptr);

  if (!failed) { std::cout << "pushes reach the destinations their stream allows" << std::endl; }
  return failed ? 1 : 0;
}
