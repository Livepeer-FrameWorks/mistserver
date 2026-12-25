#include "downloader.h"

#include "defines.h"
#include "encode.h"
#include "ev.h"
#include "timing.h"

#include <algorithm>
#include <cctype>

static const std::string emptyString;

// A retrieval that failed: a failure, unless the resource may legitimately not exist.
#define RETRIEVE_FAIL_MSG(...) \
  do {                         \
    if (optionalResource) {    \
      MEDIUM_MSG(__VA_ARGS__); \
    } else {                   \
      FAIL_MSG(__VA_ARGS__);   \
    }                          \
  } while (0)

namespace HTTP{

  /// A range of addresses: the 16 bytes of an address, IPv4 as IPv4-mapped IPv6, and its prefix length.
  struct AddressRange {
      uint8_t bytes[16];
      uint8_t bits;
  };

  static bool addressBytes(const sockaddr *addr, uint8_t out[16]) {
    if (addr->sa_family == AF_INET) {
      memset(out, 0, 10);
      out[10] = out[11] = 0xff;
      memcpy(out + 12, &((const sockaddr_in *)addr)->sin_addr, 4);
      return true;
    }
    if (addr->sa_family != AF_INET6) { return false; }
    memcpy(out, &((const sockaddr_in6 *)addr)->sin6_addr, 16);
    return true;
  }

  static bool inRange(const AddressRange & r, const uint8_t a[16]) {
    const size_t whole = r.bits / 8;
    if (memcmp(r.bytes, a, whole)) { return false; }
    if (!(r.bits % 8)) { return true; }
    const uint8_t mask = 0xff << (8 - r.bits % 8);
    return (r.bytes[whole] & mask) == (a[whole] & mask);
  }

  static bool inRanges(const std::deque<AddressRange> & ranges, const uint8_t a[16]) {
    for (const AddressRange & r : ranges) {
      if (inRange(r, a)) { return true; }
    }
    return false;
  }

  /// Reads comma separated addresses and CIDR ranges, numeric only. Returns false if one is invalid.
  static bool parseRanges(const std::string & list, std::deque<AddressRange> & out) {
    bool valid = true;
    size_t start = 0;
    while (start < list.size()) {
      size_t end = list.find(',', start);
      if (end == std::string::npos) { end = list.size(); }
      std::string item = list.substr(start, end - start);
      start = end + 1;
      const size_t first = item.find_first_not_of(" \t");
      if (first == std::string::npos) { continue; }
      item = item.substr(first, item.find_last_not_of(" \t") - first + 1);
      int bits = -1;
      const size_t slash = item.find('/');
      if (slash != std::string::npos) {
        const std::string prefix = item.substr(slash + 1);
        item.erase(slash);
        if (prefix.empty() || prefix.size() > 3 || prefix.find_first_not_of("0123456789") != std::string::npos) {
          valid = false;
          continue;
        }
        bits = atoi(prefix.c_str());
      }
      AddressRange r;
      memset(r.bytes, 0, 16);
      if (inet_pton(AF_INET6, item.c_str(), r.bytes) == 1) {
        if (bits < 0) { bits = 128; }
        if (bits > 128) {
          valid = false;
          continue;
        }
      } else if (inet_pton(AF_INET, item.c_str(), r.bytes + 12) == 1) {
        r.bytes[10] = r.bytes[11] = 0xff;
        if (bits < 0) { bits = 32; }
        if (bits > 32) {
          valid = false;
          continue;
        }
        bits += 96;
      } else {
        valid = false;
        continue;
      }
      r.bits = bits;
      out.push_back(r);
    }
    return valid;
  }

  /// The IPv4 address that a NAT64, 6to4 or IPv4-compatible address reaches, in network byte order.
  static bool translatedIPv4(const uint8_t a[16], uint32_t & v4) {
    static const uint8_t zero[12] = {0};
    static const uint8_t nat64[12] = {0x00, 0x64, 0xff, 0x9b};
    if (!memcmp(a, nat64, 12) || (!memcmp(a, zero, 12) && (a[12] || a[13] || a[14]))) {
      memcpy(&v4, a + 12, 4);
      return true;
    }
    if (a[0] == 0x20 && a[1] == 0x02) {
      memcpy(&v4, a + 2, 4);
      return true;
    }
    return false;
  }

  /// The source every fetch of this process has to follow from, see restrictToSource.
  static bool sourceRestricted = false;
  static bool sourcePublicNames = false;
  static HTTP::URL restrictedSource;
  static bool sourceIsRelay = false;
  static bool sourceRefusesAll = false; ///< Whether the denied ranges could not be read.
  static std::deque<AddressRange> sourceDenied;

  void restrictToSource(const std::string & source, bool publicNames, const std::string & relayTokenPrefix,
                        const std::string & deniedRanges) {
    HTTP::URL url(source);
    // "http-hls", "https-ts", "s3+https-hls" and such are HTTP sources with a forced container.
    const size_t dash = url.protocol.find('-');
    const std::string container = dash == std::string::npos ? "" : url.protocol.substr(dash + 1);
    const bool forced = container == "hls" || container == "ts";
    if (forced) { url = HTTP::URL(url.protocol.substr(0, dash) + source.substr(source.find("://"))); }
    const std::string & p = url.protocol;
    sourceRestricted = source.find("://") != std::string::npos && (dash == std::string::npos || forced) &&
      (p == "http" || p == "https" || p == "s3+http" || p == "s3+https" || p == "rtsp" || p == "rtsps" || p == "dtsc" ||
       p == "dtscs" || p == "srt" || p == "rist");
    // The token is matched as written, so no decoding can turn another source into a relay.
    const bool relay = p == "dtsc" && relayTokenPrefix.size() &&
      (source.find("?token=" + relayTokenPrefix) != std::string::npos ||
       source.find("&token=" + relayTokenPrefix) != std::string::npos);
    sourcePublicNames = publicNames && !relay;
    sourceIsRelay = relay;
    restrictedSource = url;
    sourceDenied.clear();
    // A range that cannot be read could be one that was meant to be refused.
    sourceRefusesAll = !parseRanges(deniedRanges, sourceDenied);
    if (sourceRefusesAll) { FAIL_MSG("Refusing every source address: invalid denied ranges %s", deniedRanges.c_str()); }
  }

