#include "output_http.h"

#include "http_range.h"

#include <mist/checksum.h>
#include <mist/encode.h>
#include <mist/langcodes.h>
#include <mist/stream.h>
#include <mist/trusted_proxy.h>
#include <mist/url.h>
#include <mist/util.h>

#include <errno.h>
#include <fcntl.h>
#include <set>
#include <sstream>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
  /// Base64 of a request without any client data ("OPTIONS * HTTP/1.0"). The argument of a handover
  /// is this, a colon, the descriptor of the handover file, a colon and the nonce of that file.
  /// Versions that expect the request itself in this argument stop reading at the first colon. They
  /// find no connector for this request, so they refuse it and close the connection.
  const char *const HANDOVER_PLACEHOLDER = "T1BUSU9OUyAqIEhUVFAvMS4wDQoNCg==";

  /// Start of a handover file. The stream name and then the request follow it.
  /// The process ID and nonce tie the file to the one start that it was made for: only the process
  /// that starts another program in its own place can have written them. Other versions of this
  /// code read this, so its layout cannot change.
  struct HandoverHeader {
      char magic[8];
      char nonce[32];
      uint64_t pid;
      uint64_t streamSize;
      uint64_t requestSize;
  };
  const char HANDOVER_MAGIC[] = "MistReq1";

  bool writeAll(int fd, const void *data, size_t size) {
    const char *ptr = (const char *)data;
    while (size) {
      const ssize_t done = write(fd, ptr, size);
      if (done < 0 && errno == EINTR) { continue; }
      if (done <= 0) { return false; }
      ptr += done;
      size -= done;
    }
    return true;
  }

  bool readAll(int fd, void *data, size_t size, off_t offset) {
    char *ptr = (char *)data;
    while (size) {
      const ssize_t done = pread(fd, ptr, size, offset);
      if (done < 0 && errno == EINTR) { continue; }
      if (done <= 0) { return false; }
      ptr += done;
      offset += done;
      size -= done;
    }
    return true;
  }

  /// Opens a file without a name, so only this process can reach it. Programs that it starts do not
  /// get the descriptor. Returns -1 on failure.
  int openUnnamedFile() {
    int fd = -1;
#ifdef MFD_CLOEXEC
    fd = memfd_create("mist-request", MFD_CLOEXEC);
#endif
    if (fd < 0) {
      // Nothing is written before the name is gone.
      std::string path = Util::getTmpFolder() + "requestXXXXXX";
      fd = mkostemp(&path[0], O_CLOEXEC);
      if (fd >= 0 && unlink(path.c_str())) {
        close(fd);
        return -1;
      }
    }
    if (fd >= 0 && fd < 3) {
      const int low = fd;
      fd = fcntl(low, F_DUPFD_CLOEXEC, 3);
      close(low);
    }
    return fd;
  }

  /// Writes a handover file. A file has no capacity that could block this process, which cannot
  /// read what it wrote until it has started the other program in its own place.
  /// Returns its descriptor and sets the argument for it, or returns -1.
  int writeHandover(const std::string & stream, const std::string & request, std::string & argument) {
    const int fd = openUnnamedFile();
    if (fd < 0) { return -1; }
    const std::string nonce = Util::getRandomAlphanumeric(sizeof(HandoverHeader::nonce));
    HandoverHeader header = {};
    memcpy(header.magic, HANDOVER_MAGIC, sizeof(header.magic));
    memcpy(header.nonce, nonce.data(), sizeof(header.nonce));
    header.pid = getpid();
    header.streamSize = stream.size();
    header.requestSize = request.size();
    struct stat info;
    if (fstat(fd, &info) || info.st_nlink || !writeAll(fd, &header, sizeof(header)) ||
        !writeAll(fd, stream.data(), stream.size()) || !writeAll(fd, request.data(), request.size())) {
      const int error = errno;
      close(fd);
      errno = error;
      return -1;
    }
    argument = std::string(HANDOVER_PLACEHOLDER) + ":" + std::to_string(fd) + ":" + nonce;
    return fd;
  }

  /// Reads what writeHandover wrote and closes the descriptor. Any other descriptor is left alone.
  bool readHandover(const std::string & argument, std::string & stream, std::string & request) {
    const std::string prefix = std::string(HANDOVER_PLACEHOLDER) + ":";
    if (argument.compare(0, prefix.size(), prefix)) { return false; }
    const size_t colon = argument.find(':', prefix.size());
    if (colon == std::string::npos) { return false; }
    const std::string number = argument.substr(prefix.size(), colon - prefix.size());
    const std::string nonce = argument.substr(colon + 1);
    if (number.empty() || number.size() > 6 || number.find_first_not_of("0123456789") != std::string::npos) {
      return false;
    }
    const int fd = atoi(number.c_str());
    struct stat info;
    // Only a file without a name, of this user, can be a handover file. Its descriptor can be read
    // only after that, and then at an offset, so nothing else loses any data.
    if (fd < 3 || fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_nlink || info.st_uid != geteuid()) {
      return false;
    }
    HandoverHeader header;
    if (!readAll(fd, &header, sizeof(header), 0) || memcmp(header.magic, HANDOVER_MAGIC, sizeof(header.magic)) ||
        header.pid != (uint64_t)getpid() || nonce != std::string(header.nonce, sizeof(header.nonce))) {
      return false;
    }
    const uint64_t size = info.st_size - sizeof(header);
    const bool complete = header.streamSize <= size && header.requestSize == size - header.streamSize;
    if (complete) {
      stream.resize(header.streamSize);
      request.resize(header.requestSize);
    }
    const bool success = complete && request.size() && readAll(fd, &stream[0], stream.size(), sizeof(header)) &&
      readAll(fd, &request[0], request.size(), sizeof(header) + stream.size());
    close(fd);
    return success;
  }
} // namespace

