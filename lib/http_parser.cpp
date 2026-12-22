/// \file http_parser.cpp
/// Holds all code for the HTTP namespace.

#include "http_parser.h"

#include "auth.h"
#include "defines.h"
#include "encode.h"
#include "json.h"
#include "timing.h"
#include "url.h"
#include "util.h"

#include <iomanip>
#include <limits>
#include <sstream>
#include <strings.h>

// Content-Length describes file metadata too; parsing it must neither narrow to int nor allocate its body.
bool HTTP::parseContentLength(const std::string & value, size_t & result) {
  if (value.empty()) { return false; }
  size_t parsed = 0;
  for (char c : value) {
    if (c < '0' || c > '9') { return false; }
    const size_t digit = static_cast<size_t>(c - '0');
    if (parsed > (std::numeric_limits<size_t>::max() - digit) / 10) { return false; }
    parsed = parsed * 10 + digit;
  }
  result = parsed;
  return true;
}

/// This constructor creates an empty HTTP::Parser, ready for use for either reading or writing.
/// All this constructor does is call HTTP::Parser::Clean().
HTTP::Parser::Parser(){
  headerOnly = false;
  bodyCallback = 0;
  Clean();
  std::stringstream nStr;
  nStr << std::hex << std::setw(16) << std::setfill('0') << (uint64_t)(Util::bootMS());
  cnonce = nStr.str();
}

/// Completely re-initializes the HTTP::Parser, leaving it ready for either reading or writing
/// usage.
void HTTP::Parser::Clean(){
  CleanPreserveHeaders();
  headers.clear();
}

/// Completely re-initializes the HTTP::Parser, leaving it ready for either reading or writing
/// usage.
void HTTP::Parser::CleanPreserveHeaders(){
  parseFailed = false;
  seenHeaders = false;
  seenReq = false;
  possiblyComplete = false;
  isResponse = false;
  responseKeepAlive = false;
  responseBodyAllowed = true;
  responseContentLengthAllowed = true;
  getChunks = false;
  sendingChunks = false;
  doingChunk = 0;
  bufferChunks = false;
  method = "GET";
  url = "/";
  urlEncoded = false;
  protocol = "HTTP/1.1";
  body.clear();
  length = 0;
  knownLength = false;
  vars.clear();
}

/// Local-only helper function for use in auth()
/// Returns the string contents of the given val from list
static std::string findValIn(const std::string &list, const std::string &val){
  size_t pos = list.find(val + "=");
  if (pos == std::string::npos){return "";}
  pos += val.size() + 1;
  if (pos >= list.size()){return "";}
  size_t ePos;
  if (list[pos] == '"'){
    ++pos;
    ePos = list.find('"', pos);
    if (ePos == std::string::npos){return "";}
  }else{
    ePos = list.find(',', pos);
  }
  return list.substr(pos, ePos - pos);
}

/// Attempts to send an authentication header with the given name and password. Uses authReq as
/// WWW-Authenticate header.
void HTTP::Parser::auth(const std::string &user, const std::string &pass,
                        const std::string &authReq, const std::string &headerName){
  size_t space = authReq.find(' ');
  if (space == std::string::npos || !user.size() || !pass.size()){
    FAIL_MSG("No authentication possible");
    return;
  }
  std::string meth = authReq.substr(0, space);
  Util::stringToLower(meth);
  if (meth == "basic"){
    SetHeader(headerName, "Basic " + Encodings::Base64::encode(user + ":" + pass));
    return;
  }
  if (meth == "digest"){
    std::string realm = findValIn(authReq, "realm"), nonce = findValIn(authReq, "nonce"),
                opaque = findValIn(authReq, "opaque"), qop = findValIn(authReq, "qop"),
                algo = findValIn(authReq, "algorithm");
    std::string A1 = Secure::md5(user + ":" + realm + ":" + pass);
    if (algo.size() && algo != "MD5"){
      FAIL_MSG("Authorization algorithm %s not implemented", algo.c_str());
      return;
    }
    std::string urlPart;
    if (url.find("://") != std::string::npos && url.substr(0, 4) != "rtsp"){
      HTTP::URL tmpUrl(url);
      urlPart = "/" + tmpUrl.path;
    }else{
      urlPart = url;
    }
    std::string A2 = Secure::md5(method + ":" + urlPart);
    std::string response;
    static uint32_t nc = 0;
    std::string ncStr;
    if (qop.size()){
      ++nc;
      std::stringstream nHex;
      nHex << std::hex << std::setw(8) << std::setfill('0') << nc;
      ncStr = nHex.str();
      response = Secure::md5(A1 + ":" + nonce + ":" + ncStr + ":" + cnonce + ":auth:" + A2);
    }else{
      response = Secure::md5(A1 + ":" + nonce + ":" + A2);
    }
    std::stringstream rep;
    // username | realm | nonce | digest-uri | response | [ algorithm ] | [cnonce] | [opaque] |
    // [message-qop] | [nonce-count]
    rep << "Digest username=\"" << user << "\", realm=\"" << realm << "\", nonce=\"" << nonce
        << "\", uri=\"" << urlPart << "\", response=\"" << response << "\"";
    if (algo.size()) { rep << ", algorithm=" + algo; }
    if (qop.size()){rep << ", cnonce=\"" << cnonce << "\"";}
    if (opaque.size()){rep << ", opaque=\"" << opaque << "\"";}
    if (qop.size()){rep << ", qop=auth, nc=" << ncStr;}
    SetHeader(headerName, rep.str());
    return;
  }
  FAIL_MSG("No authentication possible, unimplemented method '%s'", meth.c_str());
}

