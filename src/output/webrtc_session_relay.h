#pragma once

#include <mist/socket.h>

#include <deque>
#include <netinet/in.h>
#include <stdint.h>
#include <sys/socket.h>

namespace Mist {
  /// The group on which the shared WebRTC port relays to the session processes of this host.
  static const char *const webrtcSessionRelayGroup = "224.0.0.224";
  /// The relay never leaves the host, so both ends use the loopback interface. The interface the routing table
  /// picks for 224.0.0.0/4 can be one that cannot carry multicast at all (a VPN tunnel that holds the default
  /// route answers every send with EPIPE), and on an ordinary uplink the datagrams would reach the LAN.
  static const char *const webrtcSessionRelayInterface = "127.0.0.1";

  /// Binds a session process's socket to the relay group on <port>, joined on the loopback interface.
  /// Returns the bound port, or 0 on failure.
  inline uint16_t bindWebRTCSessionSocket(Socket::UDPConnection & socket, uint16_t port) {
    return socket.bind(port, webrtcSessionRelayGroup, webrtcSessionRelayInterface);
  }

  /// Opens the socket through which the shared WebRTC port relays STUN usernames and DELETE commands to the session
  /// processes, which listen on 224.0.0.224:<port> (see bindWebRTCSessionSocket). It sends through the loopback
  /// interface and is connected to that group so the kernel drops every inbound datagram; left unconnected, the
  /// first send would bind it to 0.0.0.0:<ephemeral>, where it would collect datagrams that nothing ever reads.
  /// Returns null when the group address does not resolve or cannot be reached through loopback.
  inline Socket::UDPConnection *openWebRTCSessionRelay(uint16_t port) {
    std::deque<Socket::Address> mcAddrs = Socket::getAddrs(webrtcSessionRelayGroup, port, AF_INET);
    if (!mcAddrs.size()) { return 0; }
    sockaddr_in anyLocal = {};
    anyLocal.sin_family = AF_INET;
    anyLocal.sin_addr.s_addr = htonl(INADDR_ANY);
    Socket::Address local(&anyLocal, sizeof(anyLocal));
    Socket::UDPConnection *relay = new Socket::UDPConnection(*mcAddrs.begin(), local);
    struct in_addr loopback;
    loopback.s_addr = htonl(INADDR_LOOPBACK);
    if (setsockopt(relay->getSock(), IPPROTO_IP, IP_MULTICAST_IF, &loopback, sizeof(loopback)) || !relay->connect()) {
      delete relay;
      return 0;
    }
    return relay;
  }
} // namespace Mist
