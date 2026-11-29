// Runs in a small private /dev/shm (see live_page_shm_exhaustion.py) and writes to its real memory.
#include "../src/io.h"

#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

static const uint64_t MiB = 1024 * 1024;

class Writer : public Mist::InOutBase {
  public:
    DTSC::Meta live;

    Writer(const std::string & name, size_t tracks) {
      streamName = name;
      standAlone = true;
      live.reInit(name, true);
      for (size_t i = 0; i < tracks; ++i) {
        const size_t idx = live.addTrack();
        live.setType(idx, "video");
        live.setCodec(idx, "VP9");
        live.setID(idx, i + 1);
      }
    }

    size_t stored(size_t track) { return DTSC::Parts(live.parts(track)).getEndValid(); }

    /// Writes one frame. A keyframe announces the size its whole key takes on a page.
    bool write(size_t track, uint64_t time, const std::string & frame, uint64_t keySize) {
      const size_t before = stored(track);
      bufferLivePacket(time, 0, track, frame.data(), frame.size(), 0, keySize, live, 0, keySize);
      return stored(track) > before;
    }

    /// Whether the pages of a track count exactly the keys that are in its index.
    bool pagesMatchIndex(size_t track) {
      const Util::RelAccX & pages = live.pages(track);
      DTSC::Keys keys(live.keys(track));
      uint64_t next = pages.getInt("firstkey", pages.getDeleted());
      for (uint64_t i = pages.getDeleted(); i < pages.getEndPos(); ++i) {
        if (pages.getInt("firstkey", i) != next) {
          fprintf(stderr, "page %" PRIu64 " starts at key %" PRIu64 " instead of %" PRIu64 "\n", i,
                  pages.getInt("firstkey", i), next);
          return false;
        }
        next += pages.getInt("keycount", i);
      }
      if (next != keys.getEndValid()) {
        fprintf(stderr, "the pages count keys up to %" PRIu64 ", the index has them up to %zu\n", next, (size_t)keys.getEndValid());
      }
      return next == keys.getEndValid();
    }
};

static uint64_t shmUsed() {
  struct statvfs shm;
  statvfs("/dev/shm", &shm);
  return (uint64_t)(shm.f_blocks - shm.f_bfree) * shm.f_frsize;
}

static int fail(const char *why) {
  fprintf(stderr, "FAIL: %s\n", why);
  return 1;
}

/// Three tracks with a key that each fits the memory there is, but not all together.
static int exhaust(const std::string & name) {
  Writer w(name, 3);
  const std::string frame(MiB, 'x');
  size_t refused = 0;
  for (size_t i = 0; i < 70; ++i) {
    for (size_t track = 0; track < 3; ++track) {
      const uint64_t before = shmUsed();
      if (w.write(track, i * 40, frame, i ? 0 : 71 * MiB)) { continue; }
      ++refused;
      if (shmUsed() > before + 65536) { return fail("a refused frame kept the memory that was taken for it"); }
    }
  }
  if (!refused) { return fail("no frame was refused"); }
  if (shmUsed() > 132 * MiB) { return fail("the tracks took more than their share of the memory"); }
  for (size_t track = 0; track < 3; ++track) {
    if (!w.pagesMatchIndex(track)) { return fail("the pages do not match the index"); }
  }
  return 0;
}

/// A key that is refused is in neither the index nor the page list, and the next one that fits is stored.
static int refusedKey(const std::string & name) {
  Writer w(name, 1);
  const std::string frame(MiB, 'x');
  for (size_t i = 0; i < 60; ++i) {
    if (!w.write(0, i * 40, frame, i ? 0 : 61 * MiB)) { return fail("a key that fits was refused"); }
  }
  const int ballast = open("/dev/shm/ballast", O_CREAT | O_RDWR, 0600);
  if (posix_fallocate(ballast, 0, 70 * MiB)) { return fail("could not take the remaining memory"); }
  if (w.write(0, 60 * 40, frame, 2 * MiB)) { return fail("a key was stored past the limit"); }
  if (w.write(0, 61 * 40, frame, 0)) { return fail("a frame was stored without its key"); }
  if (!w.pagesMatchIndex(0)) { return fail("a refused key is in the page list"); }
  if (ftruncate(ballast, 0)) { return fail("could not free the memory"); }
  // Far enough ahead for a page switch on duration as well.
  if (!w.write(0, FLIP_TARGET_DURATION * 2, frame, 2 * MiB)) {
    return fail("no key was stored after memory was freed");
  }
  if (!w.pagesMatchIndex(0)) { return fail("the pages do not match the index after a key was stored"); }
  return 0;
}

/// A page that cannot be created is tried again with every frame that may start one. That must not
/// add a page to the list each time, and processing must not see the stream as complete.
static int noPage(const std::string & name) {
  char stateName[NAME_BUFFER_SIZE], dataName[NAME_BUFFER_SIZE];
  snprintf(stateName, sizeof(stateName), SHM_STREAM_STATE, name.c_str());
  IPC::sharedPage state(stateName, STRMSTATE_PAGE_LEN, true, false);
  Writer w(name, 1);
  snprintf(dataName, sizeof(dataName), SHM_TRACK_DATA, name.c_str(), (size_t)0, (uint32_t)0);
  const std::string path = std::string("/dev/shm") + dataName;
  if (mkdir(path.c_str(), 0700)) { return fail("could not block the data page"); }
  const std::string frame(1024, 'x');
  for (size_t i = 0; i < 50; ++i) {
    if (w.write(0, i * 40, frame, 2048)) { return fail("a frame was stored without a page"); }
  }
  if (w.live.pages(0).getEndPos() != 1) {
    fprintf(stderr, "FAIL: 50 attempts to create a page left %zu in the page list\n", (size_t)w.live.pages(0).getEndPos());
    return 1;
  }
#ifdef STRMSTATE_FRAME_REFUSED_OFFSET
  if (state.mapped[STRMSTATE_FRAME_REFUSED_OFFSET] != FRAME_REFUSED_NO_PAGE) {
    return fail("the stream state does not say that a page could not be created");
  }
#endif
  if (rmdir(path.c_str())) { return fail("could not unblock the data page"); }
  if (!w.write(0, 2000, frame, 2048)) { return fail("no frame was stored once the page could be created"); }
  if (!w.pagesMatchIndex(0)) { return fail("the pages do not match the index"); }
  return 0;
}

int main(int argc, char **argv) {
  if (argc != 2) { return 2; }
  const std::string mode = argv[1], name = "ioshm" + mode + std::to_string(getpid());
  // In a process of its own, so that running out of memory is reported as what it is.
  const pid_t pid = fork();
  if (!pid) {
    const int ret = mode == "exhaust" ? exhaust(name)
      : mode == "refusedkey"          ? refusedKey(name)
      : mode == "nopage"              ? noPage(name)
                                      : 2;
    fflush(stderr);
    _exit(ret);
  }
  int status = 0;
  if (pid < 0 || waitpid(pid, &status, 0) != pid) { return 2; }
  if (WIFSIGNALED(status)) {
    fprintf(stderr, "FAIL: the writer died with signal %d%s\n", WTERMSIG(status), WTERMSIG(status) == SIGBUS ? " (SIGBUS)" : "");
    return 1;
  }
  return WEXITSTATUS(status);
}