/// Sets the neccesary headers to allow Cross Origin Resource Sharing with all domains.
void HTTP::Parser::setCORSHeaders(){
  SetHeader("Access-Control-Allow-Origin", "*");
  SetHeader("Access-Control-Allow-Credentials", "true");
  SetHeader("Access-Control-Expose-Headers", "*");
  SetHeader("Access-Control-Max-Age", "600");
  SetHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS, HEAD");
  SetHeader("Access-Control-Allow-Headers", "*");
  SetHeader("Access-Control-Request-Method", "GET");
  SetHeader("Access-Control-Request-Headers", "*");
  SetHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  SetHeader("Pragma", "no-cache");
  SetHeader("Expires", "0");
}

/// Percent-encodes the path part of a request target and keeps an existing query
/// string as the caller composed it: callers such as HTTP::Downloader already append
/// pre-encoded arguments after the '?', so encoding the whole string would turn the
/// separator into %3f and double-encode every value.
static std::string encodeRequestTarget(const std::string & url) {
  size_t qmark = url.find('?');
  if (qmark == std::string::npos) { return Encodings::URL::encode(url, "/:=@[]"); }
  return Encodings::URL::encode(url.substr(0, qmark), "/:=@[]") + url.substr(qmark);
}

static bool isControl(const char c) {
  return (unsigned char)c < 0x20 || (unsigned char)c == 0x7f;
}

bool HTTP::breaksRequestLine(const std::string & text) {
  for (const char c : text) {
    if (c == ' ' || isControl(c)) { return true; }
  }
  return false;
}

std::string HTTP::encodeTargetBreaks(const std::string & target) {
  if (!breaksRequestLine(target)) { return target; }
  std::string out;
  for (const char c : target) {
    if (c == ' ' || isControl(c)) {
      out += "%" + Encodings::Hex::chr(c);
    } else {
      out += c;
    }
  }
  return out;
}

/// The request target as sent on the wire: percent-encoded exactly once.
static std::string requestTarget(const std::string & url, bool urlEncoded) {
  return HTTP::encodeTargetBreaks(urlEncoded ? url : encodeRequestTarget(url));
}

/// The part of a method or protocol that can stand in a request line: all of it up to a space or
/// control character.
static std::string requestToken(const std::string & text) {
  size_t end = 0;
  while (end < text.size() && text[end] != ' ' && !isControl(text[end])) { ++end; }
  return text.substr(0, end);
}

/// The request line, including its line end.
static std::string requestLine(const std::string & method, const std::string & target, const std::string & protocol) {
  return requestToken(method) + " " + target + " " + requestToken(protocol) + "\r\n";
}

/// The line of one header, including its line end, or nothing for a header that is not sent: one
/// without a value, or with a name that no header can have. A control character in the value
/// becomes a space, as RFC 9110 section 5.5 asks of line breaks and zero bytes; tabs stay.
static std::string headerLine(const std::string & name, const std::string & value) {
  if (!name.size() || !value.size()) { return ""; }
  if (HTTP::breaksRequestLine(name) || name.find(':') != std::string::npos) { return ""; }
  std::string line = name + ": " + value;
  for (size_t i = name.size() + 2; i < line.size(); ++i) {
    if (line[i] != '\t' && isControl(line[i])) { line[i] = ' '; }
  }
  return line + "\r\n";
}

/// Returns a string containing a valid HTTP 1.0 or 1.1 request, ready for sending.
/// The request is build from internal variables set before this call is made.
/// To be precise, method, url, protocol, headers and body are used.
/// \return A string containing a valid HTTP 1.0 or 1.1 request, ready for sending.
std::string &HTTP::Parser::BuildRequest(){
  /// \todo Include POST variable handling for vars?
  std::map<std::string, std::string>::iterator it;
  if (protocol.size() < 5 || protocol[4] != '/'){protocol = "HTTP/1.0";}
  const std::string target = requestTarget(url, urlEncoded);
  if (!(method == "POST" && GetHeader("Content-Type") == "application/x-www-form-urlencoded") && vars.size() && url.find('?') == std::string::npos){
    builder = requestLine(method, target + allVars(), protocol);
  }else{
    builder = requestLine(method, target, protocol);
  }
  for (it = headers.begin(); it != headers.end(); it++) { builder += headerLine(it->first, it->second); }
  builder += "\r\n" + body;
  return builder;
}

