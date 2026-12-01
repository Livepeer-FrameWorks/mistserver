#pragma once
#include <mist/downloader.h>
#include <mist/socket.h>

#include <arpa/inet.h>
#include <cstdlib>
#include <string>

namespace Mist {
  /// An address that librist parsed from its URL.
  struct RistAddress {
      bool listen = false; ///< Whether librist opens the port ("@"), instead of connecting to it.
      std::string host; ///< Without brackets.
      int port = 0;
  };

  /// Reads an address the way librist does. It is found after the last slash, not where a URL has
  /// it. Its host ends at the closing bracket or else at the first colon, and an empty host to
  /// listen on means all addresses. Returns false where librist would make something else of it.
  inline bool parseRistAddress(const std::string & address, RistAddress & result) {
    std::string rest = address.substr(address.rfind('/') + 1);
    result.listen = rest.size() && rest[0] == '@';
    if (result.listen) { rest.erase(0, 1); }
    const bool brackets = rest.size() && rest[0] == '[';
    const size_t end = rest.find(brackets ? ']' : ':');
    if (end == std::string::npos) { return false; }
    result.host = rest.substr(brackets, end - brackets);
    if (result.host.empty()) {
      if (!result.listen) { return false; }
      result.host = brackets ? "::" : "0.0.0.0";
    }
    rest.erase(0, end + brackets);
    if (rest.size() < 2 || rest.size() > 6 || rest[0] != ':' || rest.find_first_not_of("0123456789", 1) != std::string::npos) {
      return false;
    }
    result.port = atoi(rest.c_str() + 1);
    return result.port > 0 && result.port <= 65535;
  }

  /// Replaces the host in an address that librist parsed from its URL with a numeric address that
  /// this source may connect to. librist resolves names by itself but never a numeric address, so
  /// it connects to the address that was checked here.
  /// An address to listen on is left as it is. Returns false if no address is allowed.
  inline bool pinRistAddress(std::string & address) {
    RistAddress parsed;
    if (!parseRistAddress(address, parsed)) { return false; }
    if (parsed.listen) { return true; }

    HTTP::URL link;
    link.protocol = "rist";
    link.host = parsed.host;
    link.setPort(parsed.port);
    std::string pinned;
    for (const Socket::Address & addr : Socket::getAddrs(parsed.host, parsed.port, AF_UNSPEC, false)) {
      const sockaddr *raw = addr;
      if (!HTTP::sourceMayConnect(link, raw)) { continue; }
      char text[INET6_ADDRSTRLEN];
      // librist's simple profile cannot use a numeric IPv6 address, so IPv4 goes first.
      if (raw->sa_family == AF_INET) {
        if (!inet_ntop(AF_INET, &((const sockaddr_in *)raw)->sin_addr, text, sizeof(text))) { continue; }
        address = std::string(text) + ":" + std::to_string(parsed.port);
        return true;
      }
      if (pinned.empty() && raw->sa_family == AF_INET6 &&
          inet_ntop(AF_INET6, &((const sockaddr_in6 *)raw)->sin6_addr, text, sizeof(text))) {
        pinned = std::string("[") + text + "]:" + std::to_string(parsed.port);
      }
    }
    if (pinned.empty()) { return false; }
    address = pinned;
    return true;
  }

  /// Returns false if an address to listen on names a port that another program holds. The port
  /// comes from the source, and librist shares it with any program that allows that, which would
  /// take the datagrams of that program. The simple profile also listens on the next port. Other
  /// addresses, which librist only connects to, need no port.
  /// This is no guarantee: librist opens the port after this check, and shares it with programs
  /// that open it later. The address becomes the host and port that were checked.
  inline bool ristPortsAreFree(std::string & address, bool simpleProfile) {
    RistAddress parsed;
    if (!parseRistAddress(address, parsed)) { return false; }
    if (!parsed.listen) { return true; }
    const int last = parsed.port + (simpleProfile ? 1 : 0);
    if (last > 65535) { return false; }
    for (int i = parsed.port; i <= last; ++i) {
      Socket::UDPConnection probe;
      probe.setPortExclusive(true);
      if (!probe.bind(i, parsed.host)) { return false; }
    }
    const bool brackets = parsed.host.find(':') != std::string::npos;
    address = (brackets ? "@[" + parsed.host + "]:" : "@" + parsed.host + ":") + std::to_string(parsed.port);
    return true;
  }
} // namespace Mist
