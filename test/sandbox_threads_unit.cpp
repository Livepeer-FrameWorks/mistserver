/// Many threads of one process start configured commands at once through their sandbox.
///
/// Mist looks for MistUtilSandbox next to the program that runs, so this test first copies itself
/// into a temporary folder next to a link to the helper and runs that copy. The copy starts
/// THREADS x STARTS sandboxed commands from as many threads; every one has to run confined and
/// report back, and none may see a descriptor another thread had open.
#include <mist/procs.h>
#include <mist/timing.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
  const int THREADS = 16;
  const int STARTS = 8;

  int child(const char *outside) {
    setenv("MIST_ALLOWED_COMMANDS", "sh", 1);
    setenv("MIST_CONFIGURED_READ_PATHS", "/usr:/lib:/lib64:/bin:/etc:/proc", 1);
    setenv("MIST_CONFIGURED_SANDBOX", "required", 1);
    std::atomic<int> ran(0), confined(0), leaked(0), failed(0);
    std::vector<std::thread> threads;
    for (int t = 0; t < THREADS; ++t) {
      threads.emplace_back([&]() {
        for (int s = 0; s < STARTS; ++s) {
          // A descriptor this thread holds while it starts the command: it may not reach it.
          const int held = open("/dev/null", O_RDONLY);
          std::deque<std::string> args = {"sh", "-c",
                                          std::string("ls /proc/self/fd | tr '\\n' ' '; echo; cat ") + outside +
                                            " 2>/dev/null && echo read || echo denied"};
          if (!Util::Procs::prepareConfigured(args)) {
            ++failed;
            close(held);
            continue;
          }
          int out = -1;
          const pid_t pid = Util::Procs::StartPiped(args, 0, &out, 0);
          close(held);
          if (!pid || out < 0) {
            ++failed;
            continue;
          }
          std::string answer;
          char buf[512];
          ssize_t n;
          while ((n = read(out, buf, sizeof(buf))) > 0) { answer.append(buf, n); }
          close(out);
          while (Util::Procs::isRunning(pid)) { Util::sleep(5); }
          if (answer.find("denied") != std::string::npos) { ++confined; }
          if (answer.find("denied") != std::string::npos || answer.find("read") != std::string::npos) { ++ran; }
          const std::string fds = answer.substr(0, answer.find('\n'));
          if (fds.find(' ' + std::to_string(held) + ' ') != std::string::npos && held > 3) { ++leaked; }
        }
      });
    }
    for (std::thread & thread : threads) { thread.join(); }
    printf("%d of %d sandboxed starts ran, %d confined, %d failed to start, %d saw a descriptor of another start\n",
           ran.load(), THREADS * STARTS, confined.load(), failed.load(), leaked.load());
    if (ran != THREADS * STARTS || confined != THREADS * STARTS || leaked) {
      fprintf(stderr, "FAIL every start from many threads must run confined\n");
      return 1;
    }
    printf("PASS %d threads started %d sandboxed commands at once\n", THREADS, THREADS * STARTS);
    return 0;
  }
} // namespace

int main(int argc, char *argv[]) {
  if (argc > 2 && !strcmp(argv[1], "--child")) { return child(argv[2]); }
  if (argc < 2) {
    fprintf(stderr, "usage: %s build-root\n", argv[0]);
    return 2;
  }
  const std::string helper = std::string(argv[1]) + "/MistUtilSandbox";
  if (access(helper.c_str(), X_OK)) {
    fprintf(stderr, "FAIL MistUtilSandbox is missing from the build\n");
    return 1;
  }
#ifdef SYS_landlock_create_ruleset
  const long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, 1U);
#else
  const long abi = 0;
#endif
  if (abi < 1) {
    // The CI inventory accepts this skip only with this exact reason (check_test_inventory.py).
    printf("SKIP: the kernel has no Landlock\n");
    return 77;
  }
  char dir[] = "/tmp/mist-sandbox-threads-XXXXXX";
  if (!mkdtemp(dir)) { return 2; }
  const std::string copy = std::string(dir) + "/sandboxthreads";
  const std::string outside = std::string(dir) + "/outside";
  {
    std::string cmd = "cp /proc/" + std::to_string(getpid()) + "/exe " + copy;
    if (system(cmd.c_str())) { return 2; }
  }
  if (symlink(helper.c_str(), (std::string(dir) + "/MistUtilSandbox").c_str())) { return 2; }
  FILE *f = fopen(outside.c_str(), "w");
  if (f) {
    fputs("outside\n", f);
    fclose(f);
  }
  const pid_t pid = fork();
  if (!pid) {
    execl(copy.c_str(), copy.c_str(), "--child", outside.c_str(), (char *)0);
    _exit(127);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  std::string cleanup = std::string("rm -rf ") + dir;
  if (system(cleanup.c_str())) {}
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