/// Creates and sends a valid HTTP 1.0 or 1.1 request.
/// The request is build from internal variables set before this call is made.
/// To be precise, method, url, protocol, headers and body are used.
void HTTP::Parser::SendRequest(Socket::Connection &conn, const std::string &reqbody, bool allAtOnce){
  sendRequest(conn, reqbody.data(), reqbody.size(), allAtOnce);
}

void HTTP::Parser::sendRequest(Socket::Connection &conn, const void *reqbody,
                               const size_t reqbodyLen, bool allAtOnce){
  /// \todo Include GET/POST variable parsing?
  if (allAtOnce){
    /// \TODO Make this less duplicated / more pretty.

    std::map<std::string, std::string>::iterator it;
    if (protocol.size() < 5 || protocol[4] != '/'){protocol = "HTTP/1.0";}
    if (!(method == "POST" && GetHeader("Content-Type") == "application/x-www-form-urlencoded") && vars.size() && url.find('?') == std::string::npos){
      builder = requestLine(method, requestTarget(url, urlEncoded) + allVars(), protocol);
    }else{
      builder = requestLine(method, requestTarget(url, urlEncoded), protocol);
    }
    if (reqbodyLen){SetHeader("Content-Length", reqbodyLen);}
    for (it = headers.begin(); it != headers.end(); it++) { builder += headerLine(it->first, it->second); }
    builder += "\r\n";
    if (reqbodyLen){
      if (reqbody){builder += std::string((char *)reqbody, reqbodyLen);}
    }else{
      builder += body;
    }
    conn.SendNow(builder);
    return;
  }
  std::map<std::string, std::string>::iterator it;
  if (protocol.size() < 5 || protocol[4] != '/'){protocol = "HTTP/1.0";}
  if (!(method == "POST" && GetHeader("Content-Type") == "application/x-www-form-urlencoded") && vars.size() &&
      url.find('?') == std::string::npos) {
    builder = requestLine(method, requestTarget(url, urlEncoded) + allVars(), protocol);
  } else {
    builder = requestLine(method, requestTarget(url, urlEncoded), protocol);
  }
  conn.SendNow(builder);
  if (reqbodyLen){SetHeader("Content-Length", reqbodyLen);}
  for (it = headers.begin(); it != headers.end(); it++){
    builder = headerLine(it->first, it->second);
    if (builder.size()) { conn.SendNow(builder); }
  }
  conn.SendNow("\r\n", 2);

  sendingChunks = (headers.count("Transfer-Encoding") && headers["Transfer-Encoding"] == "chunked");

  if (reqbodyLen) {
    if (reqbody) { Chunkify((char *)reqbody, reqbodyLen, conn); }
  } else {
    if (body.size()) { Chunkify(body, conn); }
  }
  if (sendingChunks && (reqbodyLen || body.size())) { Chunkify(0, 0, conn); }
}

/// Returns a string containing a valid HTTP 1.0 or 1.1 response, ready for sending.
/// The response is partly build from internal variables set before this call is made.
/// To be precise, protocol, headers and body are used.
/// \param code The HTTP response code. Usually you want 200.
/// \param message The HTTP response message. Usually you want "OK".
/// \return A string containing a valid HTTP 1.0 or 1.1 response, ready for sending.
std::string &HTTP::Parser::BuildResponse(std::string code, std::string message){
  /// \todo Include GET/POST variable parsing?
  std::map<std::string, std::string>::iterator it;
  if (protocol.size() < 5 || protocol[4] != '/'){protocol = "HTTP/1.0";}
  builder = protocol + " " + code + " " + message + "\r\n";
  for (it = headers.begin(); it != headers.end(); it++) { builder += headerLine(it->first, it->second); }
  builder += "\r\n";
  builder += body;
  return builder;
}

/// Returns a string containing a valid HTTP 1.0 or 1.1 response, ready for sending.
/// The response is partly build from internal variables set before this call is made.
/// To be precise, protocol, headers and body are used.
/// \return A string containing a valid HTTP 1.0 or 1.1 response, ready for sending.
/// This function calls this->BuildResponse(this->method,this->url)
std::string &HTTP::Parser::BuildResponse(){
  return BuildResponse(method, url);
}