namespace Mist{
  HTTPOutput::HTTPOutput(Socket::Connection & conn, Util::Config & _cfg, JSON::Value & _capa)
    : Output(conn, _cfg, _capa) {
    //Websocket related
    webSock = 0;
    wsCmds = false;
    wsCmdForce = false;
    stayLive = true;
    target_rate = 0.0;
    forwardTo = 0;
    prevVidTrack = INVALID_TRACK_ID;

    //General
    idleInterval = 0;
    idleLast = 0;
    lastHTTPRequest = Util::bootSecs();
    // No request has arrived yet, so there is nothing to answer.
    responded = true;
    bodyPending = false;
    wholeRequestPending = false;
    requestDataUp = 0;
    // The process that hands over a request passes the address of its peer, or "PIPE" for a
    // connection without one: never a name. A lookup of it costs seconds where the resolver is slow.
    const std::string peer = config->getString("ip");
    if (peer.size() && peer != "PIPE") { myConn.setHost(peer); }
    // Versions that put the name from the URL in the environment can have started this process.
    // It can be a stream key, so the processes that this one starts must not get it.
    unsetenv("stream");
    unsetenv("stream_raw");
    const std::string prequest = config->getString("prequest");
    if (prequest.find(':') != std::string::npos) {
      std::string request;
      if (readHandover(prequest, streamName, request)) {
        myConn.Received().append(request);
      } else {
        FAIL_MSG("Could not read the request that was handed over");
        H.SetHeader("Server", APPIDENT);
        H.SetHeader("Connection", "close");
        H.SetHeader("Cache-Control", "no-store");
        H.SetBody("Could not process this request\n");
        H.SendResponse("500", "Internal Server Error", myConn);
        H.Clean();
        myConn.close();
      }
    } else if (prequest.size()) {
      // Versions that pass the request itself do so in base64, which never has a colon. They pass
      // the stream name as an option, which can be a stream key: keep it out of the logs.
      Util::setStreamName("");
      myConn.Received().append(Encodings::Base64::decode(prequest));
    }
    config->activate();
    // Start only reading headers from requests
    H.headerOnly = true;
  }

  void HTTPOutput::onCommandSend(const std::string & data){
    webSock->sendFrame(data);
  }

  HTTPOutput::~HTTPOutput(){
    if (webSock){
      delete webSock;
      webSock = 0;
    }
  }

