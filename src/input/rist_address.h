#pragma once
#include <mist/downloader.h>
#include <mist/socket.h>

#include <arpa/inet.h>
#include <cstdlib>
#include <string>

namespace Mist {
  /// Replaces the host in an address that librist parsed from its URL with a numeric address that
  /// this source may connect to. librist resolves names by itself but never a numeric address, so
  /// it connects to the address that was checked here.
  /// The host is found the way librist finds it: after the last slash, not where a URL has it.
  /// An address to listen on ("@") is left as it is. Returns false if no address is allowed.
  inline bool pinRistAddress(std::string & address) {
    std::string host = address.substr(address.rfind('/') + 1);
    if (host.size() && host[0] == '@') { return true; }
    std::string port;
    if (host.size() && host[0] == '[') {
      const size_t end = host.find(']');
      if (end == std::string::npos || host.compare(end + 1, 1, ":")) { return false; }
      port = host.substr(end + 2);
      host = host.substr(1, end - 1);
    } else {
      const size_t colon = host.find(':');
      if (colon == std::string::npos) { return false; }
      port = host.substr(colon + 1);
      host.erase(colon);
    }
    if (host.empty() || port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) {
      return false;
    }
    const int portNumber = atoi(port.c_str());
    if (portNumber < 1 || portNumber > 65535) { return false; }

    HTTP::URL link;
    link.protocol = "rist";
    link.host = host;
    link.setPort(portNumber);
    std::string pinned;
    for (const Socket::Address & addr : Socket::getAddrs(host, portNumber, AF_UNSPEC, false)) {
      const sockaddr *raw = addr;
      if (!HTTP::sourceMayConnect(link, raw)) { continue; }
      char text[INET6_ADDRSTRLEN];
      // librist's simple profile cannot use a numeric IPv6 address, so IPv4 goes first.
      if (raw->sa_family == AF_INET) {
        if (!inet_ntop(AF_INET, &((const sockaddr_in *)raw)->sin_addr, text, sizeof(text))) { continue; }
        address = std::string(text) + ":" + std::to_string(portNumber);
        return true;
      }
      if (pinned.empty() && raw->sa_family == AF_INET6 &&
          inet_ntop(AF_INET6, &((const sockaddr_in6 *)raw)->sin6_addr, text, sizeof(text))) {
        pinned = std::string("[") + text + "]:" + std::to_string(portNumber);
      }
    }
    if (pinned.empty()) { return false; }
    address = pinned;
    return true;
  }
} // namespace Mist