/// Creates and sends a valid HTTP 1.0 or 1.1 response.
/// The response is partly build from internal variables set before this call is made.
/// To be precise, protocol, headers and body are used.
/// This call will attempt to buffer as little as possible and block until the whole request is
/// sent. \param code The HTTP response code. Usually you want 200. \param message The HTTP response
/// message. Usually you want "OK". \param conn The Socket::Connection to send the response over.
void HTTP::Parser::SendResponse(std::string code, std::string message, Socket::Connection &conn){
  /// \todo Include GET/POST variable parsing?
  std::map<std::string, std::string>::iterator it;
  if (protocol.size() < 5 || protocol[4] != '/'){protocol = "HTTP/1.0";}
  builder = protocol + " " + code + " " + message + "\r\n";
  conn.SendNow(builder);
  for (it = headers.begin(); it != headers.end(); it++){
    builder = headerLine(it->first, it->second);
    if (builder.size()) { conn.SendNow(builder); }
  }
  conn.SendNow("\r\n", 2);
  conn.SendNow(body);
}

/// Creates and sends a valid HTTP 1.0 or 1.1 response, based on the given request.
/// The headers must be set before this call is made.
/// This call sets up chunked transfer encoding if the request was protocol HTTP/1.1, otherwise uses
/// a zero-content-length HTTP/1.0 response. \param code The HTTP response code. Usually you want
/// 200. \param message The HTTP response message. Usually you want "OK". \param request The HTTP
/// request to respond to. \param conn The connection to send over.
void HTTP::Parser::StartResponse(std::string code, std::string message, const HTTP::Parser &request,
                                 Socket::Connection &conn, bool bufferAllChunks){
  std::string prot = request.protocol;
  const std::string requestConnection = request.GetHeader("Connection");
  const std::string responseConnection = GetHeader("Connection");
  const bool requestKeepAlive = request.protocol == "HTTP/1.1"
                                    ? strcasecmp(requestConnection.c_str(), "close") != 0
                                    : strcasecmp(requestConnection.c_str(), "keep-alive") == 0;
  const bool connectionAllowsPersistence =
      requestKeepAlive && strcasecmp(responseConnection.c_str(), "close") != 0;
  const unsigned int status = strtoul(code.c_str(), 0, 10);
  const bool responseToHead = request.method == "HEAD";
  const bool statusForbidsBody = (status >= 100 && status < 200) || status == 204 || status == 304;
  const bool connectTunnel = request.method == "CONNECT" && status >= 200 && status < 300;
  const bool bodyAllowed = !responseToHead && !statusForbidsBody && !connectTunnel;
  const bool contentLengthAllowed =
      !(status >= 100 && status < 200) && status != 204 && !connectTunnel;
  const bool willSendChunks = bodyAllowed && !bufferAllChunks && request.protocol == "HTTP/1.1" &&
                              connectionAllowsPersistence;
  CleanPreserveHeaders();
  sendingChunks = willSendChunks;
  responseKeepAlive = connectionAllowsPersistence;
  responseBodyAllowed = bodyAllowed;
  responseContentLengthAllowed = contentLengthAllowed;
  // Parsed responses already store their status in url/method. Reuse those fields while building
  // a buffered response rather than growing every Parser instance with duplicate strings.
  url = code;
  method = message;
  protocol = prot;
  if (sendingChunks){
    SetHeader("Transfer-Encoding", "chunked");
    //Chunked encoding does not allow a Content-Length, so convert to Content-Range instead
    if (headers.count("Content-Length")){
      size_t len = 0;
      if (parseContentLength(headers["Content-Length"], len) && len && !headers.count("Content-Range")) {
        std::stringstream rangeReply;
        rangeReply << "bytes 0-" << (len-1) << "/" << len;
        SetHeader("Content-Range", rangeReply.str());
      }
      headers.erase("Content-Length");
    }
  }else{
    clearHeader("Transfer-Encoding");
    if (!contentLengthAllowed) { clearHeader("Content-Length"); }
    const bool hasResponseLength = !bodyAllowed || hasHeader("Content-Length") || bufferAllChunks;
    responseKeepAlive = responseKeepAlive && hasResponseLength;
    if (!responseKeepAlive){
      SetHeader("Connection", "close");
    }else if (request.protocol == "HTTP/1.0"){
      SetHeader("Connection", "keep-alive");
    }
  }
  bufferChunks = bufferAllChunks;
  if (!bufferAllChunks){SendResponse(code, message, conn);}
}

/// Creates and sends a valid HTTP 1.0 or 1.1 response, based on the given request.
/// The headers must be set before this call is made.
/// This call sets up chunked transfer encoding if the request was protocol HTTP/1.1, otherwise uses
/// a zero-content-length HTTP/1.0 response. This call simply calls StartResponse("200", "OK",
/// request, conn) \param request The HTTP request to respond to. \param conn The connection to send
/// over.
void HTTP::Parser::StartResponse(const HTTP::Parser & request, Socket::Connection & conn, bool bufferAllChunks) {
  StartResponse("200", "OK", request, conn, bufferAllChunks);
}

