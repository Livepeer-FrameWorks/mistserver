// A shared page can be impossible to create: the node is out of memory, file descriptors or space.
// Whatever was going to fill that page must carry on without it instead of crashing.
#include <mist/comms.h>
#include <mist/shared_memory.h>
#include <mist/util.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
  /// Leaves this process without file descriptors, so that it cannot create any page.
  bool exhaustDescriptors() {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) { return false; }
    limit.rlim_cur = 64;
    if (setrlimit(RLIMIT_NOFILE, &limit)) { return false; }
    while (open("/dev/null", O_RDONLY) >= 0) {}
    IPC::sharedPage page("MstUnavailable" + std::to_string(getpid()), 4096, true, false);
    return !page.mapped;
  }

  int commPage() {
    if (!exhaustDescriptors()) { return 2; }
    Comms::Users users;
    users.reload("unavailable" + std::to_string(getpid()), true);
    if (users || users.recordCount()) { return 1; }
    users.finishAll();
    return 0;
  }

  int writers() {
    Util::RelAccX page(0, false);
    page.addField("name", RAX_32STRING);
    page.setRCount(4);
    page.setStartPos(1);
    page.setDeleted(1);
    page.setPresent(1);
    page.setEndPos(1);
    page.setReady();
    page.setReload();
    page.setExit();
    page.setString("name", "value", 0);
    page.addRecords(1);
    page.deleteRecords(1);
    return page.isReady() || page.getRCount() || page.getEndPos() || page.getPresent();
  }

  int capacity() {
    Util::RelAccX missing(0, false);
    if (missing.recordsThatFit(4096)) { return 1; }
    char data[4096];
    memset(data, 0, sizeof(data));
    Util::RelAccX page(data, false);
    if (page.recordsThatFit(sizeof(data))) { return 1; } // Without fields a record has no size.
    page.addField("id", RAX_64UINT);
    if (page.recordsThatFit(sizeof(data)) != (sizeof(data) - page.getOffset()) / 8) { return 1; }
    return page.recordsThatFit(page.getOffset()) || page.recordsThatFit(4);
  }

  /// Runs a case in a process of its own, so that a crash fails only that case.
  bool passes(const char *name, int (*test)()) {
    fflush(stderr);
    const pid_t pid = fork();
    if (!pid) { _exit(test()); }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
      fprintf(stderr, "%s: could not run\n", name);
      return false;
    }
    if (WIFSIGNALED(status)) {
      fprintf(stderr, "%s: crashed with signal %d\n", name, WTERMSIG(status));
    } else if (WEXITSTATUS(status)) {
      fprintf(stderr, "%s: failed with status %d\n", name, WEXITSTATUS(status));
    }
    return WIFEXITED(status) && !WEXITSTATUS(status);
  }
} // namespace

int main() {
  bool ok = passes("a comm page that cannot be created", commPage);
  ok = passes("writes without a page", writers) && ok;
  ok = passes("records that fit", capacity) && ok;
  return ok ? 0 : 1;
}
