// LD_PRELOAD helper: counts shm_open calls for the global configuration page and serves them a
// private page the test provides, so no test touches the page of a controller on the same host.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

namespace {
  size_t opens = 0;
  int pageFd = -1;
} // namespace

extern "C" void globalConfigPreloadServe(int fd) {
  pageFd = fd;
}

extern "C" size_t globalConfigPreloadOpens() {
  return opens;
}

extern "C" int shm_open(const char *name, int oflag, mode_t mode) {
  if (name && !strcmp(name, "/MstGlobalConfig")) {
    ++opens;
    if (pageFd == -1 || (oflag & O_CREAT)) {
      errno = ENOENT;
      return -1;
    }
    return dup(pageFd);
  }
  typedef int (*ShmOpen)(const char *, int, mode_t);
  static ShmOpen realOpen = (ShmOpen)dlsym(RTLD_NEXT, "shm_open");
  return realOpen(name, oflag, mode);
}