/// After receiving a header with this object, and after a call with SendResponse/SendRequest with
/// this object, this function call will:
/// - Retrieve all the body from the 'from' Socket::Connection.
/// - Forward those contents as-is to the 'to' Socket::Connection.
/// It blocks until completed or either of the connections reaches an error state.
void HTTP::Parser::Proxy(Socket::Connection &from, Socket::Connection &to){
  if (getChunks){
    unsigned int proxyingChunk = 0;
    while (to.connected() && from.connected()){
      if ((from.Received().size() && (from.Received().size() > 1 || *(from.Received().get().rbegin()) == '\n')) ||
          from.spool()){
        if (proxyingChunk){
          while (proxyingChunk && from.Received().size()){
            unsigned int toappend = from.Received().get().size();
            if (toappend > proxyingChunk){
              toappend = proxyingChunk;
              to.SendNow(from.Received().get().c_str(), toappend);
              from.Received().get().erase(0, toappend);
            }else{
              to.SendNow(from.Received().get());
              from.Received().get().clear();
            }
            proxyingChunk -= toappend;
          }
        }else{
          // Make sure the received data ends in a newline (\n).
          if (*(from.Received().get().rbegin()) != '\n'){
            if (from.Received().size() > 1){
              // make a copy of the first part
              std::string tmp = from.Received().get();
              // clear the first part, wiping it from the partlist
              from.Received().get().clear();
              from.Received().size();
              // take the now first (was second) part, insert the stored part in front of it
              from.Received().get().insert(0, tmp);
            }else{
              Util::sleep(100);
            }
            if (*(from.Received().get().rbegin()) != '\n'){continue;}
          }
          // forward the size and any empty lines
          to.SendNow(from.Received().get());

          std::string tmpA = from.Received().get().substr(0, from.Received().get().size() - 1);
          while (tmpA.find('\r') != std::string::npos){tmpA.erase(tmpA.find('\r'));}
          unsigned int chunkLen = 0;
          if (!tmpA.empty()){
            for (unsigned int i = 0; i < tmpA.size(); ++i){
              chunkLen = (chunkLen << 4) | Encodings::Hex::ord(tmpA[i]);
            }
            if (chunkLen == 0){
              getChunks = false;
              to.SendNow("\r\n", 2);
              return;
            }
            proxyingChunk = chunkLen;
          }
          from.Received().get().clear();
        }
      }else{
        Util::sleep(100);
      }
    }
  }else{
    unsigned int bodyLen = length;
    while (bodyLen > 0 && to.connected() && from.connected()){
      if (from.Received().size() || from.spool()){
        if (from.Received().get().size() <= bodyLen){
          to.SendNow(from.Received().get());
          bodyLen -= from.Received().get().size();
          from.Received().get().clear();
        }else{
          to.SendNow(from.Received().get().c_str(), bodyLen);
          from.Received().get().erase(0, bodyLen);
          bodyLen = 0;
        }
      }else{
        Util::sleep(100);
      }
    }
  }
}

/// Trims any whitespace at the front or back of the string.
/// Used when getting/setting headers.
/// \param s The string to trim. The string itself will be changed, not returned.
void HTTP::Parser::Trim(std::string &s){
  size_t startpos = s.find_first_not_of(" \t");
  size_t endpos = s.find_last_not_of(" \t");
  if ((std::string::npos == startpos) || (std::string::npos == endpos)){
    s = "";
  }else{
    s = s.substr(startpos, endpos - startpos + 1);
  }
}

/// Function that sets the body of a response or request, along with the correct Content-Length
/// header. \param s The string to set the body to.
void HTTP::Parser::SetBody(std::string s){
  body = s;
  SetHeader("Content-Length", s.length());
}

/// Function that sets the body of a response or request, along with the correct Content-Length
/// header. \param buffer The buffer data to set the body to. \param len Length of the buffer data.
void HTTP::Parser::SetBody(const char *buffer, int len){
  body = "";
  body.append(buffer, len);
  SetHeader("Content-Length", len);
}

/// Returns header i, if set.
std::string HTTP::Parser::getUrl() const{
  if (url.find('?') != std::string::npos){
    return url.substr(0, url.find('?'));
  }else{
    return url;
  }
}

/// Returns header i, if set.
const std::string &HTTP::Parser::GetHeader(const std::string &i) const{
  if (headers.count(i)){return headers.at(i);}
  for (std::map<std::string, std::string>::const_iterator it = headers.begin(); it != headers.end(); ++it){
    if (it->first.length() != i.length()){continue;}
    if (strncasecmp(it->first.c_str(), i.c_str(), i.length()) == 0){return it->second;}
  }
  // Return empty string if not found
  static const std::string empty;
  return empty;
}

/// Returns the RFC 6750 bearer token from the Authorization header, or an empty string when the
/// header does not use the Bearer authentication scheme.
std::string HTTP::Parser::getBearerToken() const {
  const std::string & auth = GetHeader("Authorization");
  if (auth.size() <= 7 || auth.compare(0, 7, "Bearer ")) { return ""; }
  return auth.substr(7);
}

