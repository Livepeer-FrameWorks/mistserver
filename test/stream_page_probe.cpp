// Reads the configuration page of a stream until its standard input closes, the way other
// processes do, but without waiting for a page. It keeps the page it found last open, and opens
// the page again once that one is marked for reload or removed. Prints each new value of the
// stream's "probe" setting, and at the end what went wrong:
// - missing: the page did not exist or was not complete
// - early: the open page was marked for reload while its name still led to it or to no page
// - unmarked: the open page was replaced and not marked for reload
#include <mist/dtsc.h>
#include <mist/shared_memory.h>
#include <mist/util.h>

#include <cstdint>
#include <cstdio>
#include <poll.h>
#include <string>
#include <sys/stat.h>

namespace {
  ino_t inode(const IPC::sharedPage & page) {
    struct stat st;
    return page && !fstat(page.handle, &st) ? st.st_ino : 0;
  }

  /// Opens the page that its name leads to now. Returns false if it does not exist or is not
  /// complete. A page that is marked for reload must have been replaced since it was opened: its
  /// name has to lead to another page. Repeats that a few times, as replacements can follow each
  /// other.
  bool openComplete(const std::string & name, IPC::sharedPage & page) {
    ino_t previous = 0;
    for (int i = 0; i < 5; ++i) {
      page.init(name, 0, false, false);
      if (!page) { return false; }
      Util::RelAccX acc(page.mapped, false);
      if (!acc.isReady()) { return false; }
      if (!acc.isReload()) { return true; }
      if (previous && inode(page) == previous) { return false; }
      previous = inode(page);
    }
    return false;
  }
} // namespace

int main(int argc, char **argv) {
  if (argc != 2) { return 2; }
  const std::string name = std::string("/MstSCnf") + argv[1];
  uint64_t reads = 0, missing = 0, early = 0, unmarked = 0;
  int64_t last = -1;
  IPC::sharedPage held;
  bool holding = false;
  struct pollfd input = {0, POLLIN, 0};
  do {
    ++reads;
    IPC::sharedPage now;
    const bool complete = openComplete(name, now);
    if (!complete) { ++missing; }
    if (holding) {
      // The mark is read before the name, so a page replaced in between is not counted.
      Util::RelAccX acc(held.mapped, false);
      const bool marked = acc.isReload();
      IPC::sharedPage after;
      const bool replaced = openComplete(name, after) && inode(after) != inode(held);
      if (marked && !replaced) { ++early; }
      if (replaced && !marked) {
        // The mark follows the replacement: give the controller a moment.
        poll(0, 0, 50);
        if (!acc.isReload()) { ++unmarked; }
      }
      if (marked || replaced) {
        held.close();
        holding = false;
      }
    }
    if (!holding && openComplete(name, held)) {
      holding = true;
      Util::RelAccX acc(held.mapped, false);
      DTSC::Scan conf(acc.getPointer("dtsc_data"), acc.getSize("dtsc_data"));
      const int64_t value = conf.getMember("probe").asInt();
      if (value != last) {
        last = value;
        printf("value %lld\n", (long long)value);
        fflush(stdout);
      }
    }
  } while (poll(&input, 1, 0) == 0);
  printf("%llu reads, %llu missing, %llu early, %llu unmarked\n", (unsigned long long)reads,
         (unsigned long long)missing, (unsigned long long)early, (unsigned long long)unmarked);
  return !missing && !early && !unmarked ? 0 : 1;
}
