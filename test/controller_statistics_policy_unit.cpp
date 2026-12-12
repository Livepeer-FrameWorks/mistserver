#include "../src/controller/controller_statistics_policy.h"

#include <fstream>
#include <iostream>
#include <set>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>

namespace {
  int fail(const char *message) {
    std::cerr << message << std::endl;
    return 1;
  }

  void writeFile(const std::string & path, const std::string & contents) {
    for (size_t slash = path.find('/', 1); slash != std::string::npos; slash = path.find('/', slash + 1)) {
      mkdir(path.substr(0, slash).c_str(), 0700);
    }
    std::ofstream(path.c_str()) << contents;
  }
} // namespace

int main() {
  JSON::Value emptyPids = Controller::sourcePidList(std::set<uint64_t>());
  if (!emptyPids.isArray() || emptyPids.size()) {
    return fail("an observed stream without owners must publish sourcepids as an empty array");
  }

  std::set<uint64_t> claimedPids;
  claimedPids.insert(42);
  claimedPids.insert(0);
  claimedPids.insert(7);
  JSON::Value pids = Controller::sourcePidList(claimedPids);
  if (!pids.isArray() || pids.size() != 2 || pids[0u].asInt() != 7 || pids[1u].asInt() != 42) {
    return fail("sourcepids must exclude the unclaimed sentinel and retain deterministic PID order");
  }

  uint64_t totalUp = 10;
  uint64_t totalDown = 20;
  Controller::accumulateInterfaceCounters(true, false, true, 30, 40, totalUp, totalDown);
  if (totalUp != 40 || totalDown != 60) { return fail("eligible interface counters were not accumulated"); }

  Controller::accumulateInterfaceCounters(false, false, true, 100, 100, totalUp, totalDown);
  Controller::accumulateInterfaceCounters(true, true, true, 100, 100, totalUp, totalDown);
  Controller::accumulateInterfaceCounters(true, false, false, 100, 100, totalUp, totalDown);
  if (totalUp != 40 || totalDown != 60) {
    return fail("non-link, loopback, or missing interface counters must be excluded");
  }

  if (Controller::parentPidFromStat("812 (Mist In (Buffer)) S 77 812 1 0") != 77) {
    return fail("parent pid must be read after the last parenthesis of the command name");
  }
  if (Controller::parentPidFromStat("812 MistInBuffer S 77") != 0) {
    return fail("a stat line without a command name must be rejected");
  }

  char rootTemplate[] = "/tmp/mist-proc-XXXXXX";
  if (!mkdtemp(rootTemplate)) { return fail("cannot create a fake /proc"); }
  const std::string root = rootTemplate;
  // Angel 100 exposes its children list; angel 200 has none, so the scan
  // fallback must find 201 by its parent field; angel 300 has two children.
  writeFile(root + "/100/task/100/children", "101 ");
  writeFile(root + "/101/stat", "101 (MistInBuffer) S 100 1");
  writeFile(root + "/201/stat", "201 (MistInBuffer) S 200 1");
  writeFile(root + "/301/stat", "301 (MistInBuffer) S 300 1");
  writeFile(root + "/302/stat", "302 (MistInBuffer) S 300 1");
  writeFile(root + "/self/stat", "1 (init) S 200 1");
  if (Controller::angelChildPid(root, 100) != 101) {
    return fail("the buffer child must come from the angel's children list");
  }
  if (Controller::angelChildPid(root, 200) != 201) {
    return fail("without a children list the buffer child must be found by its parent pid");
  }
  if (Controller::angelChildPid(root, 300) != 0 || Controller::angelChildPid(root, 400) != 0 ||
      Controller::angelChildPid(root, 0) != 0) {
    return fail("an ambiguous, absent or unnamed angel child must be reported as unknown");
  }
  if (Controller::angelChildPid(root + "/missing", 100) != 0) {
    return fail("a missing /proc must be reported as unknown");
  }

  return 0;
}