/// Returns header i, if set.
bool HTTP::Parser::hasHeader(const std::string &i) const{
  if (headers.count(i)){return true;}
  for (std::map<std::string, std::string>::const_iterator it = headers.begin(); it != headers.end(); ++it){
    if (it->first.length() != i.length()){continue;}
    if (strncasecmp(it->first.c_str(), i.c_str(), i.length()) == 0){return true;}
  }
  return false;
}

/// Returns POST variable i, if set.
const std::string &HTTP::Parser::GetVar(const std::string &i) const{
  if (vars.count(i)){
    return vars.at(i);
  }else{
    static const std::string empty;
    return empty;
  }
}

std::string HTTP::Parser::allVars() const{
  return argStr(vars);
}

/// Sets header i to string value v.
void HTTP::Parser::SetHeader(std::string i, std::string v){
  Trim(i);
  Trim(v);
  headers[i] = v;
}

void HTTP::Parser::clearHeader(const std::string &i){
  headers.erase(i);
}

/// Sets header i to integer value v.
void HTTP::Parser::SetHeader(std::string i, long long v){
  Trim(i);
  char val[23]; // ints are never bigger than 22 chars as decimal
  sprintf(val, "%lld", v);
  headers[i] = val;
}

/// Sets POST variable i to string value v.
void HTTP::Parser::SetVar(std::string i, std::string v){
  Trim(i);
  Trim(v);
  // only set if there is actually a key
  if (!i.empty()){vars[i] = v;}
}

/// Attempt to read a whole HTTP request or response from a Socket::Connection.
/// If a whole request could be read, it is removed from the front of the socket buffer and true
/// returned. If not, as much as can be interpreted is removed and false returned. \param conn The
/// socket to read from. \return True if a whole request or response was read, false otherwise.
bool HTTP::Parser::Read(Socket::Connection & conn, std::function<void(const char *, size_t)> onData) {
  if (parseFailed) {
    conn.close();
    return false;
  }
  // In this case, we might have a broken connection and need to check if we're done
  if (!conn.Received().size()){
    const bool complete = parse(conn.Received().get(), onData);
    if (parseFailed) {
      conn.close();
      return false;
    }
    return complete && (headerOnly || !possiblyComplete || !conn || !JSON::Value(url).asInt());
  }
  while (conn.Received().size()){
    // Make sure the received data ends in a newline (\n).
    while ((!seenHeaders || (getChunks && !doingChunk)) && conn.Received().get().size() &&
           *(conn.Received().get().rbegin()) != '\n'){
      if (conn.Received().size() > 1){
        // make a copy of the first part
        std::string tmp = conn.Received().get();
        // clear the first part, wiping it from the partlist
        conn.Received().get().clear();
        conn.Received().size();
        // take the now first (was second) part, insert the stored part in front of it
        conn.Received().get().insert(0, tmp);
      }else{
        return false;
      }
    }

    // A reply whose body length is unknown ends with its connection, unless only its headers are read.
    const bool complete = parse(conn.Received().get(), onData);
    if (parseFailed) {
      conn.close();
      return false;
    }
    if (complete && (headerOnly || !possiblyComplete || !conn || !JSON::Value(url).asInt())) { return true; }
  }
  return false;
} // HTTPReader::Read

/// Attempt to read a whole HTTP request or response from a std::string buffer.
/// If a whole request could be read, it is removed from the front of the given buffer and true
/// returned. If not, as much as can be interpreted is removed and false returned. \param strbuf The
/// buffer to read from. \return True if a whole request or response was read, false otherwise.
bool HTTP::Parser::Read(std::string &strbuf){
  return parse(strbuf);
}// HTTPReader::Read

/// Checks download completion percentage.
/// Returns zero if that doesn't make sense at the time or cannot be determined.
uint8_t HTTP::Parser::getPercentage() const{
  if (!seenHeaders || length < 1){return 0;}
  return (currentLength * 100) / length;
}

