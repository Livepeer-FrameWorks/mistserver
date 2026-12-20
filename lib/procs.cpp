/// \file procs.cpp
/// Contains generic functions for managing processes.

#include "procs.h"

#include "defines.h"
#include "ev.h"

#include <map>
#include <mutex>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/types.h>
#include <thread>

#ifdef HASSYSWAIT
#include <sys/wait.h>
#else
#include <wait.h>
#endif
#include "timing.h"

#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>

#if defined(__APPLE__) || defined(__MACH__)
extern char **environ;
#endif
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include "config.h"

#include <unistd.h>

std::set<pid_t> plist;
std::map<pid_t, int> exitCodeMap;
std::set<pid_t> ignoredExitCodePids;
bool handler_set = false;
bool thread_handler = false;
std::mutex plistMutex;
std::mutex reaperMutex;
std::thread *reaper_thread = 0;

/// How many seconds to wait when shutting down child processes. Defaults to 10
int Util::Procs::kill_timeout = 10;

/// List of sockets that need to be closed when spawning a child process.
std::set<int> Util::Procs::socketList;

/// Ignores everything. Separate thread handles waiting for children.
void childsig_handler(int signum){return;}

/// Attempts to reap child and returns current running status.
bool Util::Procs::childRunning(pid_t p) {
  if (p <= 0) { return false; }
  std::lock_guard<std::mutex> guard(plistMutex);
  int status;
  pid_t ret;
  do {
    ret = waitpid(p, &status, WNOHANG);
    if (ret == p) {
      int exitcode = -1;
      if (WIFEXITED(status)) {
        exitcode = WEXITSTATUS(status);
      } else if (WIFSIGNALED(status)) {
        exitcode = -WTERMSIG(status);
      }
      bool ignoreExit = ignoredExitCodePids.count(ret);
      ignoredExitCodePids.erase(ret);
      if (!ignoreExit) { exitCodeMap[ret] = exitcode; }
      if (plist.count(ret)) {
        HIGH_MSG("Process %d fully terminated with code %d", ret, exitcode);
        plist.erase(ret);
      } else {
        HIGH_MSG("Child process %d exited with code %d", ret, exitcode);
      }
      return false;
    }
  } while (ret < 0 && errno == EINTR);
  return !kill(p, 0);
}

/// This function prepares a deque for getOutputOf and automatically inserts a NULL at the end of the char* const*
std::vector<char *> Util::dequeToArgv(const std::deque<std::string> & argDeq) {
  std::vector<char *> ret;
  ret.reserve(argDeq.size() + 1);
  for (const auto & it : argDeq) { ret.push_back(const_cast<char *>(it.c_str())); }
  ret.push_back(NULL);
  return ret;
}

std::deque<std::string> Util::environmentWith(const std::map<std::string, std::string> & vars) {
  std::deque<std::string> env;
  for (char **it = environ; it && *it; ++it) {
    const char *eq = strchr(*it, '=');
    if (eq && vars.count(std::string(*it, eq - *it))) { continue; }
    env.push_back(*it);
  }
  for (const auto & it : vars) { env.push_back(it.first + "=" + it.second); }
  return env;
}

namespace {
  /// path made absolute without symlinks where it exists, else with its "." and ".." parts
  /// resolved by name; without a trailing slash either way.
  std::string normalPath(const std::string & path) {
    char resolved[PATH_MAX];
    if (path.size() && realpath(path.c_str(), resolved)) { return resolved; }
    std::deque<std::string> parts;
    size_t start = 0;
    while (start <= path.size()) {
      size_t end = std::min(path.find('/', start), path.size());
      const std::string part = path.substr(start, end - start);
      if (part == "..") {
        if (parts.size()) { parts.pop_back(); }
      } else if (part.size() && part != ".") {
        parts.push_back(part);
      }
      start = end + 1;
    }
    std::string ret;
    for (const std::string & part : parts) { ret += "/" + part; }
    if (path.size() && path[0] != '/') { return ret.size() ? ret.substr(1) : "."; }
    return ret.size() ? ret : "/";
  }

  /// The directories Mist loads its own libraries from, as the DT_RPATH of its release builds
  /// names them: lib next to its bin directory (with the multiarch directories inside it), the
  /// ONNX prefix inside the install, and /opt/mist-onnx/lib.
  const std::deque<std::string> & ownLibraryDirs() {
    static const std::deque<std::string> dirs = []() {
      std::deque<std::string> ret;
      const std::string bin = Util::getMyPath();
      if (bin.size()) {
        std::string prefix = normalPath(bin + "..");
        if (prefix == "/") { prefix.clear(); }
        ret.push_back(normalPath(prefix + "/lib"));
        ret.push_back(normalPath(prefix + "/opt/mist-onnx/lib"));
      }
      ret.push_back(normalPath("/opt/mist-onnx/lib"));
      return ret;
    }();
    return dirs;
  }

