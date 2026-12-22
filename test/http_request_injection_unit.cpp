/// Requests of the HTTP client stay one request, whatever an address or a header value holds.
/// A server on loopback records what arrives; nothing else is contacted.
#include <mist/config.h>
#include <mist/downloader.h>
#include <mist/http_parser.h>
#include <mist/socket.h>
#include <mist/timing.h>
#include <mist/urireader.h>
#include <mist/util.h>
#include <mist/websocket.h>

#include <atomic>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
  size_t failures = 0;

  void check(bool ok, const std::string & name, const std::string & detail = "") {
    std::cout << (ok ? "PASS " : "FAIL ") << name;
    if (!ok) {
      ++failures;
      std::cout << ": ";
      for (const char c : detail) {
        if (c == '\r') {
          std::cout << "\\r";
        } else if (c == '\n') {
          std::cout << "\\n";
        } else if ((unsigned char)c < 0x20) {
          std::cout << "\\x" << (int)c;
        } else {
          std::cout << c;
        }
      }
    }
    std::cout << std::endl;
  }

  /// Records the bytes of every connection and answers each request on it with the response.
  class Recorder {
    public:
      Recorder(const std::string & _response) : response(_response), stop(false), server(0, "127.0.0.1", false) {
        port = server.getBoundAddr().port();
        thread = std::thread([this]() { serve(); });
      }
      ~Recorder() {
        stop = true;
        Socket::Connection unblock("127.0.0.1", port, false);
        thread.join();
      }
      std::string url(const std::string & rest) const { return "http://127.0.0.1:" + std::to_string(port) + rest; }
      std::string received() {
        std::lock_guard<std::mutex> guard(lock);
        return bytes;
      }
      uint16_t port;

    private:
      void serve() {
        while (!stop) {
          Socket::Connection conn = server.accept();
          if (stop || !conn) { continue; }
          conn.setBlocking(false);
          std::string seen;
          const uint64_t start = Util::bootMS();
          uint64_t last = start;
          bool answered = false;
          // What follows a complete request within a moment is part of what the client sent.
          while (conn && Util::bootMS() < start + 3000 && !(answered && Util::bootMS() > last + 200)) {
            if (conn.spool()) {
              seen += conn.Received().remove(conn.Received().bytes(0xFFFFFFFF));
              last = Util::bootMS();
            } else {
              Util::sleep(5);
            }
            if (!answered && seen.find("\r\n\r\n") != std::string::npos) {
              conn.SendNow(response);
              answered = true;
            }
          }
          conn.close();
          std::lock_guard<std::mutex> guard(lock);
          bytes += seen;
        }
      }
      std::string response;
      std::atomic<bool> stop;
      Socket::Server server;
      std::mutex lock;
      std::string bytes;
      std::thread thread;
  };

  const std::string ok = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  const std::string evil = "a=1 HTTP/1.1\r\nHost: x\r\n\r\nPOST /second HTTP/1.1\r\nX-Second: 1\r\n\r\n";

  size_t count(const std::string & in, const std::string & what) {
    size_t n = 0;
    for (size_t pos = in.find(what); pos != std::string::npos; pos = in.find(what, pos + 1)) { ++n; }
    return n;
  }

  /// Whether every line up to the body is a request line or a header, with only what may be there.
  bool oneRequest(const std::string & wire, const std::string & method) {
    const size_t end = wire.find("\r\n\r\n");
    if (end == std::string::npos) { return false; }
    const std::string head = wire.substr(0, end);
    if (head.find("\nPOST /second") != std::string::npos || head.find("\nX-Second") != std::string::npos ||
        head.find("\nHost: x\r") != std::string::npos || wire.find("POST /second", end) != std::string::npos) {
      return false;
    }
    const std::string line = head.substr(0, head.find("\r\n"));
    if (line.compare(0, method.size() + 1, method + " ") || count(line, " ") != 2) { return false; }
    for (size_t i = 0; i < head.size(); ++i) {
      const unsigned char c = head[i];
      if (c == '\r' && i + 1 < head.size() && head[i + 1] == '\n') {
        ++i;
        continue;
      }
      if ((c < 0x20 && c != '\t') || c == 0x7f) { return false; }
    }
    return true;
  }

  /// Runs a request against a recorder and checks that only one well-formed request arrived.
  std::string single(const std::string & name, const std::string & method, std::function<void(Recorder &, HTTP::Downloader &)> run) {
    std::string wire;
    {
      Recorder server(ok);
      HTTP::Downloader dl;
      dl.retryCount = 1;
      dl.dataTimeout = 2;
      run(server, dl);
      const uint64_t start = Util::bootMS();
      while (server.received().empty() && Util::bootMS() < start + 4000) { Util::sleep(20); }
      wire = server.received();
    }
    check(oneRequest(wire, method), name, wire);
    return wire;
  }

  /// Runs a request that names no usable host and checks that nothing arrived.
  void refused(const std::string & name, std::function<bool(Recorder &, HTTP::Downloader &)> run) {
    Recorder server(ok);
    HTTP::Downloader dl;
    dl.retryCount = 1;
    dl.dataTimeout = 2;
    const bool result = run(server, dl);
    Util::sleep(400);
    check(!result && server.received().empty(), name, server.received());
  }

  std::string requestLine(const std::string & wire) {
    return wire.substr(0, wire.find("\r\n"));
  }
} // namespace