/// Attempt to read a whole HTTP response or request from a data buffer.
/// If succesful, fills its own fields with the proper data and removes the response/request
/// from the data buffer.
/// \param HTTPbuffer The data buffer to read from.
/// \return True on success, false otherwise.
bool HTTP::Parser::parse(std::string & HTTPbuffer, std::function<void(const char *, size_t)> onData) {
  if (parseFailed) { return false; }
  size_t f;
  std::string tmpA, tmpB, tmpC;
  /// \todo Make this not resize HTTPbuffer in parts, but read all at once and then remove the
  /// entire request, like doxygen claims it does?
  while (!HTTPbuffer.empty()){
    if (!seenHeaders){
      f = HTTPbuffer.find('\n');
      if (f == std::string::npos) return false;
      tmpA = HTTPbuffer.substr(0, f);
      if (f + 1 == HTTPbuffer.size()){
        HTTPbuffer.clear();
      }else{
        HTTPbuffer.erase(0, f + 1);
      }
      while (tmpA.find('\r') != std::string::npos){tmpA.erase(tmpA.find('\r'));}
      if (!seenReq){
        seenReq = true;
        f = tmpA.find(' ');
        if (f != std::string::npos){
          isResponse = tmpA.substr(0, 4) == "HTTP";
          if (isResponse) {
            protocol = tmpA.substr(0, f);
            tmpA.erase(0, f + 1);
            f = tmpA.find(' ');
            if (f != std::string::npos){
              url = tmpA.substr(0, f);
              tmpA.erase(0, f + 1);
              method = tmpA;
              if (url.find('?') != std::string::npos){
                parseVars(url.substr(url.find('?') + 1), vars); // parse GET variables
                url.erase(url.find('?'));
              }
              url = Encodings::URL::decode(url);
            }else{
              seenReq = false;
            }
          }else{
            method = tmpA.substr(0, f);
            tmpA.erase(0, f + 1);
            f = tmpA.find(' ');
            if (f != std::string::npos){
              url = tmpA.substr(0, f);
              tmpA.erase(0, f + 1);
              protocol = tmpA;
              if (url.find('?') != std::string::npos){
                parseVars(url.substr(url.find('?') + 1), vars); // parse GET variables
                url.erase(url.find('?'));
              }
              url = Encodings::URL::decode(url);
            }else{
              seenReq = false;
            }
          }
        }else{
          seenReq = false;
        }
      }else{
        if (tmpA.size() == 0){
          seenHeaders = true;
          currentLength = 0;
          body.clear();
          knownLength = false;
          length = 0;
          if (hasHeader("Content-Length")) {
            if (!parseContentLength(GetHeader("Content-Length"), length)) {
              parseFailed = true;
              HTTPbuffer.clear();
              return false;
            }
            knownLength = true;
          }
          if (GetHeader("Transfer-Encoding") == "chunked"){
            getChunks = true;
            doingChunk = 0;
          }
        }else{
          f = tmpA.find(':');
          if (f == std::string::npos) continue;
          tmpB = tmpA.substr(0, f);
          tmpC = tmpA.substr(f + 1);
          SetHeader(tmpB, tmpC);
        }
      }
    }
    if (seenHeaders){
      if (headerOnly) {
        if (!length && !getChunks) { possiblyComplete = true; }
        return true;
      }
      //Check if we have a response code that may never have a body
      if (url.size() && url[0] >= '0' && url[0] <= '9'){
        unsigned int code = atoi(url.data());
        if ((code >= 100 && code < 200) || code == 204 || code == 304){return true;}
      }
      if (knownLength && !getChunks){
        size_t toappend = length - currentLength;

        // limit the amount of bytes that will be appended to the amount there
        // is available
        if (toappend > HTTPbuffer.size()){toappend = HTTPbuffer.size();}

        if (toappend > 0){
          bool shouldAppend = true;
          // check if pointer callback function is set and run callback. remove partial data from buffer
          if (bodyCallback){
            bodyCallback(HTTPbuffer.data(), toappend);
            shouldAppend = false;
          }

          // check if reference callback function is set and run callback. remove partial data from buffer
          if (onData) {
            onData(HTTPbuffer.data(), toappend);
            shouldAppend = false;
          }

          if (shouldAppend){body.append(HTTPbuffer, 0, toappend);}
          HTTPbuffer.erase(0, toappend);
          currentLength += toappend;
        }
        if (length == currentLength) {
          // parse POST body if the content type is URLEncoded
          if (method == "POST" && GetHeader("Content-Type") == "application/x-www-form-urlencoded"){parseVars(body, vars);}
          return true;
        } else {
          return false;
        }
      }else{
        if (getChunks){
          currentLength += HTTPbuffer.size();
          if (doingChunk){
            unsigned int toappend = HTTPbuffer.size();
            if (toappend > doingChunk){toappend = doingChunk;}

            bool shouldAppend = true;
            if (bodyCallback){
              bodyCallback(HTTPbuffer.data(), toappend);
              shouldAppend = false;
            }

            if (onData) {
              onData(HTTPbuffer.data(), toappend);
              shouldAppend = false;
            }

            if (shouldAppend){body.append(HTTPbuffer, 0, toappend);}
            HTTPbuffer.erase(0, toappend);
            doingChunk -= toappend;
            if (!toappend) { return false; }
          }else{
            f = HTTPbuffer.find('\n');
            if (f == std::string::npos){return false;}
            tmpA = HTTPbuffer.substr(0, f);
            while (tmpA.find('\r') != std::string::npos){tmpA.erase(tmpA.find('\r'));}
            unsigned int chunkLen = 0;
            if (!tmpA.empty()){
              for (unsigned int i = 0; i < tmpA.size(); ++i){
                chunkLen = (chunkLen << 4) | Encodings::Hex::ord(tmpA[i]);
              }
              if (chunkLen == 0){
                getChunks = false;
                return true;
              }
              doingChunk = chunkLen;
            }
            if (f + 1 == HTTPbuffer.size()){
              HTTPbuffer.clear();
            }else{
              HTTPbuffer.erase(0, f + 1);
            }
          }
          continue;
        }else{
          if (protocol.substr(0, 4) == "RTSP" || method.substr(0, 4) == "RTSP"){return true;}
          // A request without Content-Length or chunked encoding has no body (RFC 9112, section 6.3):
          // whatever follows its headers is the next request.
          if (!isResponse) {
            possiblyComplete = true;
            return true;
          }
          unsigned int toappend = HTTPbuffer.size();
          bool shouldAppend = true;
          if (bodyCallback){
            bodyCallback(HTTPbuffer.data(), toappend);
            shouldAppend = false;
          }

          if (onData) {
            onData(HTTPbuffer.data(), toappend);
            shouldAppend = false;
          }

          if (shouldAppend){body.append(HTTPbuffer, 0, toappend);}
          HTTPbuffer.erase(0, toappend);

          // return true if there is no body, otherwise we only stop when the connection is dropped
          possiblyComplete = true;
          return true;
        }
      }
    }
  }
  return possiblyComplete; // empty input
} // HTTPReader::parse

