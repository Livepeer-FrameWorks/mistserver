#include "../src/input/input.h"

#include <mist/defines.h>
#include <mist/shared_memory.h>
#include <mist/util.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

// At the end of its source, an input leaves a processing buffer to play out to its recordings. The
// controller removes the configuration page of a stream when it cannot write its replacement for a
// while; the input then keeps what it read from the last real page, so the buffer is not stopped
// with it and the recordings are not cut short.

namespace {
  void writeStreamConfig(const std::string & name, bool processControlled, IPC::sharedPage & page) {
    JSON::Value conf;
    conf["name"] = name;
    conf["process_controlled_realtime"] = processControlled;
    const std::string packed = conf.toPacked();
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_CONF, name.c_str());
    page.init(pageName, packed.size() + 100, true, false);
    Util::RelAccX rax(page.mapped, false);
    rax.addField("dtsc_data", RAX_DTSC, packed.size());
    memcpy(rax.getPointer("dtsc_data"), packed.data(), packed.size());
    rax.setRCount(1);
    rax.setEndPos(1);
    rax.setReady();
  }

  void withdraw(IPC::sharedPage & page) {
    Util::RelAccX(page.mapped, false).setReload();
    page.master = true;
    page.close();
  }

  class Feeder : public Mist::Input {
    public:
      explicit Feeder(Util::Config *config) : Mist::Input(config) {}
      bool checkArguments() override { return true; }

      /// Starts as the input does once its buffer runs, then ends at the end of its source.
      void start(const std::string & name, pid_t buffer) {
        streamName = name;
        bufferPid = buffer;
        processControlledStream();
      }

      /// Whether the input left its buffer running at the end of its source.
      bool leavesBuffer() {
        Util::logExitReason(ER_CLEAN_EOF, "end of input file");
        releaseDrainingBuffer();
        return !bufferPid;
      }
  };

  int fail(const char *message) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
  }
} // namespace

int main() {
  const std::string name = "inconfwithdrawn" + std::to_string(getpid());
  IPC::sharedPage confPage;
  writeStreamConfig(name, true, confPage);
  char pageName[NAME_BUFFER_SIZE];
  snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_STATE, name.c_str());
  IPC::sharedPage statePage(pageName, STRMSTATE_PAGE_LEN, true, false);
  if (!confPage || !statePage) { return fail("could not create the stream's shared pages"); }
  // The buffer already noticed that its source ended, so leaving it does not wait.
  statePage.mapped[STRMSTATE_PROCESS_SOURCE_EOF_OFFSET] = 1;

  Util::Config config("input-config-withdrawn");
  Feeder feeder(&config);
  feeder.start(name, getpid());
  withdraw(confPage);
  if (!feeder.leavesBuffer()) {
    return fail("an input stopped its processing buffer with it because the stream's page was withdrawn");
  }

  // A stream that is not process-controlled still stops with its input.
  Util::exitReason[0] = 0;
  writeStreamConfig(name, false, confPage);
  Feeder plain(&config);
  plain.start(name, getpid());
  withdraw(confPage);
  if (plain.leavesBuffer()) { return fail("an input left the buffer of a stream that is not process controlled"); }
  fprintf(stderr, "an input keeps the processing configuration while the page is withdrawn: OK\n");
  return 0;
}