  const char *const loaderPathVariables[] = {"LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH"};
} // namespace

bool Util::isOwnProgram(const char *path) {
  if (!path) { return false; }
  const char *slash = strrchr(path, '/');
  if (!slash || strncmp(slash + 1, "Mist", 4)) { return false; }
  static const std::string bin = normalPath(Util::getMyPath());
  return normalPath(std::string(path, slash - path + 1)) == bin;
}

std::string Util::withoutOwnLibraryDirs(const std::string & searchPath) {
  std::string kept;
  bool first = true;
  size_t start = 0;
  while (start <= searchPath.size()) {
    const size_t end = std::min(searchPath.find(':', start), searchPath.size());
    const std::string entry = searchPath.substr(start, end - start);
    start = end + 1;
    bool own = false;
    if (entry.size()) {
      const std::string normal = normalPath(entry);
      for (const std::string & dir : ownLibraryDirs()) {
        if (normal == dir || (normal.size() > dir.size() && !normal.compare(0, dir.size(), dir) && normal[dir.size()] == '/')) {
          own = true;
          break;
        }
      }
    }
    if (own) { continue; }
    if (!first) { kept += ':'; }
    kept += entry;
    first = false;
  }
  return kept;
}

std::deque<std::string> Util::environmentForOtherPrograms(char *const *envp) {
  std::deque<std::string> env;
  for (char *const *it = envp; it && *it; ++it) {
    const char *eq = strchr(*it, '=');
    bool loader = false;
    if (eq) {
      for (const char *name : loaderPathVariables) {
        if ((size_t)(eq - *it) == strlen(name) && !strncmp(*it, name, eq - *it)) { loader = true; }
      }
    }
    if (!loader) {
      env.push_back(*it);
      continue;
    }
    const std::string value = eq + 1;
    const std::string kept = withoutOwnLibraryDirs(value);
    if (kept.size() || value.empty()) { env.push_back(std::string(*it, eq - *it + 1) + kept); }
  }
  return env;
}

void Util::dropOwnLibraryDirsFromEnvironment() {
  for (const char *name : loaderPathVariables) {
    const char *value = getenv(name);
    if (!value || !*value) { continue; }
    const std::string kept = withoutOwnLibraryDirs(value);
    if (kept.size()) {
      setenv(name, kept.c_str(), 1);
    } else {
      unsetenv(name);
    }
  }
}

/// sends sig 0 to process (pid). returns true if process is running
bool Util::Procs::isRunning(pid_t pid){
  return !kill(pid, 0);
}

/// Called at exit of any program that used a Start* function.
/// Waits up to 1 second, then sends SIGINT signal to all managed processes.
/// After that waits up to 5 seconds for children to exit, then sends SIGKILL to
/// all remaining children. Waits one more second for cleanup to finish, then exits.
void exit_handler() {
  if (!handler_set) { return; }
  thread_handler = false;
  if (reaper_thread) {
    // Send a child signal, to guarantee the thread wakes up immediately
    pthread_kill(reaper_thread->native_handle(), SIGCHLD);
    reaper_thread->join();
    delete reaper_thread;
    reaper_thread = 0;
  }
  if (plist.empty()) { return; }

  Event::Loop evLp;
  evLp.setup();

  uint64_t waitStart = Util::bootMS();

  // wait up to 0.5 second for applications to shut down
  uint64_t now = Util::bootMS();
  while (!plist.empty() && waitStart + 500 > now) {
    const std::set<pid_t> listcopy = plist;
    for (pid_t P : listcopy) {
      if (!Util::Procs::childRunning(P)) { plist.erase(P); }
    }
    if (!plist.empty() && waitStart + 500 > now) { evLp.await(waitStart + 500 - now); }
    now = Util::bootMS();
  }
  if (plist.empty()) { return; }

  INFO_MSG("Waiting up to %d seconds for %zu processes...", Util::Procs::kill_timeout, plist.size());
  // wait up to 10 seconds for applications to shut down

  uint64_t nextSignal = 0;
  while (!plist.empty() && waitStart + 1000 * Util::Procs::kill_timeout > now) {
    const std::set<pid_t> listcopy = plist;
    for (pid_t P : listcopy) {
      if (!Util::Procs::childRunning(P)) {
        plist.erase(P);
      } else {
        if (nextSignal <= now) {
          INFO_MSG("SIGINT %d", P);
          kill(P, SIGINT);
        }
      }
    }
    if (nextSignal <= now) { nextSignal = now + 1000; }
    if (!plist.empty() && waitStart + 1000 * Util::Procs::kill_timeout > now) {
      uint64_t waitTime = waitStart + 1000 * Util::Procs::kill_timeout - now;
      if (waitTime > 1000) { waitTime = 1000; }
      evLp.await(waitTime);
    }
    now = Util::bootMS();
  }
  if (plist.empty()) { return; }

  ERROR_MSG("Sending SIGKILL to remaining %zu children", plist.size());
  // send sigkill to all remaining
  for (pid_t P : plist) {
    INFO_MSG("SIGKILL %d", P);
    kill(P, SIGKILL);
  }

  INFO_MSG("Last chance for %d children to terminate.", (int)plist.size());
  waitStart = now = Util::bootMS();
  while (!plist.empty() && waitStart + 500 > now) {
    const std::set<pid_t> listcopy = plist;
    for (pid_t P : listcopy) {
      if (!Util::Procs::childRunning(P)) { plist.erase(P); }
    }
    if (!plist.empty() && waitStart + 500 > now) { evLp.await(waitStart + 500 - now); }
    now = Util::bootMS();
  }
  if (plist.empty()) { return; }
  FAIL_MSG("Giving up with %zu processes still running", plist.size());
}