/// HTTP variable parser to std::map<std::string, std::string> structure.
/// Reads variables from data, decodes and stores them to storage.
void HTTP::parseVars(const std::string &data, std::map<std::string, std::string> &storage, const std::string & separator, bool queryStr){
  std::string varname;
  std::string varval;
  // position where a part starts (e.g. after &)
  size_t pos = 0;
  while (pos < data.length()){
    size_t nextpos = data.find(separator, pos);
    if (nextpos == std::string::npos){nextpos = data.length();}
    size_t eq_pos = data.find('=', pos);
    if (eq_pos < nextpos){
      // there is a key and value
      varname = data.substr(pos, eq_pos - pos);
      varval = data.substr(eq_pos + 1, nextpos - eq_pos - 1);
    }else{
      // no value, only a key
      varname = data.substr(pos, nextpos - pos);
      varval.clear();
    }
    if (varname.size()){
      // Values carry tokens, session cookies and credentials: only the key is logged.
      DONTEVEN_MSG("Found key '%s'", varname.c_str());
      storage[Encodings::URL::decode(varname, queryStr)] = Encodings::URL::decode(varval, queryStr);
    }
    if (nextpos == std::string::npos){
      // in case the string is gigantic
      break;
    }
    // erase &
    pos = nextpos + separator.size();
  }
}

std::string HTTP::argStr(const std::map<std::string, std::string> & vars, bool withQuestionMark) {
  std::string ret;
  for (auto & it : vars) {
    if (!it.first.size()) { continue; }
    if (ret.size() > 1) {
      ret += "&";
    } else if (withQuestionMark) {
      ret += "?";
    }
    ret += Encodings::URL::encode(it.first) + "=" + Encodings::URL::encode(it.second);
  }
  return ret;
}

/// Sends a string in chunked format if protocol is HTTP/1.1, sends as-is otherwise.
/// \param bodypart The data to send.
/// \param conn The connection to use for sending.
void HTTP::Parser::Chunkify(const std::string &bodypart, Socket::Connection &conn){
  Chunkify(bodypart.c_str(), bodypart.size(), conn);
}

/// Sends a string in chunked format if protocol is HTTP/1.1, sends as-is otherwise.
/// \param data The data to send.
/// \param size The size of the data to send.
/// \param conn The connection to use for sending.
void HTTP::Parser::Chunkify(const char *data, unsigned int size, Socket::Connection & conn) {
  if (bufferChunks){
    if (size){
      body.append(data, size);
    }else{
      if (responseContentLengthAllowed) { SetHeader("Content-Length", body.length()); }
      if (!responseBodyAllowed) { body.clear(); }
      SendResponse(url, method, conn);
      if (!responseKeepAlive) { conn.close(); }
      Clean();
    }
    return;
  }
  if (!responseBodyAllowed) {
    if (!size) {
      if (!responseKeepAlive) { conn.close(); }
      Clean();
    }
    return;
  }
  if (sendingChunks){
    conn.setChunkedMode(true);
    // An empty part ends the response: SendNow(0, 0) is the chunked terminator.
    conn.SendNow(size ? data : 0, size);
    // End of response: reset the parser so a kept-alive connection can parse the next
    // request. Without this, the stale Transfer-Encoding header makes the parser wait
    // for a chunked request body that never comes.
    if (!size) { Clean(); }
  }else{
    // just send the chunk itself
    conn.SendNow(data, size);
    // close the connection if this was the end of the file
    if (!size){
      if (!responseKeepAlive) { conn.close(); }
      Clean();
    }
  }
}
