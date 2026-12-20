// Programs that are not Mist's own start without the library directories Mist loads its own
// libraries from in their loader search paths; other entries stay, and Mist's own programs keep
// the variables as they are. A command such as ffmpeg that resolves its libraries against the
// libraries Mist bundles fails to load.
#include <mist/config.h>
#include <mist/procs.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits.h>
#include <string>
#include <unistd.h>

static const char *const names[] = {"LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH"};

// Prints the loader variables this process received.
static int printEnvironment() {
  for (const char *name : names) {
    const char *value = getenv(name);
    printf("%s=%s\n", name, value ? value : "(unset)");
  }
  return 0;
}

// Runs program with the argument "print" and returns what it printed.
static std::string run(const std::string & program, const std::deque<std::string> *env = 0) {
  int output = -1;
  std::deque<std::string> args = {program, "print"};
  pid_t pid = env ? Util::Procs::StartPiped(args, 0, &output, 0, *env) : Util::Procs::StartPiped(args, 0, &output, 0);
  if (!pid) { return "(did not start)"; }
  std::string printed;
  char buffer[256];
  ssize_t count;
  while ((count = read(output, buffer, sizeof(buffer))) != 0) {
    if (count < 0 && errno == EINTR) { continue; }
    if (count < 0) { break; }
    printed.append(buffer, count);
  }
  close(output);
  while (Util::Procs::childRunning(pid)) { usleep(1000); }
  return printed;
}

static std::string expect(const std::string & ld, const std::string & dyld, const std::string & fallback) {
  return "LD_LIBRARY_PATH=" + ld + "\nDYLD_LIBRARY_PATH=" + dyld + "\nDYLD_FALLBACK_LIBRARY_PATH=" + fallback + "\n";
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "print")) { return printEnvironment(); }
  signal(SIGPIPE, SIG_IGN);
  const std::string self = Util::getMyPathWithBin();
  const std::string bin = Util::getMyPath();
  char resolved[PATH_MAX];
  if (!realpath((bin + "..").c_str(), resolved)) {
    perror("realpath");
    return 1;
  }
  const std::string prefix = resolved;
  // The directories the DT_RPATH of release builds names, written as an operator might: through
  // the bin directory, with a trailing slash, and below the multiarch subdirectory.
  const std::string ld = prefix + "/opt/mist-onnx/lib:/srv/vendor/lib:" + bin + "../lib/:" + prefix +
    "/lib/x86_64-linux-gnu:/opt/mist-onnx/lib::/usr/local/cuda/lib64:" + prefix + "/library";
  const std::string dyld = prefix + "/lib";
  const std::string fallback = "/srv/fallback:" + prefix + "/lib/aarch64-linux-gnu";
  setenv("LD_LIBRARY_PATH", ld.c_str(), 1);
  setenv("DYLD_LIBRARY_PATH", dyld.c_str(), 1);
  setenv("DYLD_FALLBACK_LIBRARY_PATH", fallback.c_str(), 1);
  int failures = 0;

  // The test binary is not one of Mist's programs (it is not named Mist*).
  const std::string foreign = expect("/srv/vendor/lib::/usr/local/cuda/lib64:" + prefix + "/library", "(unset)", "/srv/fallback");
  std::string seen = run(self);
  if (seen != foreign) {
    fprintf(stderr, "FAIL another program received Mist's library directories:\n%s\nexpected:\n%s\n", seen.c_str(),
            foreign.c_str());
    ++failures;
  }
  // A child started with an explicit environment, as trigger handlers are, gets the same.
  const std::deque<std::string> handlerEnv = Util::environmentWith({{"MIST_TRIGGER", "TEST"}});
  seen = run(self, &handlerEnv);
  if (seen != foreign) {
    fprintf(stderr, "FAIL a program started with its own environment received Mist's library directories:\n%s\n", seen.c_str());
    ++failures;
  }

  // Mist's own programs keep the variables: a build without DT_RPATH may need them.
  const std::string own = bin + "MistLibraryPathProbe" + std::to_string(getpid());
  unlink(own.c_str());
  if (symlink(self.c_str(), own.c_str())) {
    perror("symlink");
    return 1;
  }
  seen = run(own);
  unlink(own.c_str());
  if (seen != expect(ld, dyld, fallback)) {
    fprintf(stderr, "FAIL one of Mist's own programs lost its loader variables:\n%s\n", seen.c_str());
    ++failures;
  }
  if (failures) { return 1; }
  printf("PASS other programs start without Mist's library directories and Mist's own keep them\n");
  return 0;
}