// Joins the reaper thread, if any, before a fork
void Util::Procs::fork_prepare(){
  std::lock_guard<std::mutex> guard(reaperMutex);
  if (handler_set){
    thread_handler = false;
    if (reaper_thread){
      // Send a child signal, to guarantee the thread wakes up immediately
      pthread_kill(reaper_thread->native_handle(), SIGCHLD);
      reaper_thread->join();
      delete reaper_thread;
      reaper_thread = 0;
    }
  }
}

/// Thread that loops until thread_handler is false.
/// Reaps available children and then sleeps for a second.
/// Not done in signal handler so we can use a mutex to prevent race conditions.
void grim_reaper(){
  Util::nameThread("grim_reaper");
  // Block most signals, so we don't catch them in this thread
  Util::Procs::blockSignals();

  VERYHIGH_MSG("Grim reaper start");
  while (thread_handler) {
    Util::Procs::reap();
    if (thread_handler) { Util::sleep(1000); }
  }
  VERYHIGH_MSG("Grim reaper stop");
}

void Util::Procs::blockSignals() {
  sigset_t x;
  sigemptyset(&x);
  sigaddset(&x, SIGUSR1);
  sigaddset(&x, SIGUSR2);
  sigaddset(&x, SIGHUP);
  sigaddset(&x, SIGINT);
  sigaddset(&x, SIGTERM);
  sigaddset(&x, SIGCONT);
  sigaddset(&x, SIGPIPE);
  pthread_sigmask(SIG_SETMASK, &x, 0);
}

void Util::Procs::unblockSignals() {
  sigset_t x;
  sigemptyset(&x);
  pthread_sigmask(SIG_SETMASK, &x, 0);
}

/// Restarts reaper thread if it was joined
void Util::Procs::fork_complete(){
  std::lock_guard<std::mutex> guard(reaperMutex);
  if (handler_set){

    struct sigaction old_action;
    sigaction(SIGCHLD, 0, &old_action);
    if (old_action.sa_handler == childsig_handler){
      thread_handler = true;
      reaper_thread = new std::thread(grim_reaper);
    }
  }
}

/// Sets up exit and childsig handlers.
/// Spawns grim_reaper. exit handler despawns grim_reaper
/// Called by every Start* function.
void Util::Procs::setHandler(){
  std::lock_guard<std::mutex> guard(reaperMutex);
  if (!handler_set){

    struct sigaction old_action;
    sigaction(SIGCHLD, 0, &old_action);
    if (old_action.sa_handler == SIG_DFL || old_action.sa_handler == SIG_IGN){
      MEDIUM_MSG("Setting child signal handler, since signals were default or ignored before");
      thread_handler = true;
      reaper_thread = new std::thread(grim_reaper);
      struct sigaction new_action;
      new_action.sa_handler = childsig_handler;
      sigemptyset(&new_action.sa_mask);
      new_action.sa_flags = 0;
      sigaction(SIGCHLD, &new_action, NULL);
    }else{
      VERYHIGH_MSG("Not setting child signal handler; already handled elsewhere");
    }
    atexit(exit_handler);
    handler_set = true;
  }
}

