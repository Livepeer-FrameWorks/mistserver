/// Custom audio of a push is read from HTTP servers that the push may reach, within limits.
/// Everything here talks to servers on loopback that this test starts.
#include "../src/output/rtmp_replace_audio.h"

#include <mist/config.h>
#include <mist/json.h>
#include <mist/socket.h>

#include <atomic>
#include <fstream>
#include <iostream>
#include <thread>
#include <unistd.h>

namespace {
  int failed = 0;
  void check(bool ok, const std::string & what) {
    std::cout << (ok ? "PASS " : "FAIL ") << what << std::endl;
    if (!ok) { ++failed; }
  }

  std::string frame(size_t size) {
    std::string f("\xff\xf1\x50\x80\x00\x1f\xfc", 7);
    f[3] |= size >> 11;
    f[4] = size >> 3;
    f[5] |= (size & 7) << 5;
    return f + std::string(size - 7, 'a');
  }

  /// Answers each connection with the bytes of answer, then again with repeat until it closes.
  struct Server {
      Server(const std::string & answer, const std::string & repeat = "", int pause = 0)
        : stop(false), connections(0), sock(0, "127.0.0.1", false) {
        port = sock.getBoundAddr().port();
        thread = std::thread([=]() {
          while (true) {
            Socket::Connection conn = sock.accept();
            if (stop) { return; }
            ++connections;
            conn.setBlocking(true);
            conn.SendNow(answer);
            conn.setBlocking(false);
            const uint64_t end = Util::bootMS() + (repeat.size() ? 20000 : 200);
            while (conn && !stop && Util::bootMS() < end) {
              conn.spool();
              if (repeat.size() && conn) {
                conn.setBlocking(true);
                conn.SendNow(repeat);
                conn.setBlocking(false);
              }
              Util::sleep(pause ? pause : 1);
            }
            conn.close();
          }
        });
      }
      ~Server() {
        stop = true;
        Socket::Connection unblock("127.0.0.1", port, false);
        thread.join();
      }
      std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/a.aac"; }
      std::atomic<bool> stop;
      std::atomic<int> connections;
      Socket::Server sock;
      uint16_t port;
      std::thread thread;
  };

  std::string reply(const std::string & body) {
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  }

  /// The size of the audio that a push gets from source, and how long that took.
  size_t fetched(const std::string & source, uint64_t & took, uint64_t limit = 3000) {
    Util::ResizeablePointer audio;
    const uint64_t start = Util::bootMS();
    const bool ok = Mist::fetchReplaceAudio(source, audio, start + limit, 100000);
    took = Util::bootMS() - start;
    check(ok == (audio.size() > 0), "the result says whether there is audio");
    return audio.size();
  }
} // namespace

int main() {
  unsetenv("http_proxy");
  Util::Config::is_active = true;
  JSON::Value rules;
  rules["source"] = "push://";
  HTTP::restrictPushTargets(rules);
  uint64_t took;
  const std::string audio = frame(200) + frame(300);
  {
    Server good(reply(audio + "tail"));
    check(fetched(good.url(), took) == 500, "whole frames are read over HTTP");
    Server moved("HTTP/1.1 302 Found\r\nLocation: " + good.url() + "\r\nContent-Length: 200\r\n\r\n" + frame(200));
    check(fetched(moved.url(), took) == 500, "a redirect is followed, without its own body");
    Server missing("HTTP/1.1 404 Not Found\r\nContent-Length: 200\r\n\r\n" + frame(200));
    check(!fetched(missing.url(), took), "the body of an error is no audio");
  }
  {
    char path[] = "/tmp/mist_replace_audio_XXXXXX";
    close(mkstemp(path));
    std::ofstream(path) << audio;
    for (const std::string & source : {std::string(path), std::string("file://") + path}) {
      check(!fetched(source, took), "a file is not read: " + source);
    }
    unlink(path);
  }
  {
    Server endless("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", frame(4000));
    check(!fetched(endless.url(), took, 8000) && took < 7000, "a body without end is given up at the size limit");
    Server headers("HTTP/1.1 200 OK\r\n", "X-More: " + std::string(4000, 'x') + "\r\n");
    check(!fetched(headers.url(), took, 8000) && took < 7000, "headers without end are given up at the size limit");
    Server slow("HTTP/1.1 200 OK\r\nContent-Length: 90000\r\n\r\n", "\xff", 100);
    check(!fetched(slow.url(), took, 1500) && took < 4000, "a slow body is given up at the deadline");
  }
  // A stream whose pushes only reach public addresses reads its custom audio there too.
  rules["public_push_targets"] = true;
  HTTP::restrictPushTargets(rules);
  {
    Server local(reply(audio));
    check(!fetched(local.url(), took), "a restricted push gets no audio from this host");
    check(!fetched("http://localhost:" + std::to_string(local.port) + "/a.aac", took), "nor through a name");
    check(!local.connections, "and does not connect to it");
  }
  return failed;
}
