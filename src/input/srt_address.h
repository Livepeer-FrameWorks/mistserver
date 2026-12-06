#pragma once
#include <mist/downloader.h>
#include <mist/socket.h>
#include <mist/url.h>

#include <arpa/inet.h>
#include <map>
#include <string>

namespace Mist {
  /// Gives the srt:// source that srt-live-transmit reads, with the host it connects to replaced
  /// by a numeric address that this source may connect to. srt-live-transmit resolves names and
  /// connects by itself, outside HTTP::sourceMayConnect, but connects to a numeric address as it
  /// is, so it connects to the address that was checked here. It connects to the host in caller
  /// mode, and in rendezvous mode, which srt-live-transmit uses for a host with an "adapter" or
  /// "bind" option. In listener mode, the default without a host, the host is the address it
  /// listens on: that source is given as it is. Returns false if no address is allowed, or if the
  /// mode is not one srt-live-transmit reads or is given more than once.
  inline bool pinSrtSource(const std::string & source, std::string & pinned) {
    const HTTP::URL url(source);
    if (url.protocol != "srt") { return false; }
    std::map<std::string, size_t> counts;
    std::map<std::string, std::string> params;
    size_t start = 0;
    while (start <= url.args.size() && url.args.size()) {
      size_t end = url.args.find('&', start);
      if (end == std::string::npos) { end = url.args.size(); }
      const std::string pair = url.args.substr(start, end - start);
      const size_t eq = pair.find('=');
      const std::string key = pair.substr(0, eq);
      ++counts[key];
      params[key] = eq == std::string::npos ? "" : pair.substr(eq + 1);
      start = end + 1;
    }
    for (const char *key : {"mode", "adapter", "bind"}) {
      if (counts[key] > 1) { return false; }
    }
    const std::string mode = params.count("mode") ? params["mode"] : "default";
    bool listener = false;
    if (mode == "server" || mode == "listener") {
      listener = true;
    } else if (mode == "default") {
      listener = url.host.empty();
    } else if (mode != "client" && mode != "caller" && mode != "rendezvous") {
      return false;
    }
    if (listener) {
      pinned = source;
      return true;
    }
    if (url.host.empty()) { return false; }

    const uint16_t port = url.getPort();
    for (const Socket::Address & addr : Socket::getAddrs(url.host, port, AF_UNSPEC, false)) {
      const sockaddr *raw = addr;
      if (!HTTP::sourceMayConnect(url, raw)) { continue; }
      char text[INET6_ADDRSTRLEN];
      std::string host;
      if (raw->sa_family == AF_INET && inet_ntop(AF_INET, &((const sockaddr_in *)raw)->sin_addr, text, sizeof(text))) {
        host = text;
      } else if (raw->sa_family == AF_INET6 && inet_ntop(AF_INET6, &((const sockaddr_in6 *)raw)->sin6_addr, text, sizeof(text))) {
        host = std::string("[") + text + "]";
      } else {
        continue;
      }
      pinned = "srt://" + host + ":" + std::to_string(port);
      if (url.path.size()) { pinned += "/" + url.getEncodedPath(); }
      if (url.args.size()) { pinned += "?" + url.args; }
      return true;
    }
    return false;
  }
} // namespace Mist