/// Waits on all child processes, cleaning up internal structures as needed, then exits
void Util::Procs::reap(){
  int status;
  pid_t ret = -1;
  while (ret != 0){
    // Liveness observers must not overtake publication of the collected exit status.
    std::lock_guard<std::mutex> guard(plistMutex);
    ret = waitpid(-1, &status, WNOHANG);
    if (ret <= 0){// ignore, would block otherwise
      if (ret == 0 || errno != EINTR){break;}
      continue;
    }
    int exitcode;
    if (WIFEXITED(status)){
      exitcode = WEXITSTATUS(status);
    }else if (WIFSIGNALED(status)){
      exitcode = -WTERMSIG(status);
    }else{// not possible
      break;
    }
    {
      bool ignoreExit = ignoredExitCodePids.count(ret);
      ignoredExitCodePids.erase(ret);
      if (!ignoreExit) { exitCodeMap[ret] = exitcode; }
      if (plist.count(ret)){
        HIGH_MSG("Process %d fully terminated with code %d", ret, exitcode);
        plist.erase(ret);
      }else{
        HIGH_MSG("Child process %d exited with code %d", ret, exitcode);
      }
    }
  }
}

Util::ErrorTail::~ErrorTail() {
  stop();
}

void Util::ErrorTail::start(int newFd) {
  stop();
  if (newFd < 0) { return; }
  fd = newFd;
  {
    std::lock_guard<std::mutex> guard(mutex);
    tail.clear();
  }
  reading = true;
  reader = new std::thread(&ErrorTail::readLoop, this);
}

void Util::ErrorTail::stop() {
  if (reader) {
    reading = false;
    reader->join();
    delete reader;
    reader = 0;
  }
  if (fd >= 0) {
    close(fd);
    fd = -1;
  }
}

bool Util::ErrorTail::waitForEnd(uint64_t maxMs) const {
  const uint64_t deadline = Util::bootMS() + maxMs;
  while (reading && Util::bootMS() < deadline) { Util::sleep(10); }
  return !reading;
}

void Util::ErrorTail::readLoop() {
  static const size_t keep = 4096;
  char buffer[1024];
  while (reading) {
    struct pollfd waiting = {fd, POLLIN, 0};
    const int ready = poll(&waiting, 1, 100);
    if (ready < 0 && errno != EINTR) { break; }
    if (ready <= 0) { continue; }
    const ssize_t count = read(fd, buffer, sizeof(buffer));
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) { continue; }
    // Every writer closed the pipe: the child and whatever it started have exited.
    if (count <= 0) { break; }
    std::lock_guard<std::mutex> guard(mutex);
    tail.append(buffer, count);
    if (tail.size() > keep) { tail.erase(0, tail.size() - keep); }
  }
  reading = false;
}

std::string Util::ErrorTail::lastLines(size_t maxLines) const {
  std::string text;
  {
    std::lock_guard<std::mutex> guard(mutex);
    text = tail;
  }
  // Progress lines, as ffmpeg writes them, end in a carriage return.
  std::deque<std::string> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find_first_of("\r\n", start);
    if (end == std::string::npos) { end = text.size(); }
    std::string line = text.substr(start, end - start);
    while (line.size() && isspace((unsigned char)line.back())) { line.pop_back(); }
    if (line.size()) {
      for (char & c : line) {
        if ((unsigned char)c < 32 && c != '\t') { c = ' '; }
      }
      lines.push_back(line);
      if (lines.size() > maxLines) { lines.pop_front(); }
    }
    start = end + 1;
  }
  std::string ret;
  for (const std::string & line : lines) { ret += (ret.size() ? " | " : "") + line; }
  return ret;
}

void Util::Procs::logSourceExit(pid_t pid, const std::string & command, const ErrorTail *tail) {
  if (pid <= 0) { return; }
  const uint64_t deadline = Util::bootMS() + 1000;
  int code = 0;
  bool exited = false;
  while (Util::bootMS() < deadline) {
    if (getExitCode(pid, code)) {
      exited = true;
      break;
    }
    // A child that is gone without an exit status was reaped by a caller that ignores it.
    if (!childRunning(pid)) {
      exited = getExitCode(pid, code);
      break;
    }
    Util::sleep(10);
  }
  std::string wrote;
  if (tail) {
    const uint64_t now = Util::bootMS();
    tail->waitForEnd(deadline > now ? deadline - now : 0);
    wrote = tail->lastLines();
    if (wrote.size()) { wrote = "; it last wrote: " + wrote; }
  }
  if (!exited) {
    WARN_MSG("Source command %s closed its output%s", command.c_str(), wrote.c_str());
  } else if (code == 0) {
    WARN_MSG("Source command %s exited with status 0%s", command.c_str(), wrote.c_str());
  } else if (code > 0) {
    FAIL_MSG("Source command %s exited with status %d%s", command.c_str(), code, wrote.c_str());
  } else {
    FAIL_MSG("Source command %s was killed by signal %d (%s)%s", command.c_str(), -code, strsignal(-code), wrote.c_str());
  }
}

