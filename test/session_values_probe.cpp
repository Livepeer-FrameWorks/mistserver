/// Joins sessions like an input or output does, for session_values_integration.py.
///
/// Reads lines of tab-separated fields. The first three are the session mode, the type of session
/// ("viewer", "input", "output" or "unspecified") and the IP address. The rest are hexadecimal:
/// stream, token, protocol, URL, origin, referer, requested stream and User-Agent. An empty line joins all
/// sessions before it at the same time, while other threads start unrelated programs. It then
/// prints a line for each session, and one line about this process. "idle" rejoins the last
/// session during idle shutdown. "end" leaves all sessions.
#include <mist/comms.h>
#include <mist/config.h>
#include <mist/encode.h>
#include <mist/procs.h>
#include <mist/socket.h>
#include <mist/timing.h>

#include <atomic>
#include <errno.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <string.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__) || defined(__MACH__)
extern char **environ;
#endif

static std::vector<std::string> environment() {
  std::vector<std::string> ret;
  for (char **it = environ; it && *it; ++it) { ret.push_back(*it); }
  return ret;
}

/// Reads a line. Sessions that end interrupt a read, which standard streams take for the end.
static bool readLine(std::string & line) {
  line.clear();
  char c = 0;
  while (true) {
    const ssize_t got = read(STDIN_FILENO, &c, 1);
    if (got < 0 && errno == EINTR) { continue; }
    if (got <= 0) { return false; }
    if (c == '\n') { return true; }
    line += c;
  }
}

struct Session {
    std::vector<std::string> fields;
    Comms::Connections connection;
};

static void join(Session & s) {
  std::vector<std::string> v;
  for (size_t i = 3; i < s.fields.size(); ++i) { v.push_back(Encodings::Hex::decode(s.fields[i])); }
  v.resize(8);
  std::string ip = Socket::getBinForms(s.fields[2]);
  ip.resize(16, '\0');
  s.connection.reload(v[0], ip, v[1], v[2], v[3], false, false, v[4], v[5], v[6], v[7]);
}

int main() {
  Util::Config::is_active = true;
  // Sessions get this level as well, so the logs have every message.
  Util::printDebugLevel = 10;
  Comms::sessionStreamInfoMode = SESS_HTTP_AS_UNSPECIFIED;
  const std::vector<std::string> initial = environment();
  std::vector<std::unique_ptr<Session>> joined, pending;
  std::mutex joinedMutex;
  std::atomic<bool> stop{false};
  // Sessions end when their connections stop updating.
  std::thread updates([&]() {
    while (!stop) {
      {
        std::lock_guard<std::mutex> guard(joinedMutex);
        for (auto & s : joined) {
          if (s->connection) { s->connection.setNow(Util::bootSecs()); }
        }
      }
      Util::sleep(500);
    }
  });
  std::string line;
  while (readLine(line)) {
    if (line == "end") { break; }
    if (line == "idle") {
      // A pooled HTTP socket stays open but stops sending updates. Join the
      // same session while its owner is still waiting for that socket to go.
      std::unique_ptr<Session> idle;
      {
        std::lock_guard<std::mutex> guard(joinedMutex);
        idle = std::move(joined.back());
        joined.pop_back();
      }
      Comms::Connections & old = idle->connection;
      old.setStatus(COMM_STATUS_ACTIVE);
      old.setNow(0);
      const uint64_t deadline = Util::bootMS() + 40000;
      while (!(old.getStatus() & COMM_STATUS_REQDISCONNECT) && Util::bootMS() < deadline) { Util::sleep(5); }
      old.setStatus(old.getStatus() | COMM_STATUS_NOKILL);
      Session next;
      next.fields = idle->fields;
      join(next);
      std::cout << (old.getExit() ? "closed" : "active") << " " << (next.connection && !next.connection.getExit()) << std::endl;
      continue;
    }
    if (line.size()) {
      std::unique_ptr<Session> s(new Session());
      for (size_t start = 0; start <= line.size();) {
        const size_t tab = std::min(line.find('\t', start), line.size());
        s->fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
      }
      pending.push_back(std::move(s));
      continue;
    }
    // Modes are global, so every batch has only one.
    if (pending.size()) {
      const uint8_t mode = atoi(pending[0]->fields[0].c_str());
      Comms::sessionViewerMode = Comms::sessionInputMode = mode;
      Comms::sessionOutputMode = Comms::sessionUnspecifiedMode = mode;
    }
    std::atomic<bool> joining{true};
    std::atomic<size_t> changes{0}, looks{0};
    std::thread watcher([&]() {
      while (joining) {
        if (environment() != initial) { ++changes; }
        ++looks;
      }
    });
    std::vector<std::thread> threads;
    std::vector<pid_t> unrelated(4, 0);
    for (auto & s : pending) {
      Session *session = s.get();
      threads.emplace_back([session]() { join(*session); });
    }
    const std::string other = getenv("UNRELATED_PROGRAM") ? getenv("UNRELATED_PROGRAM") : "";
    for (size_t i = 0; other.size() && i < unrelated.size(); ++i) {
      threads.emplace_back([i, &unrelated, &other]() {
        int err = STDERR_FILENO;
        unrelated[i] = Util::Procs::StartPiped(std::deque<std::string>{other, "-c", "import time; time.sleep(60)"}, 0, 0, &err);
      });
    }
    for (std::thread & t : threads) { t.join(); }
    joining = false;
    watcher.join();
    for (auto & s : pending) {
      Comms::Connections & c = s->connection;
      const bool allowed = c && !c.getExit() && !(c.getStatus() & COMM_STATUS_REQDISCONNECT);
      // A session that refuses its viewer stops the process of each connection. All are in this one.
      if (c) { c.setStatus(c.getStatus() | COMM_STATUS_NOKILL); }
      std::cout << c.sessionId << " " << allowed << " " << c.sessionStartFailed() << "\n";
    }
    std::cout << "process " << changes << " " << (looks > 0) << " " << (environment() == initial);
    for (pid_t pid : unrelated) { std::cout << " " << pid; }
    std::cout << std::endl;
    std::lock_guard<std::mutex> guard(joinedMutex);
    for (auto & s : pending) { joined.push_back(std::move(s)); }
    pending.clear();
  }
  stop = true;
  updates.join();
  for (auto & s : joined) { s->connection.unload(); }
  return 0;
}
