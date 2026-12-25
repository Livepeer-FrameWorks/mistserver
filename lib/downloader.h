#pragma once
#include "ev.h"
#include "http_parser.h"
#include "json.h"
#include "socket.h"
#include "url.h"
#include "util.h"

#include <functional>

namespace HTTP{
  /// Restricts every fetch of this process to what may follow from its source: the source's own
  /// host and port, and anything public. Set by inputs, whose sources may be given by customers.
  /// A source with another protocol than HTTP, RTSP, DTSC, SRT or RIST lifts the restriction.
  /// With publicNames, the source's host name may not resolve to a non-public address either,
  /// unless it is a DTSC source with a token that starts with relayTokenPrefix (if not empty).
  ///
  /// deniedRanges (source_denied_cidrs) has comma separated addresses and CIDR ranges that no fetch
  /// of this process may connect to, whatever the protocol of the source, also as the IPv4 address
  /// embedded in an IPv6 one. If an entry cannot be read, no address may be connected to. The
  /// server that such a DTSC source with a relay token names is excepted from both.
  void restrictToSource(const std::string & source, bool publicNames, const std::string & relayTokenPrefix = "",
                        const std::string & deniedRanges = "");
  /// Whether an input may open the URI: a network source may not lead to local files, the
  /// controlling terminal's input or this server's own storage credentials.
  bool sourceMayOpen(const HTTP::URL & uri);
  /// Whether an input may connect to the address for the URL.
  bool sourceMayConnect(const HTTP::URL & link, const sockaddr *addr);

  /// Restricts the pushes of this process to the destinations that their stream's configuration
  /// allows; rules is what Util::getStreamConfig returned for it. With public_push_targets, a
  /// push connects only to public addresses. push_allowed_cidrs (comma separated) excepts ranges
  /// of other addresses, push_allow_private all private ranges (10/8, 172.16/12, 192.168/16 and
  /// fc00::/7), and push_denied_cidrs refuses ranges. Unspecified, multicast and cloud metadata
  /// addresses, and the addresses of this host's own interfaces, are never allowed. Rules that
  /// are not a stream's configuration (its page is missing) only allow public addresses.
  void restrictPushTargets(const JSON::Value & rules);
  /// Whether those rules limit the destinations of this process at all.
  bool pushTargetsRestricted();
  /// Whether a push of this process may connect or send to the address.
  bool pushMayConnect(const sockaddr *addr);

  class Downloader{
  public:
    Downloader();
    ~Downloader();
    std::string &data();
    const std::string &const_data() const;
    void prepareRequest(const HTTP::URL & link, const std::string & method, Socket::Connection & conn);
    bool get(const std::string &link, Util::DataCallback &cb = Util::defaultDataCallback);
    bool get(const HTTP::URL & link, const std::string & method = "GET", uint8_t maxRecursiveDepth = 6,
             Util::DataCallback & cb = Util::defaultDataCallback);
    bool get(const HTTP::URL & link, std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData,
             const std::string & method = "GET", uint8_t maxRecursiveDepth = 6);
    bool head(const HTTP::URL &link, uint8_t maxRecursiveDepth = 6);
    bool getRange(const HTTP::URL &link, size_t byteStart, size_t byteEnd,
                  Util::DataCallback &cb = Util::defaultDataCallback);
    bool getRangeNonBlocking(const HTTP::URL & link, size_t byteStart, size_t byteEnd);
    bool post(const HTTP::URL &link, const void *payload, const size_t payloadLen, bool sync = true,
              uint8_t maxRecursiveDepth = 6);
    bool post(const HTTP::URL &link, const std::string &payload, bool sync = true,
              uint8_t maxRecursiveDepth = 6);

    bool startPut(const HTTP::URL & link, Socket::Connection & conn, uint8_t maxRecursiveDepth = 6);

    bool getNonBlocking(const HTTP::URL &link, uint8_t maxRecursiveDepth = 6, const std::string & method = "GET");
    bool continueNonBlocking(std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData);

    void getEventLooped(Event::Loop & E, const HTTP::URL & link, uint8_t maxRecursiveDepth,
                        std::function<void()> success, std::function<void()> failure,
                        std::function<size_t()> resumePos = 0, std::function<void(const char *, size_t)> onData = 0);
    bool isEventLooping() { return evLoop; }