/// Discards any stored exit code and ignores the next reap for this pid.
void Util::Procs::ignoreExitCode(pid_t pid) {
  std::lock_guard<std::mutex> guard(plistMutex);
  exitCodeMap.erase(pid);
  ignoredExitCodePids.insert(pid);
}

/// Returns stored exit code for a reaped process and removes the entry.
/// Returns false if the process has not been reaped yet.
bool Util::Procs::getExitCode(pid_t pid, int & code) {
  std::lock_guard<std::mutex> guard(plistMutex);
  auto it = exitCodeMap.find(pid);
  if (it == exitCodeMap.end()) { return false; }
  code = it->second;
  exitCodeMap.erase(it);
  return true;
}

/// Runs the given command and returns the stdout output as a string.
/// \param maxWait amount of milliseconds to wait for new output to come in over stdout before aborting
std::string Util::Procs::getOutputOf(const char *const *argv, uint64_t maxWait) {
  int fout = -1;
  uint64_t deadline = Util::bootMS() + maxWait;
  pid_t myProc = StartPiped(argv, 0, &fout, 0);
  Socket::Connection O(-1, fout);
  O.setBlocking(false);
  Util::ResizeablePointer ret;
  Event::Loop evL;
  evL.addSocket(fout, [&ret, &O](void *){
    while (O.spool()){
      O.Received().remove(ret, O.Received().bytes(999999999));
    }
  }, 0);
  while (O){
    uint64_t currTime = Util::bootMS();
    if (currTime >= deadline){
      WARN_MSG("Process execution deadline passed: %" PRIu64 "ms", maxWait);
      Procs::Murder(myProc);
      O.close();
      break;
    }
    evL.await(deadline - currTime);
  }
  if (childRunning(myProc)){Procs::Murder(myProc);}
  return std::string(ret, ret.size());
}

/// Runs the given command and returns the stdout output as a string.
/// \param maxWait amount of milliseconds to wait before shutting down the spawned process
/// \param maxValBytes amount of Bytes allowed in the output before shutting down the spawned process
std::string Util::Procs::getLimitedOutputOf(char *const *argv, uint64_t maxWait, uint32_t maxValBytes){
  int fout = -1;
  uint64_t waitedFor = 0;
  uint8_t tries = 0;
  pid_t myProc = StartPiped(argv, NULL, &fout, NULL);
  Socket::Connection O(-1, fout);
  O.setBlocking(false);
  Util::ResizeablePointer ret;
  std::string fullCmd;
  uint8_t idx = 0;
  while (argv[idx]){
    fullCmd += argv[idx++];
    fullCmd += " ";
  }
  while (childRunning(myProc) || O){
    if (O.spool() || O.Received().size()){
      tries = 0;
      while (O.Received().size()){
        std::string & t = O.Received().get();
        ret.append(t);
        t.clear();
      }
    }else{
      if (waitedFor > maxWait){
        WARN_MSG("Reached timeout of %" PRIu64 " ms. Killing process with command %s...", maxWait, fullCmd.c_str());
        break;
      }
      else {
        uint64_t waitTime = Util::expBackoffMs(tries++, 10, maxWait);
        Util::sleep(waitTime);
        waitedFor += waitTime;
      }
    }
    if (ret.size() > maxValBytes){
      WARN_MSG("Have a limit of %" PRIu32 "B, but received %zuB of data. Killing process with command %s...",  maxValBytes, ret.size(), fullCmd.c_str());
      break;
    }
  }
  O.close();
  // Stop the process if it is still running
  if (childRunning(myProc)){
    Stop(myProc);
    waitedFor = 0;
  }
  // Give it a few seconds, but then forcefully stop it
  while (childRunning(myProc)){
    if (waitedFor > 2000){
      Murder(myProc);
      break;
    }else{
      waitedFor += 50;
      Util::sleep(50);
    }
  }
  return std::string(ret, ret.size());
}

std::string Util::Procs::getLimitedOutputOf(const std::deque<std::string> & argDeq, uint64_t maxWait, uint32_t maxValBytes) {
  return getLimitedOutputOf(dequeToArgv(argDeq).data(), maxWait, maxValBytes);
}

std::string Util::Procs::getOutputOf(const std::deque<std::string> & argDeq, uint64_t maxWait) {
  return getOutputOf(dequeToArgv(argDeq).data(), maxWait);
}

pid_t Util::Procs::StartPiped(const std::deque<std::string> & argDeq, int *fdIn, int *fdOut, int *fdErr) {
  return Util::Procs::StartPiped(dequeToArgv(argDeq).data(), fdIn, fdOut, fdErr);
}

