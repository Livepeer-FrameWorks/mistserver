#define private public
#define protected public
#include "../src/output/output.h"
#undef protected
#undef private

#include <mist/defines.h>
#include <mist/shared_memory.h>
#include <mist/timing.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

// The controller removes the configuration page of a stream when it cannot write its replacement
// for a while. A processing recording that is running then keeps what it read from the last real
// page: it still waits for its renditions and still fails for a frame the stream misses. A page that
// is written again is followed.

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

  /// Removes the page the way the controller withdraws it: readers that have it open are told.
  void withdraw(IPC::sharedPage & page) {
    Util::RelAccX(page.mapped, false).setReload();
    page.master = true;
    page.close();
  }

  class Recorder : public Mist::Output {
    public:
      Recorder(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa) : Mist::Output(conn, cfg, capa) {}
      void sendNext() override {}
      void stats(bool) override {}

      void attach(const std::string & name) {
        streamName = name;
        isRecordingToFile = true;
      }
  };

  int fail(const char *message) {
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
  }
} // namespace

int main() {
  const std::string name = "confwithdrawn" + std::to_string(getpid());
  IPC::sharedPage confPage;
  writeStreamConfig(name, true, confPage);
  char pageName[NAME_BUFFER_SIZE];
  snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_STATE, name.c_str());
  IPC::sharedPage statePage(pageName, STRMSTATE_PAGE_LEN, true, false);
  if (!confPage || !statePage) { return fail("could not create the stream's shared pages"); }
  statePage.mapped[0] = STRMSTAT_READY;

  Util::Config cfg("config-withdrawn");
  JSON::Value capa;
  Socket::Connection conn;
  Recorder recorder(conn, cfg, capa);
  recorder.attach(name);
  if (!recorder.processingControlledRealtime()) {
    return fail("the configured processing stream reads as not process controlled");
  }

  withdraw(confPage);
  // A missing page is looked up again at most once a second.
  Util::sleep(1200);
  if (!recorder.processingControlledRealtime()) {
    return fail("a processing recording reads its stream as not process controlled once its page is withdrawn");
  }
  if (recorder.failForRefusedFrame()) { return fail("a recording failed while the stream misses no frame"); }
  statePage.mapped[STRMSTATE_FRAME_REFUSED_OFFSET] = FRAME_REFUSED_SHM_BUSY;
  if (!recorder.failForRefusedFrame()) {
    return fail("a processing recording did not fail for a refused frame while the stream's page is missing");
  }
  statePage.mapped[STRMSTATE_FRAME_REFUSED_OFFSET] = FRAME_REFUSED_NONE;

  // A page that is written again replaces the answer.
  writeStreamConfig(name, false, confPage);
  if (!confPage) { return fail("could not write the stream's page again"); }
  Util::sleep(1200);
  if (recorder.processingControlledRealtime()) { return fail("the answer of a page written again was not followed"); }
  withdraw(confPage);
  fprintf(stderr, "a processing recording keeps its configuration while the page is withdrawn: OK\n");
  return 0;
}