  /// Whether the rules set by restrictToSource limit the addresses of this process at all.
  static bool sourceHasRules() {
    return sourceRestricted || sourceRefusesAll || sourceDenied.size();
  }

  /// Whether the denied ranges refuse the address, or the IPv4 address that it embeds. A relay
  /// between servers may reach the server that the source itself names, whatever its address is.
  static bool sourceDenies(const HTTP::URL & link, const sockaddr *addr) {
    if (!sourceRefusesAll && sourceDenied.empty()) { return false; }
    if (sourceIsRelay && link.host == restrictedSource.host && link.getPort() == restrictedSource.getPort()) {
      return false;
    }
    uint8_t a[16];
    if (sourceRefusesAll || !addressBytes(addr, a) || inRanges(sourceDenied, a)) { return true; }
    uint8_t embedded[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    uint32_t v4;
    if (!translatedIPv4(a, v4)) { return false; }
    memcpy(embedded + 12, &v4, 4);
    return inRanges(sourceDenied, embedded);
  }

  bool sourceMayOpen(const HTTP::URL & uri) {
    if (!sourceRestricted || uri.protocol == "http" || uri.protocol == "https") { return true; }
    return restrictedSource.protocol.compare(0, 3, "s3+") == 0 && uri.protocol.compare(0, 3, "s3+") == 0 &&
      uri.host == restrictedSource.host;
  }

  /// Whether the host is the literal form of exactly this address. Comparing with the address that
  /// is connected to keeps spellings that parsers read differently (such as octal) from counting.
  static bool isLiteralFor(const std::string & host, const sockaddr *addr) {
    struct in_addr v4;
    struct in6_addr v6;
    if (inet_pton(AF_INET, host.c_str(), &v4) == 1) {
      if (addr->sa_family == AF_INET) { return ((const sockaddr_in *)addr)->sin_addr.s_addr == v4.s_addr; }
      if (addr->sa_family != AF_INET6) { return false; }
      const struct in6_addr & a = ((const sockaddr_in6 *)addr)->sin6_addr;
      return IN6_IS_ADDR_V4MAPPED(&a) && !memcmp(a.s6_addr + 12, &v4, 4);
    }
    return inet_pton(AF_INET6, host.c_str(), &v6) == 1 && addr->sa_family == AF_INET6 &&
      !memcmp(&((const sockaddr_in6 *)addr)->sin6_addr, &v6, sizeof(v6));
  }

  bool sourceMayConnect(const HTTP::URL & link, const sockaddr *addr) {
    if (sourceDenies(link, addr)) { return false; }
    if (!sourceRestricted) { return true; }
    // Such a source may come from a customer, and this host's own addresses reach its services.
    // Loopback is left to the rules below, which keep it to a source that names it literally.
    if (sourcePublicNames && Socket::isOwnAddress(addr) && !Socket::isHostOrLinkAddress(addr)) { return false; }
    if (Socket::isPublicAddress(addr)) { return true; }
    if (link.host != restrictedSource.host || link.getPort() != restrictedSource.getPort()) { return false; }
    // A literal address or localhost was chosen as the source itself. A name was too, but where it
    // points is decided by whoever runs its DNS, so it never reaches this host.
    if (link.host == "localhost" || isLiteralFor(link.host, addr)) { return true; }
    return !sourcePublicNames && !Socket::isHostOrLinkAddress(addr);
  }

  /// The destinations pushes of this process may reach, see restrictPushTargets.
  static bool pushRestricted = false;
  static bool pushRefusesAll = false;
  static bool pushAllowPrivate = false;
  static std::deque<AddressRange> pushAllowed, pushDenied;

  void restrictPushTargets(const JSON::Value & rules) {
    pushAllowed.clear();
    pushDenied.clear();
    pushRefusesAll = false;
    pushAllowPrivate = false;
    const bool configured = rules.isObject() && rules.isMember("source");
    pushRestricted = !configured || (rules.isMember("public_push_targets") && rules["public_push_targets"].asBool());
    if (!pushRestricted || !configured) { return; }
    pushAllowPrivate = rules.isMember("push_allow_private") && rules["push_allow_private"].asBool();
    if (rules.isMember("push_allowed_cidrs") && !parseRanges(rules["push_allowed_cidrs"].asString(), pushAllowed)) {
      WARN_MSG("Ignoring invalid entries of push_allowed_cidrs: %s", rules["push_allowed_cidrs"].asString().c_str());
    }
    // A range that cannot be read could be one that was meant to be refused.
    if (rules.isMember("push_denied_cidrs") && !parseRanges(rules["push_denied_cidrs"].asString(), pushDenied)) {
      FAIL_MSG("Refusing every push destination: invalid push_denied_cidrs %s", rules["push_denied_cidrs"].asString().c_str());
      pushRefusesAll = true;
    }
  }

  static bool pushAddressAllowed(const sockaddr *addr) {
    uint8_t a[16];
    if (!addressBytes(addr, a)) { return false; }
    static const uint8_t mappedPrefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    const bool v4 = !memcmp(a, mappedPrefix, 12);
    static const uint8_t zero[16] = {0};
    if (v4 ? !memcmp(a + 12, zero, 4) || (a[12] & 0xf0) == 0xe0 : !memcmp(a, zero, 16) || a[0] == 0xff) {
      return false; // Unspecified or multicast.
    }
    static const AddressRange metadata[] = {
      {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 169, 254, 169, 254}, 128},
      {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 169, 254, 170, 2}, 128},
      {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 100, 100, 100, 200}, 128},
      {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 168, 63, 129, 16}, 128},
      {{0xfd, 0x00, 0x0e, 0xc2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x54}, 128},
      {{0xfd, 0x20, 0, 0xce, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x54}, 128},
    };
    for (const AddressRange & r : metadata) {
      if (inRange(r, a)) { return false; }
    }
    if (inRanges(pushDenied, a)) { return false; }
    if (Socket::isOwnAddress(addr)) { return false; }
    const bool allowed = inRanges(pushAllowed, a);
    // A translated address reaches the IPv4 address it embeds, so that address decides, unless
    // the translated form itself is allowed.
    uint32_t embedded;
    if (!v4 && !allowed && translatedIPv4(a, embedded)) {
      struct sockaddr_in inner;
      memset(&inner, 0, sizeof(inner));
      inner.sin_family = AF_INET;
      inner.sin_addr.s_addr = embedded;
      return pushAddressAllowed((const sockaddr *)&inner);
    }
    if (allowed) { return true; }
    if (pushAllowPrivate) {
      static const AddressRange privateRanges[] = {
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 10}, 104},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 172, 16}, 108},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 192, 168}, 112},
        {{0xfc}, 7},
      };
      for (const AddressRange & r : privateRanges) {
        if (inRange(r, a)) { return true; }
      }
    }
    return Socket::isPublicAddress(addr);
  }

  bool pushTargetsRestricted() {
    return pushRestricted;
  }

  bool pushMayConnect(const sockaddr *addr) {
    if (!pushRestricted) { return true; }
    if (pushRefusesAll) { return false; }
    return pushAddressAllowed(addr);
  }

  Downloader::Downloader(){
    evLoop = 0;
    nbBlocking = false;
    isComplete = false;
    nbLoop = 0;
    nbDelivered = 0;
    nbSkip = 0;
    resetEventVars();
    connectedPort = 0;
    dataTimeout = 5;
    retryCount = 5;
    optionalResource = false;
    followSourceRules = true;
    reqSent = false;
    bodySentMs = 0;
    ssl = false;
    proxied = false;
    sPtr = 0;
    char *p = getenv("http_proxy");
    if (p){
      proxyUrl = HTTP::URL(p);
      proxied = true;
      MEDIUM_MSG("Proxying through %s", HTTP::logTarget(proxyUrl.getUrl()).c_str());
    }
  }

  bool Downloader::isProxied() const{return proxied;}

  /// Returns a reference to the internal HTTP::Parser body element
  std::string &Downloader::data(){return H.body;}

  /// Returns a const reference to the internal HTTP::Parser body element
  const std::string &Downloader::const_data() const{return H.body;}

  /// Returns the status text of the HTTP Request.
  std::string &Downloader::getStatusText(){return H.method;}

  /// Returns the status code of the HTTP Request.
  uint32_t Downloader::getStatusCode(){return atoi(H.url.c_str());}

  /// Returns true if the HTTP Request is OK
  bool Downloader::isOk() {
    uint32_t code = getStatusCode();
    return code >= 200 && code <= 299;
  }

  /// Returns the given header from the response, or empty string if it does not exist.
  std::string Downloader::getHeader(const std::string &headerName){
    return H.GetHeader(headerName);
  }

  /// Simply turns link into a HTTP::URL and calls get(const HTTP::URL&)
  bool Downloader::get(const std::string &link, Util::DataCallback &cb){
    HTTP::URL uri(link);
    return get(uri, "GET", 6, cb);
  }

  /// Sets an extra (or overridden) header to be sent with outgoing requests.
  void Downloader::setHeader(const std::string &name, const std::string &val){
    extraHeaders[name] = val;
  }

  /// Clears all extra/override headers for outgoing requests.
  void Downloader::clearHeaders(){extraHeaders.clear();}

  /// Returns a reference to the internal HTTP class instance.
  Parser &Downloader::getHTTP(){return H;}

  /// Returns a reference to the internal Socket::Connection class instance, or the override, if in use.
  Socket::Connection &Downloader::getSocket(){
    if (sPtr){return *sPtr;}
    return S;
  }

  const Socket::Connection &Downloader::getSocket() const{
    if (sPtr){return *sPtr;}
    return S;
  }

  void Downloader::clean(){
    resetEventVars();
    nbBlocking = false;
    H.headerOnly = false;
    H.Clean();
    S.close();
    S.Received().clear();
    extraHeaders.clear();
  }

  ///Sets an override to use the given socket
  void Downloader::setSocket(Socket::Connection * socketPtr){
    sPtr = socketPtr;
  }

  Downloader::~Downloader() {
    resetEventVars();
    S.close();
  }

  /// Prepares a request for the given URL, does not send anything
  void Downloader::prepareRequest(const HTTP::URL & link, const std::string & method, Socket::Connection & conn) {
    if (!canRequest(link)) {
      // The callers send what H holds to an open connection.
      H.Clean();
      conn.close();
      return;
    }
    bool needSSL = (link.protocol == "https" || link.protocol == "wss");
    H.Clean();
    // A kept-alive connection the peer has since closed reads as end-of-stream;
    // reconnect instead of sending the request into it.
    if (conn && conn.getSocket() >= 0) {
      char probe;
      if (recv(conn.getSocket(), &probe, 1, MSG_PEEK | MSG_DONTWAIT) == 0) { conn.close(); }
    }
    std::function<bool(const sockaddr *)> mayConnect;
    if (followSourceRules && sourceHasRules()) {
      mayConnect = [link](const sockaddr *addr) { return sourceMayConnect(link, addr); };
    }
    if (destinationCheck) {
      std::function<bool(const sockaddr *)> source = mayConnect, destination = destinationCheck;
      mayConnect = [source, destination](const sockaddr *addr) { return (!source || source(addr)) && destination(addr); };
    }
    // Reconnect if needed
    if (!proxied || needSSL){
      if (!conn || link.host != connectedHost || link.getPort() != connectedPort || needSSL != ssl) {
        conn.close();
        conn.Received().clear();
        connectedHost = link.host;
        connectedPort = link.getPort();
#ifdef SSL
        conn.open(connectedHost, connectedPort, !nbBlocking, needSSL, "", false, "", mayConnect);
#else
        conn.open(connectedHost, connectedPort, !nbBlocking, false, "", false, "", mayConnect);
#endif
      }
    }else{
      // The proxy connects on our behalf, so every address the host has must be allowed.
      if (mayConnect) {
        const std::deque<Socket::Address> addrs = Socket::getAddrs(link.host, link.getPort());
        bool allowed = addrs.size();
        for (const Socket::Address & addr : addrs) { allowed = allowed && mayConnect(addr); }
        if (!allowed) {
          FAIL_MSG("Not fetching from %s: address not allowed for this source", link.host.c_str());
          conn.close();
          return;
        }
      }
      if (!conn || proxyUrl.host != connectedHost || proxyUrl.getPort() != connectedPort || needSSL != ssl) {
        conn.close();
        conn.Received().clear();
        connectedHost = proxyUrl.host;
        connectedPort = proxyUrl.getPort();
        conn.open(connectedHost, connectedPort, !nbBlocking);
      }
    }
    ssl = needSSL;
    if (!conn) {
      H.method = conn.getError();
      return; // socket is closed
    }
    // Both targets below are percent-encoded here, from the decoded HTTP::URL
    // path; BuildRequest must send them as-is, not encode them a second time.
    H.urlEncoded = true;
    if (proxied && !ssl){
      H.url = link.getProxyUrl();
      if (link.port.size()){
        H.SetHeader("Host", link.host + ":" + link.port);
      }else{
        H.SetHeader("Host", link.host);
      }
    }else{
      H.url = "/" + Encodings::URL::encode(link.path, "/:=@[]");
      if (link.args.size()){H.url += "?" + link.args;}
      if (link.port.size()){
        H.SetHeader("Host", link.host + ":" + link.port);
      }else{
        H.SetHeader("Host", link.host);
      }
    }

    // A digest login signs the target, so it has to be what is sent.
    H.url = encodeTargetBreaks(H.url);

    if (method.size()){H.method = method;}
    if (link.host.find("mistserver") != std::string::npos){
      H.SetHeader("User-Agent", "MistServer" PACKAGE_VERSION);
    }else{
      H.SetHeader("User-Agent", APPIDENT);
    }
    H.SetHeader("X-Version", PACKAGE_VERSION);
    H.SetHeader("Accept", "*/*");
    if (authStr.size() && (link.user.size() || link.pass.size())){
      H.auth(link.user, link.pass, authStr);
    }
    if (proxyAuthStr.size() && (proxyUrl.user.size() || proxyUrl.pass.size())){
      H.auth(proxyUrl.user, proxyUrl.pass, proxyAuthStr, "Proxy-Authorization");
    }
    if (extraHeaders.size()){
      for (std::map<std::string, std::string>::iterator it = extraHeaders.begin();
           it != extraHeaders.end(); ++it){
        H.SetHeader(it->first, it->second);
      }
    }
    nbLink = link;
  }

  /// Do a HEAD request to download the HTTP headers only, returns true on success
  bool Downloader::head(const HTTP::URL &link, uint8_t maxRecursiveDepth){
    if (!canRequest(link)){return false;}
    size_t loop = 0;
    while (++loop <= retryCount){// loop while we are unsuccessful
      MEDIUM_MSG("Retrieving %s (%zu/%" PRIu32 ")", HTTP::logTarget(link.getUrl()).c_str(), loop, retryCount);
      char attemptNo[11];
      snprintf(attemptNo, 11, "%zu", loop);
      setHeader("X-Attempt", attemptNo);
      prepareRequest(link, "HEAD", getSocket());
      H.sendRequest(getSocket());
      H.Clean();
      if (!getSocket()){
        RETRIEVE_FAIL_MSG("Could not retrieve %s: %s", HTTP::logTarget(link.getUrl()).c_str(), getSocket().getError().c_str());
        return false;
      }
      H.headerOnly = true;
      uint64_t reqTime = Util::bootMS();
      uint64_t lastOff = getSocket().dataDown();
      while (getSocket() && Util::bootMS() < reqTime + dataTimeout*1000){
        // No data? Wait for a second or so.
        if (!getSocket().spool()){
          if (progressCallback && !progressCallback()) {
            WARN_MSG("Download aborted by callback");
            clean();
            return false;
          }
          Util::sleep(25);
          continue;
        }
        // Data! Check if we can parse it...
        if (H.Read(getSocket())){
          H.headerOnly = false;

          // If the return status code is invalid, close the socket, wipe all buffers, and return false
          if(!getStatusCode()){
            clean();
            return false;
          }

          if (shouldContinue()){
            if (maxRecursiveDepth == 0){
              FAIL_MSG("Maximum recursion depth reached");
              return false;
            }
            if (!canContinue(link)){return false;}
            if (getStatusCode() >= 300 && getStatusCode() < 400){
              return head(link.link(getHeader("Location")), --maxRecursiveDepth);
            }else{
              return head(link, --maxRecursiveDepth);
            }
          }

          std::string connectionHeader = getHeader("Connection");
          std::transform(connectionHeader.begin(), connectionHeader.end(), connectionHeader.begin(),
                         [](unsigned char c) { return std::tolower(c); });
          if (H.protocol == "HTTP/1.0" || connectionHeader.find("close") != std::string::npos) { getSocket().close(); }

          H.headerOnly = false;
          return true; // Success!
        }
        // reset the data timeout
        if (reqTime+1000 < Util::bootMS()){
          if (progressCallback && !progressCallback()) {
            WARN_MSG("Download aborted by callback");
            clean();
            return false;
          }
          if (getSocket().dataDown() > lastOff + 25600){
            reqTime = Util::bootMS();
            lastOff = getSocket().dataDown();
          }
        }
      }

      if (getSocket()){
        RETRIEVE_FAIL_MSG("Timeout while retrieving %s (%zu/%" PRIu32 ")", HTTP::logTarget(link.getUrl()).c_str(), loop, retryCount);
      }else{
        if (loop > 1){
          INFO_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")", HTTP::logTarget(link.getUrl()).c_str(), loop, retryCount);
        }else{
          MEDIUM_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")", HTTP::logTarget(link.getUrl()).c_str(), loop, retryCount);
        }
      }
      clean();
      Util::sleep(100); // wait a bit before retrying
    }
    RETRIEVE_FAIL_MSG("Could not retrieve %s", HTTP::logTarget(link.getUrl()).c_str());
    return false;
  }

  bool Downloader::getRangeNonBlocking(const HTTP::URL & link, size_t byteStart, size_t byteEnd) {
    char tmp[32];
    if (byteEnd <= 0){// get range from byteStart til eof
      sprintf(tmp, "bytes=%zu-", byteStart);
    }else{
      sprintf(tmp, "bytes=%zu-%zu", byteStart, byteEnd - 1);
    }
    extraHeaders.erase("Range");
    setHeader("Range", tmp);
    if (!canRequest(link)){return false;}
    nbLink = link;
    nbMaxRecursiveDepth = 6;
    nbLoop = retryCount + 1; // max 5 attempts
    isComplete = false;
    nbDelivered = 0;
    nbSkip = 0;
    prepareRequest(nbLink, "", getSocket());
    H.sendRequest(getSocket());
    H.Clean();
    nbReqTime = Util::bootSecs();
    nbLastOff = getSocket().dataDown();
    return true;
  }

  bool Downloader::getRange(const HTTP::URL &link, size_t byteStart, size_t byteEnd, Util::DataCallback &cb){
    char tmp[32];
    if (byteEnd <= 0){// get range from byteStart til eof
      sprintf(tmp, "bytes=%zu-", byteStart);
    }else{
      sprintf(tmp, "bytes=%zu-%zu", byteStart, byteEnd - 1);
    }
    setHeader("Range", tmp);
    return get(link, "GET", 6, cb);
  }

  /// Downloads the given URL into 'H', returns true on success.
  /// Makes at most 5 attempts, and will wait no longer than 5 seconds without receiving data.
  bool Downloader::get(const HTTP::URL & link, const std::string & method, uint8_t maxRecursiveDepth, Util::DataCallback & cb) {
    if (&cb == &Util::defaultDataCallback) {
      return get(link, [&]() { return H.body.size(); }, [&](const char *ptr, size_t len) { H.body.append(ptr, len); }, method, maxRecursiveDepth);
    } else {
      return get(link, [&cb]() { return cb.getDataCallbackPos(); },
                 [&cb](const char *ptr, size_t len) { cb.dataCallback(ptr, len); }, method, maxRecursiveDepth);
    }
  }

  bool Downloader::get(const HTTP::URL & link, std::function<size_t()> resumePos,
                       std::function<void(const char *, size_t)> onData, const std::string & method, uint8_t maxRecursiveDepth) {
    if (!getNonBlocking(link, maxRecursiveDepth, method)) { return false; }

    bool wasBlocking = getSocket().isBlocking();
    nbBlocking = true;
    getSocket().setBlocking(true);
    while (!continueNonBlocking(resumePos, onData)) {}
    getSocket().setBlocking(wasBlocking);

    if (isComplete) { return true; }

    RETRIEVE_FAIL_MSG("Could not retrieve %s", HTTP::logTarget(link.getUrl()).c_str());
    return false;
  }

  /// Downloads the given URL into 'H', returns true on success.
  void Downloader::getEventLooped(Event::Loop & E, const HTTP::URL & link, uint8_t maxRecursiveDepth,
                                  std::function<void()> success, std::function<void()> failure,
                                  std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData) {
    if (!getNonBlocking(link, maxRecursiveDepth)) {
      failure();
      return;
    }
    evSuccess = success;
    evFailure = failure;
    if (resumePos && onData) {
      evResumePos = resumePos;
      evOnData = onData;
    } else {
      evResumePos = [this]() { return H.body.size(); };
      evOnData = [this](const char *ptr, size_t len) { H.body.append(ptr, len); };
    }
    evLoop = &E;
    evTimerNo = E.addInterval([this]() {
      continueEventLooped();
      return evLoop ? 250 : 0;
    }, 250);
    evSockNo = getSocket().getSocket();
    if (evSockNo != -1) {
      E.remove(evSockNo);
      E.addSocket(evSockNo, [this](void *) { continueEventLooped(); }, 0);
    }
  }

  void Downloader::continueEventLooped() {
    if (continueNonBlocking(evResumePos, evOnData)) {
      if (isComplete) {
        evSuccess();
      } else {
        evFailure();
      }
      resetEventVars();
      return;
    }
    int newSock = getSocket().getSocket();
    if (newSock != evSockNo) {
      if (evSockNo != -1) {
        evLoop->remove(evSockNo);
        evSockNo = -1;
      }
      evSockNo = newSock;
      if (evSockNo != -1) {
        evLoop->addSocket(evSockNo, [this](void *) { continueEventLooped(); }, 0);
      }
    }
  }

  void Downloader::resetEventVars() {
    if (evLoop) {
      if (evSockNo != -1) { evLoop->remove(evSockNo); }
      if (evTimerNo != -1) { evLoop->removeInterval(evTimerNo); }
    }
    evLoop = 0;
    evSuccess = 0;
    evFailure = 0;
    evSockNo = -1;
    evTimerNo = -1;
  }

  // prepare a request to be handled in a nonblocking fashion by the continueNonbBocking()
  bool Downloader::getNonBlocking(const HTTP::URL &link, uint8_t maxRecursiveDepth, const std::string & method){
    if (!canRequest(link)){return false;}
    nbLink = link;
    nbMaxRecursiveDepth = maxRecursiveDepth;
    nbLoop = retryCount + 1; // max 5 attempts
    isComplete = false;
    nbDelivered = 0;
    nbSkip = 0;
    extraHeaders.erase("Range");
    prepareRequest(nbLink, method, getSocket());
    H.sendRequest(getSocket());
    H.Clean();
    nbReqTime = Util::bootSecs();
    nbLastOff = getSocket().dataDown();
    return true;
  }

  const HTTP::URL &Downloader::lastURL(){return nbLink;}

  // continue handling a request, originally set up by the getNonBlocking() function
  // returns true if the request is complete
  bool Downloader::continueNonBlocking(std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData) {
    while (true){
      if (!getSocket() && !isComplete){
        if (nbLoop < 2){
          RETRIEVE_FAIL_MSG("Exceeded retry limit while retrieving %s (%zu/%" PRIu32 ")",
                            HTTP::logTarget(nbLink.getUrl()).c_str(),
                            retryCount - nbLoop + 1, retryCount);
          return true;
        }
        nbLoop--;
        if (nbLoop == retryCount){
          MEDIUM_MSG("Retrieving %s (%zu/%" PRIu32 ")", HTTP::logTarget(nbLink.getUrl()).c_str(),
                     retryCount - nbLoop + 1, retryCount);
        }else{
          if (retryCount - nbLoop + 1 > 2){
            INFO_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")",
                     HTTP::logTarget(nbLink.getUrl()).c_str(),
                     retryCount - nbLoop + 1, retryCount);
          }else{
            MEDIUM_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")",
                       HTTP::logTarget(nbLink.getUrl()).c_str(), retryCount - nbLoop + 1, retryCount);
          }
        }

        if (H.hasHeader("Accept-Ranges") && getHeader("Accept-Ranges").size() > 0){
          getRangeNonBlocking(nbLink, resumePos(), 0);
          continue;
        }else{
          // Without a range request the body starts over: what the caller already has is dropped.
          nbSkip = nbDelivered;
          prepareRequest(nbLink, "", getSocket());
          H.sendRequest(getSocket());
          H.Clean();
        }

        nbReqTime = Util::bootSecs();
        nbLastOff = getSocket().dataDown();
      }

      // No data? Return false to indicate retry later.
      if (!getSocket().spool() && getSocket()){
        if (progressCallback && !progressCallback()) {
          WARN_MSG("Download aborted by callback");
          return true;
        }
        if (Util::bootSecs() >= nbReqTime + dataTimeout){
          RETRIEVE_FAIL_MSG("Timeout while retrieving %s (%zu/%" PRIu32 ")", HTTP::logTarget(nbLink.getUrl()).c_str(),
                            retryCount - nbLoop + 1, retryCount);
          getSocket().close();
          return false; // Retry on next attempt
        }
        return false;
      }

      // Reset the data timeout
      if (nbReqTime != Util::bootSecs()){
        if (progressCallback && !progressCallback()) {
          WARN_MSG("Download aborted by callback");
          return true;
        }
        if (getSocket().dataDown() > nbLastOff + 25600){
          nbReqTime = Util::bootSecs();
          nbLastOff = getSocket().dataDown();
        }
      }

      //Attempt to parse the data we received
      std::function<void(const char *, size_t)> deliver = onData;
      const size_t skipBefore = nbSkip;
      const size_t deliveredBefore = nbDelivered;
      if (onData) {
        deliver = [this, &onData](const char *ptr, size_t len) {
          const size_t skipped = std::min(len, nbSkip);
          nbSkip -= skipped;
          if (len == skipped) { return; }
          nbDelivered += len - skipped;
          onData(ptr + skipped, len - skipped);
        };
      }
      if (H.Read(getSocket(), deliver)) {
        if (shouldContinue()){
          if (nbMaxRecursiveDepth == 0){
            FAIL_MSG("Maximum recursion depth reached");
            return true;
          }
          if (!canContinue(nbLink)){return false;}
          --nbMaxRecursiveDepth;
          if (getStatusCode() >= 300 && getStatusCode() < 400){
            nbLink = nbLink.link(getHeader("Location"));
          }
          prepareRequest(nbLink, "", getSocket());
          H.sendRequest(getSocket());
          H.Clean();
          return false;
        }

        isComplete = true; // Success
        return true;
      }
      // Data a retry receives again only moves the skip forward: read on instead of handing the
      // caller nothing, which it would take as a reason to wait.
      if (nbSkip < skipBefore && nbDelivered == deliveredBefore) { continue; }
      return false;
    }
  }

  bool Downloader::post(const HTTP::URL &link, const std::string &payload, bool sync, uint8_t maxRecursiveDepth){
    return post(link, payload.data(), payload.size(), sync, maxRecursiveDepth);
  }

  bool Downloader::post(const HTTP::URL &link, const void *payload, const size_t payloadLen,
                        bool sync, uint8_t maxRecursiveDepth){
    if (!canRequest(link)){return false;}
    reqSent = false;
    bodySentMs = 0;
    size_t loop = 0;
    while (++loop <= retryCount){// loop while we are unsuccessful
      reqSent = false;
      MEDIUM_MSG("Posting to %s (%zu/%" PRIu32 ")", HTTP::logTarget(link.getUrl()).c_str(), loop, retryCount);
      uint64_t prerequest = Util::getMicros();
      char attemptNo[11];
      snprintf(attemptNo, 11, "%zu", loop);
      setHeader("X-Attempt", attemptNo);
      prepareRequest(link, "POST", getSocket());
      H.sendRequest(getSocket(), 0, payloadLen);
      H.Clean();
      Socket::Connection & s = getSocket();
      if (payloadLen && payload){
        unsigned int payOff = 0;
        uint64_t bodyActive = Util::bootMS();
        unsigned int lastOff = 0;
        bool wasBlocking = s.isBlocking();
        s.setBlocking(false);
        while (s && payOff < payloadLen){
          unsigned int bytes = s.iwrite((char*)payload+payOff, payloadLen-payOff);
          payOff += bytes;
          if (!bytes){
            Util::sleep(100);
          }else{
            if (payOff > lastOff + 25600){
              bodyActive = Util::bootMS();
              lastOff = payOff;
            }
          }
          if (Util::bootMS() >= bodyActive + dataTimeout*1000){
            uint64_t postrequest = Util::getMicros();
            FAIL_MSG("Timeout during sending of POST body after %u bytes and %.2fms!", payOff, (postrequest-prerequest)/1000.0);
            s.close();
          }
        }
        s.setBlocking(wasBlocking);
      }
      if (!s){continue;}
      // Request body fully sent: from here a failure is a response-phase timeout
      // (the endpoint accepted the upload), which callers treat differently from
      // a send/connect failure.
      reqSent = true;
      bodySentMs = Util::bootMS();
      uint64_t postrequest = Util::getMicros();
      uint64_t preresponse = 0;
      // Not synced? Ignore the response and immediately return true.
      if (!sync){
        VERYHIGH_MSG("Post to %s completed in %.2f ms", HTTP::logTarget(link.getUrl()).c_str(), (postrequest - prerequest) / 1000.0);
        return true;
      }
      uint64_t reqTime = Util::bootMS();
      uint64_t lastOff = getSocket().dataDown();
      while (s && Util::bootMS() < reqTime + dataTimeout*1000){
        // No data? Wait for a second or so.
        if (!s.spool()){
          if (progressCallback && !progressCallback()) {
            WARN_MSG("Download aborted by callback");
            s.close();
            return false;
          }
          Util::sleep(25);
          continue;
        }
        if (!preresponse){preresponse = Util::getMicros();}
        // Data! Check if we can parse it...
        if (H.Read(s)){
          uint64_t postresponse = Util::getMicros();
          HIGH_MSG("Post to %s completed in %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)",
                   HTTP::logTarget(link.getUrl()).c_str(), (postresponse - prerequest) / 1000.0, (postrequest - prerequest) / 1000.0,
                   (preresponse - postrequest) / 1000.0, (postresponse - preresponse) / 1000.0);
          if (shouldContinue()){
            if (maxRecursiveDepth == 0){
              FAIL_MSG("Maximum recursion depth reached");
              return false;
            }
            if (!canContinue(link)){return false;}
            if (getStatusCode() >= 300 && getStatusCode() < 400){
              return post(link.link(getHeader("Location")), payload, payloadLen, sync, --maxRecursiveDepth);
            }else{
              return post(link, payload, payloadLen, sync, --maxRecursiveDepth);
            }
          }
          std::string connectionHeader = getHeader("Connection");
          std::transform(connectionHeader.begin(), connectionHeader.end(), connectionHeader.begin(),
                         [](unsigned char c) { return std::tolower(c); });
          if (H.protocol == "HTTP/1.0" || connectionHeader.find("close") != std::string::npos) { s.close(); }
          return true; // Success!
        }
        // reset the data timeout
        if (reqTime+1000 < Util::bootMS()){
          if (progressCallback && !progressCallback()) {
            uint64_t postresponse = Util::getMicros();
            WARN_MSG("Post to %s aborted by callback after %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)",
                     HTTP::logTarget(link.getUrl()).c_str(), (postresponse - prerequest) / 1000.0,
                     (postrequest - prerequest) / 1000.0,
                     (preresponse - postrequest) / 1000.0, (postresponse - preresponse) / 1000.0);
            s.close();
            return false;
          }
          if (s.dataDown() > lastOff + 25600){
            reqTime = Util::bootMS();
            lastOff = s.dataDown();
          }
        }
      }
      if (!preresponse){preresponse = Util::getMicros();}
      if (s){
        uint64_t postresponse = Util::getMicros();
        FAIL_MSG("Post to %s timed out after %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)",
                 HTTP::logTarget(link.getUrl()).c_str(), (postresponse - prerequest) / 1000.0, (postrequest - prerequest) / 1000.0,
                 (preresponse - postrequest) / 1000.0, (postresponse - preresponse) / 1000.0);
        s.close();
        continue;
      }
      uint64_t postresponse = Util::getMicros();
      WARN_MSG("Post to %s failed after %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)",
               HTTP::logTarget(link.getUrl()).c_str(), (postresponse - prerequest) / 1000.0, (postrequest - prerequest) / 1000.0,
               (preresponse - postrequest) / 1000.0, (postresponse - preresponse) / 1000.0);
      Util::sleep(100); // wait a bit before retrying
    }
    return false;
  }

  bool Downloader::startPut(const HTTP::URL & link, Socket::Connection & conn, uint8_t maxRecursiveDepth) {
    if (!canRequest(link)) { return false; }
    nbBlocking = true;
    size_t loop = 0;
    while (++loop <= retryCount) { // loop while we are unsuccessful
      MEDIUM_MSG("PUTting to %s (%zu/%" PRIu32 ")", HTTP::logTarget(link.getUrl()).c_str(), loop, retryCount);
      setHeader("X-Attempt", std::to_string(loop));
      prepareRequest(link, "PUT", conn);
      if (!conn) { continue; } // No connection? Retry up to retryCount times.
      conn.setChunkedMode(false);
      H.SetHeader("Expect", "100-continue");
      H.SetHeader("Transfer-Encoding", "chunked");
      H.sendRequest(conn);
      H.Clean();
      conn.setChunkedMode(true);
      Event::Loop ev;
      ev.addSocket(1, conn.getSocket());
      uint64_t now = Util::bootMS();
      uint64_t deadLine = now + 5000;
      while (true) {
        bool atLeastOnce = true;
        while (conn.spool() || atLeastOnce) {
          atLeastOnce = false;
          while (conn.Received().get().size() && *(conn.Received().get().rbegin()) != '\n') {
            if (conn.Received().size() <= 1) { break; }
            // make a copy of the first part
            std::string tmp = conn.Received().get();
            // clear the first part, wiping it from the partlist
            conn.Received().get().clear();
            conn.Received().size();
            // take the now first (was second) part, insert the stored part in front of it
            conn.Received().get().insert(0, tmp);
          }
          if (conn.Received().get().size() && *(conn.Received().get().rbegin()) == '\n') {
            std::string line = conn.Received().get();
            line.erase(line.find_first_of("\r\n"));
            size_t sp1 = line.find(' ');
            size_t sp2 = line.find(' ', sp1 + 1);
            if (sp1 != std::string::npos && sp2 != std::string::npos && line.substr(sp1 + 1, sp2 - sp1 - 1) == "100") {
              INFO_MSG("Server approved PUT request for %s: %s", HTTP::logTarget(link.getUrl()).c_str(), line.c_str() + sp2 + 1);
              conn.Received().clear();
              return true;
            }
            INFO_MSG("Server denied PUT request for %s: %s", HTTP::logTarget(link.getUrl()).c_str(), line.c_str());
            conn.close();
            return false;
          }
        }
        now = Util::bootMS();
        if (now >= deadLine || !conn) {
          WARN_MSG("No response to PUT request from server for %s", HTTP::logTarget(link.getUrl()).c_str());
          conn.close();
          return false;
        }
        ev.await(std::min(deadLine - now, (uint64_t)1000));
      }
    }
    return false;
  }

  bool Downloader::canRequest(const HTTP::URL &link){
    if (!link.host.size()){return false;}
    // The host and port are part of the request as they are.
    if (breaksRequestLine(link.host) || breaksRequestLine(link.port)) {
      FAIL_MSG("Not a host and port that can be requested");
      return false;
    }
    if (link.protocol != "http" && link.protocol != "https" && link.protocol != "ws" && link.protocol != "wss"){
      FAIL_MSG("Protocol not supported: %s", link.protocol.c_str());
      return false;
    }
#ifndef SSL
    if (link.protocol == "https" || link.protocol == "wss"){
      FAIL_MSG("Protocol not supported: %s", link.protocol.c_str());
      return false;
    }
#endif
    return true;
  }

  bool Downloader::shouldContinue(){
    if (H.hasHeader("Set-Cookie")){
      std::string cookie = H.GetHeader("Set-Cookie");
      setHeader("Cookie", cookie.substr(0, cookie.find(';')));
    }
    uint32_t sCode = getStatusCode();
    if (sCode == 401 || sCode == 407 || (sCode >= 300 && sCode < 400)){return true;}
    return false;
  }

  const std::string & Downloader::getCookie() const {
    if (!extraHeaders.count("Cookie")) { return emptyString; }
    return extraHeaders.at("Cookie");
  }

  bool Downloader::canContinue(const HTTP::URL &link){
    if (getStatusCode() == 401){
      // retry with authentication
      if (H.hasHeader("WWW-Authenticate")){authStr = H.GetHeader("WWW-Authenticate");}
      if (H.hasHeader("Www-Authenticate")){authStr = H.GetHeader("Www-Authenticate");}
      if (!authStr.size()){
        FAIL_MSG("Authentication required but no WWW-Authenticate header present");
        return false;
      }
      if (!link.user.size() && !link.pass.size()){
        FAIL_MSG("Authentication required but not included in URL");
        return false;
      }
      INFO_MSG("Authenticating...");
      return true;
    }
    if (getStatusCode() == 407){
      // retry with authentication
      if (H.hasHeader("Proxy-Authenticate")){proxyAuthStr = H.GetHeader("Proxy-Authenticate");}
      if (!proxyAuthStr.size()){
        FAIL_MSG("Proxy authentication required but no Proxy-Authenticate header present");
        return false;
      }
      if (!proxyUrl.user.size() && !proxyUrl.pass.size()){
        FAIL_MSG("Proxy authentication required but not included in URL");
        return false;
      }
      INFO_MSG("Authenticating proxy...");
      return true;
    }
    if (getStatusCode() >= 300 && getStatusCode() < 400){
      // follow redirect
      std::string location = getHeader("Location");
      if (!location.size()){return false;}
      INFO_MSG("Following redirect to %s", HTTP::logTarget(location).c_str());
      return true;
    }
    return false;
  }

}// namespace HTTP