/// Whether a command that comes from configuration (a source, a target, a process, a trigger
/// handler and so on) may be run. Every such command must be checked with this before it is started.
/// MIST_ALLOWED_COMMANDS lists the allowed programs, separated by commas. Each must equal the
/// first word of the command, so a name without a path only allows that name, looked up in PATH.
/// "*" allows every command and an empty list allows none. Without the variable only ffmpeg is
/// allowed. Processes inherit it from the controller, and no configuration can change it.
bool Util::Procs::mayRunConfigured(const std::deque<std::string> & argDeq) {
  if (argDeq.size() && argDeq[0].size()) {
    const char *allowed = getenv("MIST_ALLOWED_COMMANDS");
    const std::string list = allowed ? allowed : "ffmpeg";
    for (size_t start = 0; start <= list.size();) {
      const size_t end = std::min(list.find(',', start), list.size());
      const std::string program = list.substr(start, end - start);
      if (program == "*" || program == argDeq[0]) { return true; }
      start = end + 1;
    }
  }
  FAIL_MSG("Not running a configured command: MIST_ALLOWED_COMMANDS does not list '%s'", argDeq.size() ? argDeq[0].c_str() : "");
  return false;
}

/// Checks a command from configuration with mayRunConfigured, and puts MistUtilSandbox in front of
/// it when the environment configures a sandbox for such commands (MIST_CONFIGURED_READ_PATHS,
/// MIST_CONFIGURED_WRITE_PATHS or MIST_CONFIGURED_NET; see util_sandbox.cpp). On a kernel without
/// Landlock, or without the helper next to this program, the command runs unconfined with one
/// warning, unless MIST_CONFIGURED_SANDBOX is "required": then it does not run.
/// \return whether the command may be started, as args now are.
bool Util::Procs::prepareConfigured(std::deque<std::string> & args) {
  if (!mayRunConfigured(args)) { return false; }
  if (!getenv("MIST_CONFIGURED_READ_PATHS") && !getenv("MIST_CONFIGURED_WRITE_PATHS") && !getenv("MIST_CONFIGURED_NET")) {
    return true;
  }
  const char *mode = getenv("MIST_CONFIGURED_SANDBOX");
  const bool required = mode && !strcmp(mode, "required");
  static std::mutex warnMutex;
  static bool warned = false;
  std::string missing;
#if defined(__linux__) && defined(SYS_landlock_create_ruleset)
  long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, 1U /* LANDLOCK_CREATE_RULESET_VERSION */);
  // Tests act as if the kernel had no Landlock with 0 (see util_sandbox.cpp).
  const char *testAbi = getenv("MIST_CONFIGURED_SANDBOX_TEST_ABI");
  if (testAbi && *testAbi && atol(testAbi) < 1) {
    abi = 0;
    errno = EOPNOTSUPP;
  }
  if (abi < 1) { missing = std::string("the kernel has no Landlock (") + strerror(errno) + ")"; }
#else
  missing = "configured commands can only be confined on Linux";
#endif
  const std::string helper = Util::getMyPath() + "MistUtilSandbox";
  if (missing.empty() && access(helper.c_str(), X_OK)) { missing = helper + " is missing"; }
  if (!missing.empty()) {
    if (required) {
      FAIL_MSG("Not running %s: a sandbox is required, but %s", args[0].c_str(), missing.c_str());
      return false;
    }
    std::lock_guard<std::mutex> guard(warnMutex);
    if (!warned) { WARN_MSG("Configured commands run without their sandbox: %s", missing.c_str()); }
    warned = true;
    return true;
  }
  args.push_front("--");
  args.push_front("1");
  args.push_front("--policy-version");
  args.push_front(helper);
  return true;
}

pid_t Util::Procs::StartPiped(const char *const *argv) {
  int fdIn = STDIN_FILENO, fdOut = STDOUT_FILENO, fdErr = STDERR_FILENO;
  return Util::Procs::StartPiped(argv, &fdIn, &fdOut, &fdErr);
}

pid_t Util::Procs::StartPiped(const char *const *argv, int *fdIn, int *fdOut, int *fdErr) {
  return Util::Procs::StartPiped(argv, fdIn, fdOut, fdErr, environ);
}

pid_t Util::Procs::StartPiped(const std::deque<std::string> & argDeq, int *fdIn, int *fdOut, int *fdErr,
                              const std::deque<std::string> & env) {
  return Util::Procs::StartPiped(dequeToArgv(argDeq).data(), fdIn, fdOut, fdErr, dequeToArgv(env).data());
}

