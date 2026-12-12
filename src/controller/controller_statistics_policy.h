#pragma once

#include <mist/json.h>

#include <cstdint>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

namespace Controller {
  inline JSON::Value sourcePidList(const std::set<uint64_t> & claimedPids) {
    JSON::Value result;
    // JSON::Value has no explicit array constructor. Appending and removing a
    // placeholder preserves the authoritative empty-array type.
    result.append();
    result.shrink(0);
    for (std::set<uint64_t>::const_iterator it = claimedPids.begin(); it != claimedPids.end(); ++it) {
      if (*it) { result.append(*it); }
    }
    return result;
  }

  /// The parent PID field of a /proc/<pid>/stat line, or 0 when malformed. The
  /// command name may contain spaces and parentheses, so fields are read after
  /// its last closing parenthesis.
  inline uint64_t parentPidFromStat(const std::string & statLine) {
    size_t close = statLine.rfind(')');
    if (close == std::string::npos) { return 0; }
    std::istringstream rest(statLine.substr(close + 1));
    std::string state;
    uint64_t ppid = 0;
    if (!(rest >> state >> ppid)) { return 0; }
    return ppid;
  }

  /// The single child of an input angel process: the buffer process that emits
  /// STREAM_BUFFER with its own PID. The stream's IPID page names the angel,
  /// which runs exactly one child at a time; zero or several children (between
  /// restarts, or no /proc) yield 0, meaning unknown. procRoot is "/proc" in
  /// production. The kernel's per-task children list is read when it exists;
  /// otherwise every process's parent is compared.
  inline uint64_t angelChildPid(const std::string & procRoot, uint64_t angelPid) {
    if (!angelPid) { return 0; }
    std::set<uint64_t> children;
    std::string angel = std::to_string(angelPid);
    std::ifstream childList((procRoot + "/" + angel + "/task/" + angel + "/children").c_str());
    if (childList) {
      uint64_t child = 0;
      while (childList >> child) {
        if (child) { children.insert(child); }
      }
    } else {
      DIR *dir = opendir(procRoot.c_str());
      if (!dir) { return 0; }
      while (struct dirent *entry = readdir(dir)) {
        char *end = 0;
        unsigned long long pid = strtoull(entry->d_name, &end, 10);
        if (!pid || !end || *end) { continue; }
        std::ifstream stat((procRoot + "/" + entry->d_name + "/stat").c_str());
        std::string line;
        if (stat && std::getline(stat, line) && parentPidFromStat(line) == angelPid) { children.insert(pid); }
      }
      closedir(dir);
    }
    return children.size() == 1 ? *children.begin() : 0;
  }

  inline void accumulateInterfaceCounters(bool isLinkLayer, bool isLoopback, bool hasCounterData, uint64_t transmittedBytes,
                                          uint64_t receivedBytes, uint64_t & totalUp, uint64_t & totalDown) {
    if (!isLinkLayer || isLoopback || !hasCounterData) { return; }
    totalUp += transmittedBytes;
    totalDown += receivedBytes;
  }
} // namespace Controller