  void HTTPOutput::init(Util::Config *cfg, JSON::Value & capa) {
    Output::init(cfg, capa);
    capa["deps"] = "HTTP";
    capa["forward"]["streamname"]["name"] = "Stream";
    capa["forward"]["streamname"]["help"] = "What streamname to serve.";
    capa["forward"]["streamname"]["type"] = "str";
    capa["forward"]["streamname"]["option"] = "--stream";
    capa["forward"]["ip"]["name"] = "IP";
    capa["forward"]["ip"]["help"] = "IP of forwarded connection.";
    capa["forward"]["ip"]["type"] = "str";
    capa["forward"]["ip"]["option"] = "--ip";
    capa["forward"]["prequest"]["name"] = "Previous request";
    capa["forward"]["prequest"]["help"] =
        "Data to pretend arrived on the socket before parsing the socket.";
    capa["forward"]["prequest"]["type"] = "str";
    capa["forward"]["prequest"]["option"] = "--prequest";
    cfg->addOption("streamname", R"-({
      "arg":"string",
      "short":"s",
      "long":"stream",
      "help":"The name of the stream that this connector will transmit."
    })-");
    cfg->addOption("ip", R"-({
      "arg":"string",
      "short":"I",
      "long":"ip",
      "help":"IP address of connection on stdio."
    })-");
    cfg->addOption("prequest", R"-({
      "arg":"string",
      "short":"R",
      "long":"prequest",
      "help":"Data to pretend arrived on the socket before parsing the socket."
    })-");
    cfg->addBasicConnectorOptions(capa);
  }

  /// True while the current request has had no answer: no handler marked it responded and no byte
  /// was sent since it arrived. A failure outside that window must not write a response, because a
  /// keep-alive client (or a pooling proxy) would read it as the answer to its next request.
  bool HTTPOutput::requestAwaitsResponse() {
    return !webSock && !isRecording() && !responded && myConn.dataUp() == requestDataUp;
  }

  void HTTPOutput::onFail(const std::string &msg, bool critical){
    if (requestAwaitsResponse()) {
      H.Clean(); // make sure no parts of old requests are left in any buffers
      H.SetHeader("Server", APPIDENT);
      H.setCORSHeaders();
      const bool unavailable = failureIsRetryable();
      if (unavailable) {
        H.SetHeader("Retry-After", "1");
        H.SetHeader("Connection", "close");
        H.SetHeader("Cache-Control", "no-store");
      }
      H.SetBody("Could not retrieve stream: " + msg);
      H.SendResponse(unavailable ? "503" : "404", unavailable ? "Service Unavailable" : "Error opening stream", myConn);
      responded = true;
    }
    Output::onFail(msg, critical);
  }

  bool isMatch(const std::string &url, const std::string &m, std::string &streamname){
    size_t found = m.find('$');
    if (found != std::string::npos){
      if (url.size() < m.size()){return false;}
      if (m.substr(0, found) == url.substr(0, found) &&
          m.substr(found + 1) == url.substr(url.size() - (m.size() - found) + 1)){
        if (url.substr(found, url.size() - m.size() + 1).find('/') != std::string::npos){
          return false;
        }
        streamname = url.substr(found, url.size() - m.size() + 1);
        return true;
      }
    }
    return (url == m);
  }

  bool isPrefix(const std::string &url, const std::string &m, std::string &streamname){
    if (url.size() < m.size()){return false;}
    size_t found = m.find('$');
    if (found != std::string::npos && m[m.size() - 1] != '$'){
      size_t found_suf = url.find(m.substr(found + 1), found);
      if (m.substr(0, found) == url.substr(0, found) && found_suf != std::string::npos){
        if (url.substr(found, found_suf - found).find('/') != std::string::npos){return false;}
        streamname = url.substr(found, found_suf - found);
        return true;
      }
    }else{
      if (found != std::string::npos){
        if (url.substr(0, m.size() - 1) != m.substr(0, m.size() - 1)){ return false; }
        streamname = url.substr(m.size() - 1);
        return true;
      }else{
        return (url.substr(0, m.size()) == m);
      }
    }
    return false;
  }

  /// - anything else: The request should be dispatched to a connector on the named socket.
  std::string HTTPOutput::getHandler(){
    std::string url = H.getUrl();
    // check the current output first, the most common case
    if (capa.isMember("url_match") || capa.isMember("url_prefix")){
      bool match = false;
      std::string streamname;
      // if there is a matcher, try to match
      if (capa.isMember("url_match")){
        if (capa["url_match"].isArray()){
          jsonForEach(capa["url_match"], it){
            match |= isMatch(url, it->asStringRef(), streamname);
          }
        }
        if (capa["url_match"].isString()){
          match |= isMatch(url, capa["url_match"].asStringRef(), streamname);
        }
      }
      // if there is a prefix, try to match
      if (capa.isMember("url_prefix")){
        if (capa["url_prefix"].isArray()){
          jsonForEach(capa["url_prefix"], it){
            match |= isPrefix(url, it->asStringRef(), streamname);
          }
        }
        if (capa["url_prefix"].isString()){
          match |= isPrefix(url, capa["url_prefix"].asStringRef(), streamname);
        }
      }
      if (match){
        urlStreamRaw = streamname;
        urlStream = streamname;
        return capa["name"].asStringRef();
      }
    }

    // loop over the connectors
    Util::DTSCShmReader rCapa(SHM_CAPA);
    DTSC::Scan capa = rCapa.getMember("connectors");
    unsigned int capa_ctr = capa.getSize();
    for (unsigned int i = 0; i < capa_ctr; ++i){
      DTSC::Scan c = capa.getIndice(i);
      // if it depends on HTTP and has a match or prefix...
      if ((c.getMember("name").asString() == "HTTP" || c.getMember("deps").asString() == "HTTP") &&
          (c.getMember("url_match") || c.getMember("url_prefix"))){
        bool match = false;
        std::string streamname;
        // if there is a matcher, try to match
        if (c.getMember("url_match")){
          if (c.getMember("url_match").getSize()){
            for (unsigned int j = 0; j < c.getMember("url_match").getSize(); ++j){
              match |= isMatch(url, c.getMember("url_match").getIndice(j).asString(), streamname);
            }
          }else{
            match |= isMatch(url, c.getMember("url_match").asString(), streamname);
          }
        }
        // if there is a prefix, try to match
        if (c.getMember("url_prefix")){
          if (c.getMember("url_prefix").getSize()){
            for (unsigned int j = 0; j < c.getMember("url_prefix").getSize(); ++j){
              match |= isPrefix(url, c.getMember("url_prefix").getIndice(j).asString(), streamname);
            }
          }else{
            match |= isPrefix(url, c.getMember("url_prefix").asString(), streamname);
          }
        }
        if (match){
          urlStreamRaw = streamname;
          Util::sanitizeName(streamname);
          urlStream = streamname;
          return capa.getIndiceName(i);
        }
      }
    }
    return "";
  }

  bool HTTPOutput::onFinish(){
    //If we're in the middle of sending a chunked reply, finish it cleanly and get read for the next request
    if (!webSock && H.sendingChunks){
      H.Chunkify(0, 0, myConn);
      wantRequest = true;
      return true;
    }
    //If we're a websocket and handling commands, finish it cleanly too
    if (wsCmdForce || (webSock && wsCmds)){
      JSON::Value r;
      r["type"] = "on_stop";
      r["data"]["current"] = currentTime();
      r["data"]["begin"] = startTime();
      r["data"]["end"] = endTime();
      onCommandSend(r.toString());
      parseData = false;
      return false;
    }
    //All other cases call the parent finish handler
    return Output::onFinish();
  }

  void HTTPOutput::sendNext(){
    //If we're not in websocket mode and handling commands, we do nothing here
    if (!wsCmdForce && (!wsCmds || !webSock)){return;}

    //Finish fast-forwarding if forwardTo time was reached
    if (forwardTo && thisTime >= forwardTo){
      forwardTo = 0;
      resetTiming(thisTime);
      if (target_rate == 0.0){
        realTime = 1000; // set playback speed to default
        maxSkipAhead = 0;//enable automatic rate control
      }else{
        stayLive = false;
        //Set new realTime speed
        realTime = 1000 / target_rate;
        maxSkipAhead = 1;//disable automatic rate control
      }
      JSON::Value r;
      r["type"] = "set_speed";
      r["data"]["play_rate_prev"] = "fast-forward";
      if (target_rate == 0.0){
        r["data"]["play_rate_curr"] = "auto";
      }else{
        r["data"]["play_rate_curr"] = target_rate;
      }
      onCommandSend(r.toString());
    }

    // Handle nice move-over to new main video track
    if (prevVidTrack != INVALID_TRACK_ID && thisIdx != prevVidTrack && M.getType(thisIdx) == "video"){
      if (!thisPacket.getFlag("keyframe")){
        // Ignore the packet if not a keyframe
        thisPacket.null();
        return;
      }
      dropTrack(prevVidTrack, "Smoothly switching to new video track", false);
      prevVidTrack = INVALID_TRACK_ID;
      handleWebsocketIdle();
      onIdle();
      sendHeader();
    }
  }

  void HTTPOutput::requestHandler(bool readable){
    // Handle onIdle function caller, if needed
    if (idleInterval && (thisBootMs > idleLast + idleInterval)){
      if (wsCmds || wsCmdForce){handleWebsocketIdle();}
      onIdle();
      idleLast = Util::bootMS();
    }
    // Disconnect connections that have been idle for over 60s
    if (myConn && !parseData && !isPushing() && !webSock && lastHTTPRequest + 60 < Util::bootSecs()) {
      Util::logExitReason(ER_CLEAN_INACTIVE, "inactive HTTP connection closed");
      myConn.close();
      return;
    }
    // Handle websockets
    if (webSock){
      if (webSock->readFrame(readable)){
        if (!wsCmds || !handleWebsocketCommands()){
          onWebsocketFrame();
        }
        idleLast = Util::bootMS();
      }
      return;
    }

    // Read new data, if any
    if (readable){myConn.spool();}
    //Attempt to read a HTTP request, regardless of data being available
    auto cb = [&](const char *ptr, size_t len) { dataCallback(ptr, len); };
    // Returns false when the connection stops taking requests for now.
    auto answerRequest = [&]() {
      if (!myConn && responded) { return false; }
      // A connection that viewers keep alive across requests answers each from the stream as it
      // is now, also after the buffer an earlier request read has ended.
      if (isInitialized && !isPushing()) { reattachMeta(); }
      onHTTP();
      stats(true);
      idleLast = Util::bootMS();
      // Prevent the clean as well as the loop when we're in the middle of handling a request now
      if (!wantRequest) { return false; }
      H.Clean();
      H.headerOnly = true;
      return true;
    };
    while (H.Read(myConn, cb)) {
      // The request preHTTP accepted from its headers alone now has its whole body, possibly many
      // reads later. It was dispatched and admitted already: dispatching it again would re-run its
      // push admission, and re-exec this connector when that admission renamed the stream.
      if (bodyPending) {
        bodyPending = false;
        if (!answerRequest()) { return; }
        continue;
      }
      if (H.hasHeader("User-Agent")) { UA = H.GetHeader("User-Agent"); }
      // If this is not a PUT or POST, we want the whole request. When its body is not in yet, the
      // next H.Read that succeeds is the one that completes it.
      if (wholeRequestPending) {
        wholeRequestPending = false;
      } else if (H.method != "PUT" && H.method != "POST") {
        H.headerOnly = false;
        if (!H.Read(myConn, cb)) {
          wholeRequestPending = true;
          break;
        }
      }
      lastHTTPRequest = Util::bootSecs();
      responded = false;
      requestDataUp = myConn.dataUp();
      // A failure answer takes its form from reqUrl, so it names this request from here on.
      {
        HTTP::URL qUrl("http://" + H.GetHeader("Host") + "/" + H.url + H.allVars());
        if (!qUrl.host.size()) { qUrl.host = myConn.getBoundAddress(); }
        if (!qUrl.port.size() && config->hasOption("port")) { qUrl.port = config->getOption("port").asString(); }
        reqUrl = qUrl.getUrl();
      }

      //First, figure out which handler we need to use
      std::string handler = getHandler();
      // The URL and the name in it can be credentials, so these messages leave them out.
      if (handler != capa["name"].asStringRef() || streamName != urlStream) {
        INFO_MSG("Received request => %s", handler.c_str());
      } else {
        MEDIUM_MSG("Received request => %s", handler.c_str());
      }
      //None found? Abort the request with a 415 response status code.
      if (!handler.size()){
        H.Clean();
        H.SetHeader("Server", APPIDENT);
        H.setCORSHeaders();
        H.SetBody("<!DOCTYPE html><html><head><title>Unsupported Media "
                  "Type</title></head><body><h1>Unsupported Media Type</h1>The server isn't quite "
                  "sure what you wanted to receive from it.</body></html>");
        H.SendResponse("415", "Unsupported Media Type", myConn);
        myConn.close();
        return;
      }

      // Check the real and/or forwarded IP address if the proxy is trusted
      // Warns if proxy is not trusted and these headers are set
      fwdHostStr.clear();
      fwdHostBin.clear();
      if (H.hasHeader("X-Real-IP") || H.hasHeader("X-Forwarded-For")){
        if (H.hasHeader("X-Real-IP")){
          fwdHostStr = H.GetHeader("X-Real-IP");
        }
        if (H.hasHeader("X-Forwarded-For")){
          fwdHostStr = H.GetHeader("X-Forwarded-For");
          if (fwdHostStr.find(',') != std::string::npos){fwdHostStr.erase(fwdHostStr.find(','));}
        }
        std::string trueHostStr = Output::getConnectedHost();
        // If there is no remote host, this is a local pipe, and we always trust it
        if (trueHostStr.size() && trueHostStr != "PIPE" && (!fwdHostStr.size() || !isTrustedProxy(trueHostStr))) {
          if (fwdHostStr.size() && fwdHostStr != trueHostStr){
            WARN_MSG("Host %s is attempting to act as a proxy for %s, but not trusted", trueHostStr.c_str(), fwdHostStr.c_str());
          }
          fwdHostStr.clear();
        } else {
          std::deque<Socket::Address> addrs = Socket::getAddrs(fwdHostStr, 0);
          if (addrs.size()) { fwdHostBin = addrs.begin()->binForm(); }
        }
      }

      // The playback policy's allowed origins are checked against these in USER_NEW.
      viewerOrigin = H.GetHeader("Origin");
      viewerReferer = H.GetHeader("Referer");
      tkn.clear();
      // Read the session token
      if (Comms::tknMode & 0x01) {
        // Get session token from the request url
        if (H.GetVar("tkn") != "") {
          tkn = H.GetVar("tkn");
        } else if (H.GetVar("sid") != "") {
          tkn = H.GetVar("sid");
        } else if (H.GetVar("sessId") != "") {
          tkn = H.GetVar("sessId");
        }
        if (H.GetVar("jwt").size()) { tkn = H.GetVar("jwt"); }
      }
      if ((Comms::tknMode & 0x02) && !tkn.size()) {
        // Get session token from the request cookie
        std::map<std::string, std::string> storage;
        const std::string koekjes = H.GetHeader("Cookie");
        HTTP::parseVars(koekjes, storage, "; ");
        if (storage.count("tkn")) { tkn = storage.at("tkn"); }
        if (storage.count("jwt")) { tkn = storage.at("jwt"); }
      }

      const std::string bearerToken = H.getBearerToken();
      if (bearerToken.size()) { tkn = bearerToken; }
      // Generate a session token if it is being sent as a cookie or url parameter and we couldn't read one
      if (!tkn.size() && Comms::tknMode > 3) {
        const std::string newTkn = UA + JSON::Value(getpid()).asString();
        tkn = JSON::Value(checksum::crc32(0, newTkn.data(), newTkn.size())).asString();
        MEDIUM_MSG("Generated a session token");
      }

      //Check if we need to change binary and/or reconnect
      if (handler != capa["name"].asStringRef() || streamName != urlStream ||
          (statComm && (statComm.getHost() != getConnectedBinHost() || statComm.getTkn() != tkn))) {
        MEDIUM_MSG("Switching from %s to %s", capa["name"].asStringRef().c_str(), handler.c_str());
        // Prepare switch. A pooling proxy can send another viewer's request on this connection
        // after the session of the last one ended; that end is no failure of this request.
        disconnect(true);
        streamName = urlStream;
        userSelect.clear();
        trackSelectionChanged();
        if (statComm){statComm.setStatus(COMM_STATUS_DISCONNECT | statComm.getStatus());}
        reConnector(handler);
        onFail("Server error - could not start connector", true);
        return;
      }

#define HTTP_CONVERT(var) if (H.GetVar(var) != ""){targetParams[var] = H.GetVar(var);}

      targetParams.clear();
      HTTP_CONVERT("audio");
      HTTP_CONVERT("video");
      HTTP_CONVERT("meta");
      HTTP_CONVERT("subtitle");
      HTTP_CONVERT("start");
      HTTP_CONVERT("stop");
      HTTP_CONVERT("startunix");
      HTTP_CONVERT("stopunix");
      HTTP_CONVERT("duration");
      HTTP_CONVERT("waitkey");
      HTTP_CONVERT("waittrackcount");
      HTTP_CONVERT("mintrackms");
      HTTP_CONVERT("maxtrackms");
      HTTP_CONVERT("mintrackkeys");
      HTTP_CONVERT("maxwaittrackms");
      HTTP_CONVERT("noinput");
      // allow setting of max lead time through buffer variable.
      // max lead time is set in MS, but the variable is in integer seconds for simplicity.
      if (H.GetVar("buffer") != ""){
        maxSkipAhead = JSON::Value(H.GetVar("buffer")).asInt() * 1000;
      }
      // allow setting of play back rate through rate variable or custom HTTP header.
      // play back rate is set in MS per second, but the variable is a simple multiplier.
      if (H.GetVar("rate") != ""){
        double multiplier = JSON::Value(H.GetVar("rate")).asDouble();
        if (multiplier){
          realTime = (1000.0 / multiplier);
        }else{
          realTime = 0;
        }
      }
      if (H.GetHeader("X-Mist-Rate") != ""){
        long long int multiplier = JSON::Value(H.GetHeader("X-Mist-Rate")).asInt();
        if (multiplier){
          realTime = 1000 / multiplier;
        }else{
          realTime = 0;
        }
      }

      // Handle upgrade to websocket if the output supports it
      std::string upgradeHeader = H.GetHeader("Upgrade");
      Util::stringToLower(upgradeHeader);
      if (doesWebsockets() && upgradeHeader == "websocket"){
        INFO_MSG("Switching to Websocket mode");
        preWebsocketConnect();
        HTTP::Parser req = H;
        H.Clean();
        webSock = new HTTP::Websocket(myConn, req, H);
        if (!(*webSock)){
          delete webSock;
          webSock = 0;
          return;
        }
        //Generic websocket handling sets idle interval to 1s and changes name by appending "/WS"
        if (wsCmds){
          idleInterval = 1000;
          if (capa["name"].asStringRef().find("/WS") == std::string::npos) {
            capa["name"] = capa["name"].asStringRef() + "/WS";
            if (statComm) { statComm.setConnector(getStatsName()); }
          }
        }
        onWebsocketConnect();
        H.Clean();
        return;
      }
      bool wasHeaderOnly = H.headerOnly;
      preHTTP();

      if (wasHeaderOnly && !H.headerOnly) {
        bodyPending = true;
        continue;
      }
      if (!answerRequest()) { return; }
    }
  }

  /// Handles standardized WebSocket commands.
  /// Returns true if a command was executed, false otherwise.
  bool HTTPOutput::handleWebsocketCommands(){
    //only handle text frames
    if (webSock->frameType != 1){return false;}

    //Parse JSON and check command type
    JSON::Value command(PARSEJSON, webSock->data, webSock->data.size());
    if (!command || !command.isMember("type")){return false;}

    return handleCommand(command);
  }

  void HTTPOutput::atLivePoint() {
    if (wsCmdForce || (webSock && wsCmds)) {
      if (!forwardTo && target_rate != 0.0) {
        JSON::Value r;
        r["type"] = "set_speed";
        r["data"]["reason"] = "at_live_point";
        if (target_rate == 0.0) {
          r["data"]["play_rate_prev"] = "auto";
        } else {
          r["data"]["play_rate_prev"] = target_rate;
        }
        r["data"]["play_rate_curr"] = "auto";

        target_rate = 0.0; // Auto playback rate
        realTime = 1000; // set playback speed to default
        resetTiming(thisTime);
        maxSkipAhead = 0; // enabled automatic rate control
        stayLive = true;

        if (M.getLive()) { r["data"]["live_point"] = stayLive; }
        onCommandSend(r.toString());
        handleWebsocketIdle();
        onIdle();
      }
    }
  }

  void HTTPOutput::atDeadPoint() {
    if (wsCmdForce || (webSock && wsCmds)) {
      stop();
      JSON::Value r;
      r["type"] = "pause";
      r["paused"] = true;
      r["data"]["reason"] = "at_dead_point";
      r["data"]["begin"] = startTime();
      r["data"]["end"] = endTime();
      onCommandSend(r.toString());
    }
  }

  /// Handles standardized (WebSocket) commands.
  /// Returns true if a command was executed, false otherwise.
  bool HTTPOutput::handleCommand(const JSON::Value & command){
    //Seek command, for changing playback position
    if (command["type"] == "seek") {
      handleWebsocketSeek(command);
      return true;
    }

    //Pause command, toggles pause state
    if (command["type"] == "pause") {
      parseData = !parseData;
      JSON::Value r;
      r["type"] = "pause";
      r["paused"] = !parseData;
      if (!parseData){
        //Store current target time into lastPacketTime when pausing
        lastPacketTime = targetTime();
      }else{
        //On resume, restore the timing to be where it was when pausing
        resetTiming(lastPacketTime);
      }
      onCommandSend(r.toString());
      return true;
    }

    //Hold command, forces pause state on
    if (command["type"] == "hold") {
      if (parseData){
        //Store current target time into lastPacketTime when pausing
        lastPacketTime = targetTime();
      }
      parseData = false;
      onCommandSend("{\"type\":\"pause\",\"paused\":true}");
      return true;
    }

    //Tracks command, for (re)selecting tracks
    if (command["type"] == "tracks") {
      if (command.isMember("audio")){
        if (!command["audio"].isNull() && command["audio"] != "auto"){
          targetParams["audio"] = command["audio"].asString();
        }else{
          targetParams.erase("audio");
        }
      }
      if (command.isMember("video")){
        if (!command["video"].isNull() && command["video"] != "auto"){
          targetParams["video"] = command["video"].asString();
        }else{
          targetParams.erase("video");
        }
      }
      if (command.isMember("meta")){
        if (!command["meta"].isNull() && command["meta"] != "auto"){
          targetParams["meta"] = command["meta"].asString();
        }else{
          targetParams.erase("meta");
        }
      }
      if (command.isMember("seek_time")){
        possiblyReselectTracks(command["seek_time"].asInt());
      }else{
        if (parseData){possiblyReselectTracks(currentTime());}
      }
      return true;
    }

    //Fast_forward command, fast-forwards to given timestamp and resume previous speed
    if (command["type"] == "fast_forward"){
      forwardTo = 0;
      if (command.isMember("ff_add")) { forwardTo = currentTime() + command["ff_add"].asInt(); }
      if (command.isMember("ff_to")) { forwardTo = command["ff_to"].asInt(); }
      if (forwardTo) {
        if (forwardTo > currentTime()){
          realTime = 0;
        }else{
          resetTiming(forwardTo);
          forwardTo = 0;
        }
      } else {
        JSON::Value r;
        r["type"] = "warning";
        r["warning"] = "Ignored fast_forward command: ff_to property missing";
        onCommandSend(r.toString());
      }
      onIdle();
      return true;
    }

    //Set_speed command, changes playback speed
    if (command["type"] == "set_speed") {
      JSON::Value r;
      r["type"] = "set_speed";
      if (!command.isMember("play_rate")){
        r["error"] = "play_rate missing";
        onCommandSend(r.toString());
        return false;
      }

      double set_rate = command["play_rate"].asDouble();
      if (!parseData){
        parseData = true;
        selectDefaultTracks();
      }

      if (target_rate == 0.0){
        r["data"]["play_rate_prev"] = "auto";
      }else{
        r["data"]["play_rate_prev"] = target_rate;
      }
      if (set_rate == 0.0){
        r["data"]["play_rate_curr"] = "auto";
      }else{
        r["data"]["play_rate_curr"] = set_rate;
      }

      if (target_rate != set_rate) {
        uint64_t prevTargetTime = targetTime();
        target_rate = set_rate;
        resetTiming(prevTargetTime);
        if (target_rate == 0.0) {
          realTime = 1000; // set playback speed to default
          maxSkipAhead = 0; // enabled automatic rate control
        } else {
          stayLive = false;
          realTime = 1000.0 / target_rate;
          maxSkipAhead = 1; // disable automatic rate control
        }
      }
      if (M.getLive()){r["data"]["live_point"] = stayLive;}
      onCommandSend(r.toString());
      handleWebsocketIdle();
      onIdle();
      return true;
    }

    //Stop command, ends playback and disconnects the socket explicitly
    if (command["type"] == "stop") {
      Util::logExitReason(ER_CLEAN_REMOTE_CLOSE, "User requested stop");
      myConn.close();
      return true;
    }

    //Play command, sets pause state off and optionally also seeks
    if (command["type"] == "play") {
      parseData = true;
      if (command.isMember("seek_time")){
        handleWebsocketSeek(command);
      }else{
        if (M.getLive() && currentTime() < startTime()){
          initialSeek();
        }else{
          // On resume, restore the timing to be where it was when pausing
          // We don't know? Guess.
          resetTiming(lastPacketTime ? lastPacketTime : currentTime());
        }
        if (command.isMember("ff_add")) {
          if (!forwardTo) { forwardTo = currentTime(); }
          forwardTo += command["ff_add"].asInt();
        }
        if (forwardTo) {
          if (forwardTo < currentTime()) {
            resetTiming(forwardTo);
            forwardTo = 0;
          } else {
            realTime = 0;
          }
        }
      }
      return true;
    }

    //Unhandled commands end up here
    return false;
  }

  void HTTPOutput::initialSeek(bool dryRun){
    Output::initialSeek(dryRun);
    if (!webSock){return;}

    // For websockets, simulate seeking behaviour
    if (M.getLive()){
      // live streams fast-forward to the live point
      stayLive = true;
      forwardTo = endTime();
      realTime = 0;
    }
    // No matter what, run the idle commands to print current time in the websocket
    handleWebsocketIdle();
    onIdle();
  }

  void HTTPOutput::handleWebsocketIdle(){
    if (!webSock && !wsCmdForce){return;}
    if (!parseData){return;}

    //Finish fast-forwarding if forwardTo time was reached
    if (forwardTo && targetTime() >= forwardTo){
      forwardTo = 0;
      uint64_t tTime = targetTime();
      if (target_rate == 0.0){
        realTime = 1000; // set playback speed to default
        maxSkipAhead = 0;//enable automatic rate control
      }else{
        stayLive = false;
        //Set new realTime speed
        realTime = 1000 / target_rate;
        maxSkipAhead = 1;//disable automatic rate control
      }
      resetTiming(tTime);
      JSON::Value r;
      r["type"] = "set_speed";
      r["data"]["play_rate_prev"] = "fast-forward";
      if (target_rate == 0.0){
        r["data"]["play_rate_curr"] = "auto";
      }else{
        r["data"]["play_rate_curr"] = target_rate;
      }
      onCommandSend(r.toString());
    }

    JSON::Value r;
    r["type"] = "on_time";
    r["data"]["current"] = targetTime();
    r["data"]["next"] = currentTime();
    r["data"]["begin"] = startTime();
    
    r["data"]["end"] = endTime();
    if (realTime == 0){
      r["data"]["play_rate_curr"] = "fast-forward";
    }else{
      if (target_rate == 0.0){
        r["data"]["play_rate_curr"] = "auto";
      }else{
        r["data"]["play_rate_curr"] = target_rate;
      }
    }
    uint64_t jitter = 0;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      r["data"]["tracks"].append((uint64_t)it->first);
      if (jitter < M.getMinKeepAway(it->first)){jitter = M.getMinKeepAway(it->first);}
    }
    r["data"]["jitter"] = jitter;
    if (M.getLive() && dataWaitTimeout < jitter*1.5){dataWaitTimeout = jitter*1.5;}
    if (capa.isMember("maxdelay") && capa["maxdelay"].asInt() < jitter*1.5){capa["maxdelay"] = jitter*1.5;}
    if (M.getLive()){
      if (M.getUTCOffset()){
        r["data"]["unixoffset"] = M.getUTCOffset();
      }else{
        r["data"]["unixoffset"] = M.getBootMsOffset() + (Util::unixMS() - Util::bootMS());
      }
    }else{
      if (M.getUTCOffset()){
        r["data"]["unixoffset"] = M.getUTCOffset();
      }
    }
    onCommandSend(r.toString());
  }

  bool HTTPOutput::possiblyReselectTracks(uint64_t seekTarget){
    // Remember the previous video track, if any.
    std::set<size_t> prevSelTracks;
    prevVidTrack = INVALID_TRACK_ID;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      prevSelTracks.insert(it->first);
      if (M.getType(it->first) == "video"){
        prevVidTrack = it->first;
      }
    }
    if (!selectDefaultTracks()) {
      prevVidTrack = INVALID_TRACK_ID;
      handleWebsocketIdle();
      onIdle();
      return false;
    }
    if (seekTarget != currentTime()){prevVidTrack = INVALID_TRACK_ID;}
    bool hasVideo = false;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      if (M.getType(it->first) == "video"){hasVideo = true;}
    }
    // Add the previous video track back, if we had one.
    if (prevVidTrack != INVALID_TRACK_ID && !userSelect.count(prevVidTrack) && hasVideo){
      userSelect[prevVidTrack].reload(streamName, prevVidTrack);
      seek(seekTarget);
      std::set<size_t> newSelTracks;
      newSelTracks.insert(prevVidTrack);
      for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
        if (M.getType(it->first) != "video"){
          newSelTracks.insert(it->first);
        }
      }
      if (prevSelTracks != newSelTracks){
        seek(seekTarget, true);
        realTime = 0;
        forwardTo = seekTarget;
        sendHeader();
        JSON::Value r;
        r["type"] = "set_speed";
        if (target_rate == 0.0){
          r["data"]["play_rate_prev"] = "auto";
        }else{
          r["data"]["play_rate_prev"] = target_rate;
        }
        r["data"]["play_rate_curr"] = "fast-forward";
        onCommandSend(r.toString());
      }
    }else{
      prevVidTrack = INVALID_TRACK_ID;
      seek(seekTarget, true);
      realTime = 0;
      forwardTo = seekTarget;
      sendHeader();
      JSON::Value r;
      r["type"] = "set_speed";
      if (target_rate == 0.0){
        r["data"]["play_rate_prev"] = "auto";
      }else{
        r["data"]["play_rate_prev"] = target_rate;
      }
      r["data"]["play_rate_curr"] = "fast-forward";
      onCommandSend(r.toString());
    }
    handleWebsocketIdle();
    onIdle();
    return true;
  }


  bool HTTPOutput::handleWebsocketSeek(const JSON::Value& command) {
    JSON::Value r;
    r["type"] = "seek";

    if (!command.isMember("seek_time") && !command.isMember("unix")){
      r["error"] = "seek_time missing";
      onCommandSend(r.toString());
      return false;
    }

    uint64_t seek_time = 0;
    if (command.isMember("seek_time")){
      seek_time = command["seek_time"].asInt();
    }
    if (command.isMember("unix")){
      int64_t uTime = command["unix"].asInt();
      // Relative time
      if (uTime < 946684800){
        seek_time = M.unixMsToPacketTime(Util::unixMS()+uTime);
      }else{
        seek_time = M.unixMsToPacketTime(uTime);
      }
      if (!seek_time){
        r["error"] = "unix time cannot be converted to stream timeline";
        onCommandSend(r.toString());
        return true;
      }
    }
    if (!parseData){
      parseData = true;
      selectDefaultTracks();
    }

    stayLive = (target_rate == 0.0) && (endTime() < seek_time + 5000);
    if (command.isMember("seek_time") && command["seek_time"].asStringRef() == "live"){stayLive = true;}
    if (stayLive){seek_time = endTime();}
    
    if (!seek(seek_time, true)) {
      r["error"] = "seek failed, continuing as-is";
      onCommandSend(r.toString());
      return false;
    }
    if (M.getLive()){r["data"]["live_point"] = stayLive;}
    if (target_rate == 0.0){
      r["data"]["play_rate_curr"] = "auto";
    }else{
      r["data"]["play_rate_curr"] = target_rate;
    }
    if (command.isMember("ff_to") || (seek_time >= 250 && currentTime() < seek_time - 250)){
      forwardTo = seek_time;
      if (command.isMember("ff_to") && command["ff_to"].asInt() > forwardTo){
        forwardTo = command["ff_to"].asInt();
      }
    }
    if (command.isMember("ff_add")) {
      if (!forwardTo) { forwardTo = seek_time; }
      forwardTo += command["ff_add"].asInt();
    }
    if (forwardTo) {
      if (forwardTo < currentTime()){
        resetTiming(forwardTo);
        forwardTo = 0;
      }else{
        realTime = 0;
        r["data"]["play_rate_curr"] = "fast-forward";
      }
      r["data"]["ff_to"] = forwardTo;
    }
    r["data"]["pos"] = currentTime();
    onCommandSend(r.toString());
    handleWebsocketIdle();
    onIdle();
    return true;
  }

  void HTTPOutput::sendErrorResponse(const std::string & code, const std::string & message) {
    H.SetHeader("Content-Type", "text/plain; charset=utf-8");
    H.SetHeader("Cache-Control", "no-store");
    H.SetBody(message + "\n");
    H.SendResponse(code, message, myConn);
  }

  /// Default HTTP handler.
  /// Only takes care of OPTIONS and HEAD, saving the original request, and calling respondHTTP
  void HTTPOutput::onHTTP(){
    const HTTP::Parser reqH = H;
    bool headersOnly = (reqH.method == "OPTIONS" || reqH.method == "HEAD");
    H.Clean();
    respondHTTP(reqH, headersOnly);
  }

  /// Default implementation of preHTTP simply calls selectDefaultTracks.
  void HTTPOutput::preHTTP(){
    meta.removeLimiter();
    selectDefaultTracks();
  }

  /// Sets common HTTP headers. Virtual, so child classes can/will implement further behaviour if needed.
  /// Child classes are suggested to call the parent implementation and then add their own logic afterwards.
  void HTTPOutput::respondHTTP(const HTTP::Parser & req, bool headersOnly){
    //We generally want the CORS headers to be set for all responses
    H.setCORSHeaders();
    H.SetHeader("Server", APPIDENT);
    if (tkn.size()){
      if (Comms::tknMode & 0x08){
        std::stringstream cookieHeader;
        cookieHeader << "tkn=" << tkn << "; Max-Age=" << SESS_TIMEOUT;
        H.SetHeader("Set-Cookie", cookieHeader.str());
      }
    }
    //Set attachment header to force download, if applicable
    if (req.GetVar("dl").size()){
      //If we want to download, and the string contains a dot, use as-is.
      std::string dl = req.GetVar("dl");
      //Without a dot, we use the last segment of the bare URL
      if (dl.find('.') == std::string::npos){
        dl = HTTP::URL(req.url).getFilePath();
        size_t lSlash = dl.rfind('/');
        if (lSlash != std::string::npos){dl = dl.substr(lSlash+1);}
      }
      H.SetHeader("Content-Disposition", "attachment; filename=" + Encodings::URL::encode(dl) + ";");
      //Force max download speed when downloading
      realTime = 0;
    }
    //If there is a method defined, and the first method has a type with two slashes in it,
    //assume the last two sections are the content type.
    if (capa.isMember("methods") && capa["methods"].isArray() && capa["methods"].size() && capa["methods"][0u].isMember("type")){
      const std::string & cType = capa["methods"][0u]["type"].asStringRef();
      size_t fSlash = cType.find('/');
      if (fSlash != std::string::npos && cType.rfind('/') != fSlash){
        H.SetHeader("Content-Type", cType.substr(fSlash+1));
      }
    }
  }

  ///\brief Handles requests by starting a corresponding output process.
  ///\param connector The type of connector to be invoked.
  void HTTPOutput::reConnector(std::string &connector){
    // Clear tkn in order to deal with reverse proxies
    tkn = "";
    JSON::Value capa;
    JSON::Value cnf; // properties of protocol

    {
      Util::DTSCShmReader rProto(SHM_PROTO);
      DTSC::Scan prots = rProto.getScan();
      unsigned int prots_ctr = prots.getSize();

      if (connector == "HTTP" || connector == "HTTP.exe"){
        // restore from values in the environment, regardless of configured settings
        if (getenv("MIST_HTTP_nostreamtext")) { cnf["nostreamtext"] = getenv("MIST_HTTP_nostreamtext"); }
        if (getenv("MIST_HTTP_pubaddr")) { cnf["pubaddr"].fromString(getenv("MIST_HTTP_pubaddr")); }
      }else{
        int id = -1;
        // find connector in config
        for (unsigned int i = 0; i < prots_ctr; ++i){
          if (prots.getIndice(i).getMember("connector").asString() == connector){
            id = i;
            break; // pick the first protocol in the list that matches the connector
          }
        }
        if (id == -1){
          connector = connector + ".exe";
          for (unsigned int i = 0; i < prots_ctr; ++i){
            if (prots.getIndice(i).getMember("connector").asString() == connector){
              id = i;
              break; // pick the first protocol in the list that matches the connector
            }
          }
        }
        if (id == -1) {
          connector = connector.substr(0, connector.size() - 4);
          ERROR_MSG("No configuration found for: %s", connector.c_str());
          return;
        }
        // read options from found connector
        cnf = prots.getIndice(id).asJSON();
      }

      HIGH_MSG("Configuration found for: %s", connector.c_str());
      capa = Util::DTSCShmReader(SHM_CAPA).getMember("connectors").getMember(connector).asJSON();
    }
    // build arguments for starting output process
    std::deque<std::string> args;
    args.push_back(Util::getMyPath() + "MistOut" + connector);
    std::string trueHostStr = Output::getConnectedHost();
    if (!trueHostStr.size()) { trueHostStr = "PIPE"; }
    args.push_back("--ip");
    args.push_back(trueHostStr);
    myConn.Received().remove(bodyData, myConn.Received().bytes());
    H.body.assign(bodyData, bodyData.size());
    std::string handover;
    const int handoverFd = writeHandover(streamName, H.BuildRequest(), handover);
    if (handoverFd < 0) {
      FAIL_MSG("Could not store the request for %s: %s", connector.c_str(), strerror(errno));
      return;
    }
    args.push_back("--prequest");
    args.push_back(handover);
    // set the debug level if non-default
    if (Util::printDebugLevel != DEBUG){
      args.push_back("--debug");
      args.push_back(std::to_string(Util::printDebugLevel));
    }
    Util::optionsToArguments(cnf, capa, args);
    std::vector<char *> argv = Util::dequeToArgv(args);

    /// start new/better process, which is the only one that gets the handover file
    fcntl(handoverFd, F_SETFD, 0);
    execv(argv[0], argv.data());
    const int error = errno;
    close(handoverFd);
    FAIL_MSG("Could not start %s: %s", connector.c_str(), strerror(error));
  }

  std::string HTTPOutput::getConnectedHost(){
    if (fwdHostStr.size()){return fwdHostStr;}
    return Output::getConnectedHost();
  }

  std::string HTTPOutput::getConnectedBinHost(){
    if (fwdHostBin.size()){return fwdHostBin;}
    return Output::getConnectedBinHost();
  }

  bool HTTPOutput::isTrustedProxy(const std::string &ip){
    static std::set<std::string> trustedProxies;
    if (!trustedProxies.size()){
      trustedProxies.insert("localhost");

      IPC::sharedPage rPage(SHM_PROXY, 0, false, false);
      const std::set<std::string> configured = Util::readTrustedProxyList(rPage);
      trustedProxies.insert(configured.begin(), configured.end());
    }
    std::string binIp = Socket::getBinForms(ip);
    for (std::set<std::string>::iterator it = trustedProxies.begin(); it != trustedProxies.end(); ++it){
      if (Socket::isBinAddress(binIp, *it)){return true;}
    }
    return false;
  }

  /// Parses a "Range: " header, setting byteStart and byteEnd.
  /// Assumes byteStart and byteEnd are initialized to their minimum respectively maximum values
  /// when the function is called. On error, byteEnd is set to zero and the function return false.
  bool HTTPOutput::parseRange(std::string header, uint64_t &byteStart, uint64_t &byteEnd){
    if (!parseSingleByteRange(header, byteStart, byteEnd)) {
      WARN_MSG("Invalid range header: %s", header.c_str());
      return false;
    }
    MEDIUM_MSG("Range request: %" PRIu64 "-%" PRIu64 " (%s)", byteStart, byteEnd, header.c_str());
    return true;
  }

}// namespace Mist