/// Starts a new process with given fds if the name is not already active.
/// \return 0 if process was not started, process PID otherwise.
/// \arg argv Command for this process.
/// \arg fdIn Standard input file descriptor. If null, /dev/null is assumed. Otherwise, if arg
/// contains -1, a new fd is automatically allocated and written into this arg. Then the arg will be
/// used as fd. \arg fdOut Same as fdIn, but for stdout. \arg fdOut Same as fdIn, but for stderr.
/// \arg envp The child's environment.
namespace {
  int processPipe(int fds[2]) {
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC);
#else
    if (pipe(fds)) { return -1; }
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) < 0) {
      const int error = errno;
      close(fds[0]);
      close(fds[1]);
      errno = error;
      return -1;
    }
    return 0;
#endif
  }
} // namespace

pid_t Util::Procs::StartPiped(const char *const *argv, int *fdIn, int *fdOut, int *fdErr, char *const *envp) {
  // NOTE: this function fails if you try and use the same values for all fds
  // Mist may run with its own library directories in the loader's search path (its service unit or
  // container sets them, or a wrapper does). Another program would load Mist's bundled libraries in
  // place of its own and can fail to start: an ffmpeg that binds the host libva-x11 against the
  // libva Mist ships exits with status 127. Mist's own programs find their libraries by DT_RPATH
  // and keep the variables as they are, for builds that have none.
  std::deque<std::string> otherEnv;
  std::vector<char *> otherEnvp;
  if (argv && argv[0] && !Util::isOwnProgram(argv[0])) {
    otherEnv = Util::environmentForOtherPrograms(envp);
    otherEnvp = dequeToArgv(otherEnv);
    envp = otherEnvp.data();
  }
  pid_t pid;
  int pipein[2], pipeout[2], pipeerr[2];
  setHandler();
  posix_spawn_file_actions_t childFdActions;
  posix_spawn_file_actions_init(&childFdActions);
  std::deque<int> fd_unused;

  auto fdNotUnder3 = [&fd_unused](int & fd) {
    while (fd < 3) {
      fd_unused.push_back(fd);
      fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    }
  };

  if (fdIn && *fdIn == -1) {
    if (processPipe(pipein) < 0) {
      ERROR_MSG("stdin pipe creation failed for process %s, reason: %s", argv[0], strerror(errno));
      return 0;
    }
    fdNotUnder3(pipein[0]);
    fdNotUnder3(pipein[1]);
  }

  if (fdOut && *fdOut == -1) {
    if (processPipe(pipeout) < 0) {
      ERROR_MSG("stdout pipe creation failed for process %s, reason: %s", argv[0], strerror(errno));
      if (fdIn && *fdIn == -1) {
        close(pipein[0]);
        close(pipein[1]);
      }
      return 0;
    }
    fdNotUnder3(pipeout[0]);
    fdNotUnder3(pipeout[1]);
  }

  if (fdErr && *fdErr == -1) {
    if (processPipe(pipeerr) < 0) {
      ERROR_MSG("stderr pipe creation failed for process %s, reason: %s", argv[0], strerror(errno));
      if (fdIn && *fdIn == -1) {
        close(pipein[0]);
        close(pipein[1]);
      }
      if (fdOut && *fdOut == -1) {
        close(pipeout[0]);
        close(pipeout[1]);
      }
      return 0;
    }
    fdNotUnder3(pipeerr[0]);
    fdNotUnder3(pipeerr[1]);
  }

  while (fd_unused.size()) {
    close(fd_unused.back());
    fd_unused.pop_back();
  }

  {
    // The child closes every listed socket that is still open. A listed socket that was closed
    // elsewhere may have lent its number to one of this child's pipes, which must stay open.
    std::set<int> pipes;
    if (fdIn && *fdIn == -1) { pipes.insert({pipein[0], pipein[1]}); }
    if (fdOut && *fdOut == -1) { pipes.insert({pipeout[0], pipeout[1]}); }
    if (fdErr && *fdErr == -1) { pipes.insert({pipeerr[0], pipeerr[1]}); }
    // Descriptors the caller hands to the child as its stdio stay open until they are dup'ed.
    std::set<int> handed;
    for (const int *fd : {fdIn, fdOut, fdErr}) {
      if (fd && *fd >= 0) { handed.insert(*fd); }
    }
    std::lock_guard<std::mutex> guard(plistMutex);
    for (auto it = Util::Procs::socketList.begin(); it != Util::Procs::socketList.end();) {
      if (pipes.count(*it) || (fcntl(*it, F_GETFD) == -1 && errno == EBADF)) {
        it = Util::Procs::socketList.erase(it);
        continue;
      }
      if (handed.count(*it)) {
        ++it;
        continue;
      }
      const int error = posix_spawn_file_actions_addclose(&childFdActions, *it);
#if defined(_WIN32) || defined(CYGWIN)
      fcntl(*it, F_SETFD, FD_CLOEXEC);
#endif
      if (error) { INFO_MSG("errno closing socket %d: %s", *it, strerror(error)); }
      ++it;
    }
  }

  std::set<int> fd_close;

  if (!fdIn) {
    posix_spawn_file_actions_addopen(&childFdActions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  } else if (*fdIn == -1) {
    posix_spawn_file_actions_addclose(&childFdActions, pipein[1]);
    posix_spawn_file_actions_adddup2(&childFdActions, pipein[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&childFdActions, pipein[0]);
  } else if (*fdIn != STDIN_FILENO) {
    posix_spawn_file_actions_adddup2(&childFdActions, *fdIn, STDIN_FILENO);
    fd_close.insert(*fdIn);
  }

  if (!fdOut) {
    posix_spawn_file_actions_addopen(&childFdActions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  } else if (*fdOut == -1) {
    posix_spawn_file_actions_addclose(&childFdActions, pipeout[0]);
    posix_spawn_file_actions_adddup2(&childFdActions, pipeout[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&childFdActions, pipeout[1]);
  } else if (*fdOut != STDOUT_FILENO) {
    posix_spawn_file_actions_adddup2(&childFdActions, *fdOut, STDOUT_FILENO);
    fd_close.insert(*fdOut);
  }

  if (!fdErr) {
    posix_spawn_file_actions_addopen(&childFdActions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  } else if (*fdErr == -1) {
    posix_spawn_file_actions_addclose(&childFdActions, pipeerr[0]);
    posix_spawn_file_actions_adddup2(&childFdActions, pipeerr[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&childFdActions, pipeerr[1]);
  } else if (*fdErr != STDERR_FILENO) {
    posix_spawn_file_actions_adddup2(&childFdActions, *fdErr, STDERR_FILENO);
    fd_close.insert(*fdErr);
  }

  for (int fd : fd_close) { posix_spawn_file_actions_addclose(&childFdActions, fd); }
  int ret;
  // do{
  ret = posix_spawnp(&pid, argv[0], &childFdActions, NULL, (char *const *)argv, envp);
  // }while (ret && errno == EINTR);
  posix_spawn_file_actions_destroy(&childFdActions);

  // posix_spawnp returns its error instead of setting errno.
  if (ret) { FAIL_MSG("Could not start process %s: %s", Util::argStr(argv).c_str(), strerror(ret)); }

  if (fdIn && *fdIn == -1) {
    close(pipein[0]); // close unused read end
    if (ret) {
      close(pipein[1]);
    } else {
      *fdIn = pipein[1];
    }
  }
  if (fdOut && *fdOut == -1) {
    close(pipeout[1]); // close unused write end
    if (ret) {
      close(pipeout[0]);
    } else {
      *fdOut = pipeout[0];
    }
  }
  if (fdErr && *fdErr == -1) {
    close(pipeerr[1]); // close unused error end
    if (ret) {
      close(pipeerr[0]);
    } else {
      *fdErr = pipeerr[0];
    }
  }

  if (ret) {
    errno = ret;
    return 0;
  }

  {
    std::lock_guard<std::mutex> guard(plistMutex);
    plist.insert(pid);
  }

  HIGH_MSG("Piped process %s started, PID %d", Util::argStr(argv).c_str(), pid);
  return pid;
}

/// Stops the process with this pid, if running.
/// \arg name The PID of the process to stop.
void Util::Procs::Stop(pid_t name){
  kill(name, SIGTERM);
}

void Util::Procs::hangup(pid_t name) {
  kill(name, SIGHUP);
}

/// Stops the process with this pid, if running.
/// \arg name The PID of the process to murder.
void Util::Procs::Murder(pid_t name){
  kill(name, SIGKILL);
}

/// (Attempts to) stop all running child processes.
void Util::Procs::StopAll(){
  std::set<pid_t> listcopy;
  {
    std::lock_guard<std::mutex> guard(plistMutex);
    listcopy = plist;
  }
  std::set<pid_t>::iterator it;
  for (it = listcopy.begin(); it != listcopy.end(); it++){Stop(*it);}
}

/// Returns the number of active child processes.
int Util::Procs::Count(){
  std::lock_guard<std::mutex> guard(plistMutex);
  return plist.size();
}

/// Returns true if a process with this PID is currently active.
bool Util::Procs::isActive(pid_t name){
  return (kill(name, 0) == 0);
}

/// Forget about the given PID, keeping it running on shutdown.
void Util::Procs::forget(pid_t pid){
  std::lock_guard<std::mutex> guard(plistMutex);
  plist.erase(pid);
}

/// Remember the given PID, killing it on shutdown.
void Util::Procs::remember(pid_t pid){
  std::lock_guard<std::mutex> guard(plistMutex);
  plist.insert(pid);
}