int main() {
  unsetenv("http_proxy");
  Util::Config::is_active = true;

  single("GET with line breaks in the query", "GET",
         [](Recorder & s, HTTP::Downloader & d) { d.get(HTTP::URL(s.url("/file?" + evil))); });
  single("GET with line breaks in the path", "GET",
         [](Recorder & s, HTTP::Downloader & d) { d.get(HTTP::URL(s.url("/file " + evil))); });
  single("GET with encoded line breaks in the path", "GET", [](Recorder & s, HTTP::Downloader & d) {
    d.get(HTTP::URL(s.url("/file%20HTTP/1.1%0d%0aX-Second:%201%0d%0a%0d%0aPOST%20/second")));
  });
  single("HEAD", "HEAD", [](Recorder & s, HTTP::Downloader & d) { d.head(HTTP::URL(s.url("/file?" + evil))); });
  single("POST", "POST",
         [](Recorder & s, HTTP::Downloader & d) { d.post(HTTP::URL(s.url("/file?" + evil)), std::string("body")); });
  single("PUT", "PUT", [](Recorder & s, HTTP::Downloader & d) {
    Socket::Connection conn;
    d.startPut(HTTP::URL(s.url("/file?" + evil)), conn);
    conn.close();
  });
  single("ranged GET", "GET",
         [](Recorder & s, HTTP::Downloader & d) { d.getRange(HTTP::URL(s.url("/file?" + evil)), 0, 10); });
  single("websocket client", "GET", [](Recorder & s, HTTP::Downloader &) {
    Socket::Connection conn;
    HTTP::URL url(s.url("/file?" + evil));
    url.protocol = "ws";
    std::map<std::string, std::string> headers;
    headers["X-Extra"] = "1\r\nX-Second: 1";
    HTTP::Websocket ws(conn, url, &headers);
  });
  single("header value with line breaks", "GET", [](Recorder & s, HTTP::Downloader & d) {
    d.setHeader("X-First", std::string("1\r\nX-Second: 1\0\x01", 16));
    d.get(HTTP::URL(s.url("/file")));
  });
  single("header name with line breaks", "GET", [](Recorder & s, HTTP::Downloader & d) {
    d.setHeader("X-First: 1\r\nX-Second", "1");
    d.get(HTTP::URL(s.url("/file")));
  });
  single("method with line breaks", "GET", [](Recorder & s, HTTP::Downloader & d) {
    d.get(HTTP::URL(s.url("/file")), "GET / HTTP/1.1\r\nX-Second: 1\r\n\r\nGET");
  });
#ifdef SSL
  single("S3 address", "HEAD", [](Recorder & s, HTTP::Downloader &) {
    HTTP::URIReader reader;
    HTTP::URL url(s.url("/bucket/file?" + evil));
    url.protocol = "s3+http";
    url.user = "key\r\nX-Second: 1";
    url.pass = "secret";
    reader.open(url);
  });
#endif

  // The credentials of a digest login are written into a header.
  {
    std::string wire;
    {
      Recorder server("HTTP/1.1 401 No\r\nWWW-Authenticate: Digest realm=\"r\", nonce=\"n\"\r\nContent-Length: 0\r\n"
                      "Connection: close\r\n\r\n");
      HTTP::Downloader dl;
      dl.retryCount = 1;
      dl.dataTimeout = 2;
      HTTP::URL url(server.url("/file?a b"));
      url.user = "user\r\nX-Second: 1";
      url.pass = "pass";
      dl.get(url, "GET", 1);
      wire = server.received();
    }
    check(count(wire, "Authorization: Digest") && !count(wire, "\nX-Second"), "digest login", wire);
    check(count(wire, "uri=\"/file?a%20b\""), "digest login signs the request target as sent", wire);
  }

  // A redirect chooses the address of the next request.
  for (const std::string method : {"GET", "HEAD", "POST"}) {
    std::string wire;
    {
      Recorder target(ok);
      Recorder first("HTTP/1.1 302 Found\r\nLocation: " + target.url("/next?a b\tc") + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
      HTTP::Downloader dl;
      dl.retryCount = 1;
      dl.dataTimeout = 2;
      if (method == "GET") { dl.get(HTTP::URL(first.url("/"))); }
      if (method == "HEAD") { dl.head(HTTP::URL(first.url("/"))); }
      if (method == "POST") { dl.post(HTTP::URL(first.url("/")), std::string("x")); }
      const uint64_t start = Util::bootMS();
      while (target.received().empty() && Util::bootMS() < start + 4000) { Util::sleep(20); }
      wire = target.received();
    }
    check(count(requestLine(wire), " /next?a%20b%09c HTTP/1.1") == 1, method + " after a redirect", wire);
  }
  // A redirect to an address that cannot be requested ends there, without another request.
  {
    std::string wire;
    bool result;
    {
      Recorder first("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1 x/next\r\nContent-Length: 0\r\n\r\n");
      HTTP::Downloader dl;
      dl.retryCount = 1;
      dl.dataTimeout = 1;
      result = dl.get(HTTP::URL(first.url("/")));
      Util::sleep(400);
      wire = first.received();
    }
    check(!result && count(wire, "\r\n\r\n") == 1, "a redirect to an unusable host is not followed", wire);
  }

  refused("a host with line breaks", [](Recorder & s, HTTP::Downloader & d) {
    HTTP::URL url(s.url("/file"));
    url.host += "\r\nX-Second: 1";
    return d.get(url);
  });
  refused("a host with a zero byte", [](Recorder & s, HTTP::Downloader & d) {
    HTTP::URL url(s.url("/file"));
    url.host += std::string("\0.example", 9);
    return d.post(url, std::string("x"));
  });
  refused("a port with line breaks", [](Recorder & s, HTTP::Downloader & d) {
    HTTP::URL url(s.url("/file"));
    url.port += "\r\nX-Second: 1";
    return d.head(url);
  });
  refused("a protocol with line breaks",
          [](Recorder & s, HTTP::Downloader & d) { return d.get(HTTP::URL("http\r\n" + s.url("/file"))); });

  // Through a proxy the host is part of the request line as well.
  {
    Recorder proxy(ok);
    setenv("http_proxy", proxy.url("/").c_str(), 1);
    {
      HTTP::Downloader dl;
      dl.retryCount = 1;
      dl.dataTimeout = 2;
      dl.get(HTTP::URL("http://localhost:1/file?" + evil));
    }
    Util::sleep(500);
    const std::string wire = proxy.received();
    check(oneRequest(wire, "GET") && !wire.compare(0, 28, "GET http://localhost:1/file?"), "GET through a proxy", wire);
    HTTP::Downloader dl;
    dl.retryCount = 1;
    dl.dataTimeout = 2;
    HTTP::URL url("http://localhost:1/file");
    url.host = "localhost/ HTTP/1.1\r\nX-Second: 1\r\n\r\n";
    const bool result = dl.get(url);
    Util::sleep(500);
    check(!result && proxy.received() == wire, "a host with line breaks through a proxy", proxy.received());
    unsetenv("http_proxy");
  }

  // Query strings that are valid already are signed or cached as they are: not a byte may change.
  for (const std::string query :
       {"X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=AK%2F20261222%2Fus-east-1%2Fs3%2Faws4_request&X-Amz-Date="
        "20261222T000000Z&X-Amz-SignedHeaders=host%3bx-a&X-Amz-Signature=0aF9",
        "Expires=1&Signature=a~b-C_D__&Key-Pair-Id=K", "a=b+c&d=%20%2b%2B%&e='(x)*!$,;:@/?[]{}|\\^`\"<>&f=%zz",
        "=&&=", "u=\xC3\xA9\xE2\x9C\x93"}) {
    const std::string wire = single("GET with query " + query, "GET", [&query](Recorder & s, HTTP::Downloader & d) {
      d.get(HTTP::URL(s.url("/file?" + query)));
    });
    check(requestLine(wire) == "GET /file?" + query + " HTTP/1.1", "it is sent byte for byte", requestLine(wire));
  }

  // The request writer itself, which RTSP, ONVIF and other clients use without the downloader.
  {
    HTTP::Parser H;
    H.method = "DESCRIBE";
    H.protocol = "RTSP/1.0\r\nX-Second: 1";
    H.url = "rtsp://127.0.0.1/live?" + evil;
    H.SetHeader("CSeq", "1\r\nX-Second: 1");
    H.SetHeader("Authorization", "Bearer a b\tc");
    const std::string wire = H.BuildRequest();
    check(oneRequest(wire, "DESCRIBE"), "a request written without the downloader", wire);
    check(count(wire, "\r\nAuthorization: Bearer a b\tc\r\n") == 1, "spaces and tabs inside a header value stay", wire);
  }

  return failures ? 1 : 0;
}
