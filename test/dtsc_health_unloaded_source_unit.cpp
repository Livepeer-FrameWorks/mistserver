#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/json.h>
#include <mist/shared_memory.h>
#include <mist/stream.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

// The controller builds the health of every active stream for active_streams. A track there can
// name a source track that is valid but whose metadata page its reader has not loaded: a writer
// replacing the page unlinks it first, and a reader that loads the stream inside that window
// leaves the track unloaded until the page exists again. Describing such a source must not throw:
// in the controller that ends the process, and with it every recording on the node.
namespace {
  int failures = 0;

  void check(bool ok, const char *what) {
    if (!ok) {
      fprintf(stderr, "FAIL: %s\n", what);
      ++failures;
    }
  }

  std::string trackPageName(const std::string & stream, size_t idx) {
    char name[NAME_BUFFER_SIZE];
    snprintf(name, NAME_BUFFER_SIZE, SHM_STREAM_TM, stream.c_str(), (uint32_t)getpid(), idx);
    return name;
  }

  // What a writer replacing the track's page has done when the reader loads: the old page carries
  // the reload flag and its name no longer exists.
  bool unlinkTrackPage(const std::string & stream, size_t idx) {
    const std::string name = trackPageName(stream, idx);
    {
      IPC::sharedPage old(name, 0, false, false);
      if (!old.mapped) {
        fprintf(stderr, "FAIL: cannot open track page %s\n", name.c_str());
        return false;
      }
      Util::RelAccX(old.mapped, false).setReload();
    }
#ifdef SHM_ENABLED
    const int unlinked = shm_unlink(name.c_str());
#else
    const int unlinked = unlink((Util::getTmpFolder() + name).c_str());
#endif
    if (unlinked) {
      fprintf(stderr, "FAIL: cannot unlink track page %s: %s\n", name.c_str(), strerror(errno));
      return false;
    }
    return true;
  }

  void setStreamReload(const std::string & stream) {
    char name[NAME_BUFFER_SIZE];
    snprintf(name, NAME_BUFFER_SIZE, SHM_STREAM_META, stream.c_str());
    IPC::sharedPage page(name, 0, false, false);
    if (page.mapped) { Util::RelAccX(page.mapped, false).setReload(); }
  }
} // namespace

int main() {
  const std::string stream = "hu" + std::to_string(getpid());
  DTSC::Meta writer;
  writer.reInit(stream, true);
  writer.setLive(true);
  const size_t video = writer.addTrack();
  writer.setType(video, "video");
  writer.setCodec(video, "H264");
  writer.setWidth(video, 1920);
  writer.setHeight(video, 1080);
  writer.setID(video, 1);
  writer.update(0, 0, video, 1000, 0, true, 33);
  writer.update(2000, 0, video, 1000, 0, true, 33);
  // A thumbnail track that a process derives from the video.
  const size_t thumbs = writer.addTrack();
  writer.setType(thumbs, "video");
  writer.setCodec(thumbs, "JPEG");
  writer.setWidth(thumbs, 160);
  writer.setHeight(thumbs, 90);
  writer.setID(thumbs, 2);
  writer.setSourceTrack(thumbs, video);
  writer.update(0, 0, thumbs, 100, 0, true, 2000);
  writer.update(2000, 0, thumbs, 100, 0, true, 2000);

  if (!unlinkTrackPage(stream, video)) { return 1; }
  setStreamReload(stream);
  DTSC::Meta reader;
  reader.reInit(stream, false, false);
  reader.reloadReplacedPagesIfNeeded();
  if (!reader.trackValid(video) || reader.getValidTracks().count(video) || !reader.getValidTracks().count(thumbs)) {
    fprintf(stderr, "FAIL: the fixture did not leave the source track valid but unloaded and its derived track loaded\n");
    return 1;
  }

  try {
    JSON::Value health;
    reader.getHealthJSON(health);
    check(health["tracks"].size() == 1, "the health describes the loaded thumbnail track");
    const std::string ident = health["tracks"][0u].asString();
    check(health[ident].isMember("source"), "the thumbnail track still names its source track");
  } catch (const std::exception & e) {
    fprintf(stderr, "FAIL: building the health of a track whose source track is not loaded threw: %s\n", e.what());
    ++failures;
  }

  if (failures) {
    fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  fprintf(stderr, "dtsc health with an unloaded source track: OK\n");
  return 0;
}
