#include "../src/output/output.h"

#include <mist/defines.h>
#include <mist/shared_memory.h>

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <thread>
#include <unistd.h>

namespace {
  class Reader : public Mist::Output {
    public:
      Reader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & caps) : Mist::Output(conn, cfg, caps) {}
      void sendNext() override {}
      // No viewer connection: the reader waits for as long as the test lets it.
      bool keepGoing() override { return true; }
      void stats(bool) override {
        // At this point reconnect has mapped the metadata, but has yet to select tracks.
        if (isInitialized) {
          admitted = true;
          isInitialized = false;
        }
      }
      void join(const std::string & name) {
        streamName = name;
        reconnect();
      }
      bool admitted = false;
  };

  void writePid(const std::string & name, pid_t pid, IPC::sharedPage & page) {
    char path[NAME_BUFFER_SIZE];
    snprintf(path, sizeof(path), SHM_STREAM_IPID, name.c_str());
    page.init(path, 8, true, false);
    if (page) { *(uint64_t *)page.mapped = pid; }
  }

  /// A reader that finds a DVR input closed to readers, because it stops for inactivity, is served
  /// by the next input. Here the reader reaches the input as it writes its metadata, which it closes
  /// to readers at once. It then marks the stream off and leaves its metadata a while before it
  /// releases the stream; the next input comes some time after that.
  bool readerWaitsForNextInput() {
    const std::string name = "leaseclosing" + std::to_string(getpid());
    char path[NAME_BUFFER_SIZE];
    snprintf(path, sizeof(path), SEM_INPUT, name.c_str());
    IPC::semaphore input(path, O_CREAT | O_RDWR, ACCESSPERMS, 1);
    if (!input || !input.tryWait()) { return false; }
    snprintf(path, sizeof(path), SHM_STREAM_STATE, name.c_str());
    IPC::sharedPage state(path, STRMSTATE_PAGE_LEN, true, false);
    IPC::sharedPage pid;
    writePid(name, getppid(), pid);
    if (!state || !pid) { return false; }
    state.mapped[0] = STRMSTAT_READY;
    std::unique_ptr<DTSC::Meta> meta;
    std::unique_ptr<Comms::Users> users;
    const auto startInput = [&]() {
      meta.reset(new DTSC::Meta(name, true));
      meta->setLive(true);
      meta->setVod(true);
      users.reset(new Comms::Users());
      users->reload(name, true);
    };

    bool closed = false;
    std::thread closing([&]() {
      Util::sleep(200);
      startInput();
      closed = users->beginIdleShutdown(state.mapped);
      Util::sleep(300);
      state.mapped[0] = STRMSTAT_OFF;
      meta.reset();
      Util::sleep(600);
      // The closing input is gone. Until the next one runs the stream is not off: a reader that
      // starts it waits for it instead of starting a real input here. The next input comes after
      // a reader that looks for metadata gave up on it (IPC page open backoff, about 20 s).
      users.reset();
      pid.master = true;
      pid.close();
      state.mapped[0] = STRMSTAT_SHUTDOWN;
      input.post();
      Util::sleep(22000);
      input.tryWait();
      writePid(name, getpid(), pid);
      startInput();
      state.mapped[0] = STRMSTAT_READY;
    });

    Util::Config cfg("idle-lease-closing");
    JSON::Value caps;
    Socket::Connection conn;
    bool admitted = false;
    {
      Reader reader(conn, cfg, caps);
      reader.join(name);
      admitted = reader.admitted;
    }
    closing.join();
    pid.master = true;
    input.post();
    input.unlink();
    if (!closed) {
      fprintf(stderr, "the DVR input could not close to readers\n");
      return false;
    }
    if (!admitted) { fprintf(stderr, "a reader that found the DVR input closing was not served by the next input\n"); }
    return admitted;
  }
} // namespace

int main() {
  char tmp[] = "/tmp/mist-lease-XXXXXX";
  if (!mkdtemp(tmp)) { return 1; }
  setenv("TMP", tmp, 1);
  setenv("UDP_API", "udp://127.0.0.1:0", 1);
  struct Cleanup {
      std::string dir;
      ~Cleanup() {
        rmdir((dir + "/mist").c_str());
        rmdir(dir.c_str());
      }
  } cleanup{tmp};
  IPC::sharedPage settingsPage(SHM_GLOBAL_CONF, 0, false, false);
  if (!settingsPage) {
    settingsPage.init(SHM_GLOBAL_CONF, 4096, true, false);
    if (!settingsPage) { return 1; }
    Util::RelAccX settings(settingsPage.mapped, false);
    for (const char *key : {"sessionViewerMode", "sessionInputMode", "sessionOutputMode", "sessionUnspecifiedMode",
                            "sessionStreamInfoMode", "tknMode"}) {
      settings.addField(key, RAX_UINT);
    }
    settings.setRCount(1);
    settings.setEndPos(1);
    settings.setReady();
  }

  const std::string name = "lease" + std::to_string(getpid());
  char path[NAME_BUFFER_SIZE];
  snprintf(path, sizeof(path), SEM_INPUT, name.c_str());
  IPC::semaphore input(path, O_CREAT | O_RDWR, ACCESSPERMS, 1);
  if (!input || !input.tryWait()) { return 1; }
  snprintf(path, sizeof(path), SHM_STREAM_STATE, name.c_str());
  IPC::sharedPage state(path, STRMSTATE_PAGE_LEN, true, false);
  DTSC::Meta meta(name, true);
  meta.setLive(true);
  meta.setVod(true);
  Comms::Users users;
  users.reload(name, true);
  if (!state || !meta || !users) { return 1; }
  state.mapped[0] = STRMSTAT_READY;

  // A retiring input removes its track pages before marking its metadata
  // exited. A reader must claim the users page even with no visible tracks.
  Util::Config cfg("idle-lease");
  JSON::Value caps;
  Socket::Connection conn;
  {
    Reader reader(conn, cfg, caps);
    reader.join(name);
    input.post();
    input.unlink();
    if (!reader.admitted) { return 1; }
    if (users.beginIdleShutdown(state.mapped)) {
      fprintf(stderr, "DVR input can stop under an admitted reader with no visible tracks\n");
      return 1;
    }
  }
  if (!users.beginIdleShutdown(state.mapped)) {
    fprintf(stderr, "DVR input cannot stop after the reader left\n");
    return 1;
  }
  return readerWaitsForNextInput() ? 0 : 1;
}
