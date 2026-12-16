#include "../src/output/output.h"

#include <mist/defines.h>
#include <mist/shared_memory.h>

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace {
  class Reader : public Mist::Output {
    public:
      Reader(Socket::Connection & conn, Util::Config & cfg, JSON::Value & caps) : Mist::Output(conn, cfg, caps) {}
      void sendNext() override {}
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
  return 0;
}
