#include "output_hls.h"

#include <mist/shared_memory.h>
#include <mist/triggers.h>
#include <mist/util.h>

#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

class Probe : public Mist::OutHLS {
  public:
    bool isPushing() override { return false; }
    bool isRecording() override { return false; }
    Probe(Socket::Connection & conn, Util::Config & cfg, JSON::Value & cap) : Mist::OutHLS(conn, cfg, cap) {
      streamName = "unavailable-probe";
      responded = false;
      H.method = "GET";
      H.protocol = "HTTP/1.1";
      reqUrl = "http://localhost/hls/unavailable-probe/index.m3u8";
    }
};

static std::string unavailableTmp;

static void removeUnavailableTmp() {
  rmdir((unavailableTmp + "/mist").c_str());
  rmdir(unavailableTmp.c_str());
}

int main(int argc, char **argv) {
  if (argc > 1 && std::string(argv[1]) == "PLAY_REWRITE") {
    char input[4096];
    while (read(STDIN_FILENO, input, sizeof(input)) > 0) {}
    return 0;
  }
  const bool denial = argc > 1 && std::string(argv[1]) == "deny";
  DTSC::trackValidMask = TRACK_VALID_EXT_HUMAN;
  char tmp[] = "/tmp/mist-unavailable-XXXXXX";
  if (!mkdtemp(tmp)) { return 3; }
  // The pages of this run live in Mist's runtime directory under TMP until main's locals are
  // destroyed, so the directory is removed at exit, after them.
  unavailableTmp = tmp;
  atexit(removeUnavailableTmp);
  setenv("TMP", tmp, 1);
  setenv("UDP_API", "udp://127.0.0.1:0", 1);
  setenv("MIST_CONTROL", "1", 1);
  // The endpoint resets every connection it accepts, so each attempt fails at once on every
  // system. A bound socket without listen is no refusal on macOS and the BSDs: they drop its SYN
  // and every attempt waits out the connect timeout.
  const int unavailable = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address = {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(unavailable, (sockaddr *)&address, sizeof(address)) || listen(unavailable, 8)) { return 3; }
  socklen_t len = sizeof(address);
  getsockname(unavailable, (sockaddr *)&address, &len);
  fcntl(unavailable, F_SETFL, O_NONBLOCK);
  std::atomic<bool> stopping(false);
  std::thread resetter([&]() {
    while (!stopping) {
      const int client = accept(unavailable, 0, 0);
      if (client < 0) {
        usleep(1000);
        continue;
      }
      const linger reset = {1, 0};
      setsockopt(client, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
      close(client);
    }
  });
  char name[NAME_BUFFER_SIZE];
  snprintf(name, sizeof(name), SHM_TRIGGER, "PLAY_REWRITE");
  std::string response;
  {
    // The controller's page writer sizes the handler field to the handler, so the absolute path of
    // a build directory of any length reaches the trigger whole.
    JSON::Value handler;
    handler["handler"] = denial ? argv[0] : "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/decision";
    handler["sync"] = true;
    handler["onfail"] = "deny";
    JSON::Value handlers;
    handlers.append(handler);
    IPC::sharedPage page(name, Triggers::pageSize(handlers), true, false);
    if (!page.mapped) { return 3; }
    Triggers::writePage(page.mapped, page.len, "PLAY_REWRITE", handlers);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { return 3; }
    {
      Socket::Connection conn(pair[0]);
      Util::Config config("http-unavailable-test");
      JSON::Value cap;
      Mist::OutHLS::init(&config, cap);
      Probe output(conn, config, cap);
      output.initialize();
    }
    char buf[4096];
    ssize_t n;
    while ((n = read(pair[1], buf, sizeof(buf))) > 0) { response.append(buf, n); }
    close(pair[1]);
  }
  stopping = true;
  resetter.join();
  close(unavailable);
  std::cerr << response << std::endl;
  if (denial) {
    if (response.find(" 404 ") == std::string::npos || response.find("Retry-After:") != std::string::npos) {
      std::cerr << "FAIL authoritative denial must remain final" << std::endl;
      return 1;
    }
    std::cerr << "PASS authoritative denial remains HTTP 404" << std::endl;
    return 0;
  }
  if (response.find(" 503 ") == std::string::npos) {
    std::cerr << "FAIL unavailable PLAY_REWRITE must produce HTTP 503, not a permanent playback rejection" << std::endl;
    return 1;
  }
  if (response.find("Retry-After: 1") == std::string::npos || response.find("no-store") == std::string::npos) {
    std::cerr << "FAIL transient playback refusal must be retryable and uncacheable" << std::endl;
    return 1;
  }
  std::cerr << "PASS transport unavailability is a retryable closed refusal" << std::endl;
  return 0;
}