    std::string getHeader(const std::string &headerName);
    const std::string & getCookie() const;
    std::string &getStatusText();
    uint32_t getStatusCode();
    bool isOk();           ///< True if the request was successful.
    bool shouldContinue(); ///< True if the request should be followed-up with another. E.g.
                           ///< redirect or authenticate.
    bool canContinue(const HTTP::URL &link); ///< True if the request is able to continue, false if
                                             ///< there is a state error or some such.
    std::function<bool()> progressCallback; ///< Called every time the socket stalls, up to 4X per second.
    void setHeader(const std::string &name, const std::string &val);
    void clearHeaders();
    bool canRequest(const HTTP::URL &link);
    bool completed() const{return isComplete;}
    /// True while a nonblocking request lost its connection, or timed out, before it completed:
    /// the next continueNonBlocking call retries it, or reports it as failed.
    bool retryPending() const { return !isComplete && !getSocket() && nbLoop >= 1; }
    Parser &getHTTP();
    Socket::Connection &getSocket();
    const Socket::Connection &getSocket() const;
    void clean();
    void setSocket(Socket::Connection * socketPtr);
    /// True if the most recent post() finished writing its request body locally
    /// and was awaiting/reading the response when it returned. This does not prove
    /// the server received or accepted the upload — only that Mist sent it — but
    /// it lets callers distinguish a send/connect failure (safe to retry
    /// elsewhere) from a response-phase timeout, where a re-send should go to the
    /// same endpoint so an idempotent server can join the in-flight work.
    bool requestWasSent() const { return reqSent; }
    /// Util::bootMS() at which the most recent post() finished writing its request body, or 0 if
    /// it did not. A server that times its work from the whole request starts its clock about then.
    uint64_t bodySentAt() const { return bodySentMs; }
    uint32_t retryCount, dataTimeout;
    /// True while the requested resource may legitimately not exist (an optional sidecar such as a
    /// .dtsh header): failing to retrieve it is then logged as a detail, not as a failure.
    bool optionalResource;
    /// Whether requests follow the rules set by restrictToSource. Only a destination that is
    /// configured for the server itself, such as a trigger handler, turns this off.
    bool followSourceRules;
    /// When set, requests connect only to addresses it accepts, in addition to the source rules.
    std::function<bool(const sockaddr *)> destinationCheck;
    bool isProxied() const;
    const HTTP::URL &lastURL();

  private:
    bool isComplete;
    bool reqSent; ///< True once post() has fully sent its request body; see requestWasSent().
    uint64_t bodySentMs; ///< See bodySentAt().
    std::map<std::string, std::string> extraHeaders; ///< Holds extra headers to sent with request
    std::string connectedHost;                       ///< Currently connected host name
    uint32_t connectedPort;                          ///< Currently connected port number
    Parser H;                                        ///< HTTP parser for downloader
    Socket::Connection S;                            ///< TCP socket for downloader
    Socket::Connection * sPtr;                       ///< TCP socket override, when wanting to use an external socket
    bool ssl;                                        ///< True if ssl is currently in use.
    std::string authStr;      ///< Most recently seen WWW-Authenticate request
    std::string proxyAuthStr; ///< Most recently seen Proxy-Authenticate request
    bool proxied;             ///< True if proxy server is configured.
    HTTP::URL proxyUrl;       ///< Set to the URL of the configured proxy.
    size_t nbLoop;
    bool nbBlocking;
    HTTP::URL nbLink;
    uint8_t nbMaxRecursiveDepth;
    uint64_t nbReqTime;
    uint64_t nbLastOff;
    size_t nbDelivered; ///< Body bytes of the current nonblocking request passed to the caller
    size_t nbSkip; ///< Body bytes a retry without range request receives again and does not pass on

    // For event-looped downloading
    void continueEventLooped();
    Event::Loop *evLoop;
    int evSockNo;
    size_t evTimerNo;
    std::function<void()> evSuccess;
    std::function<void()> evFailure;
    std::function<size_t()> evResumePos;
    std::function<void(const char *, size_t)> evOnData;
    void resetEventVars();
  };

}// namespace HTTP
