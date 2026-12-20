/// \file procs.h
/// Contains generic function headers for managing processes.

#pragma once
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <stdint.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

/// Contains utility code, not directly related to streaming media
namespace Util{

  std::vector<char *> dequeToArgv(const std::deque<std::string> & argDeq);

  /// This process's environment with every variable in vars set to its value, replacing an
  /// inherited value of the same name. A child started with it sees exactly these variables,
  /// without the process environment ever being modified.
  std::deque<std::string> environmentWith(const std::map<std::string, std::string> & vars);

  /// Whether path names one of Mist's own programs: a Mist* binary in the directory of this one.
  bool isOwnProgram(const char *path);

  /// The library search path searchPath (colon-separated, as in LD_LIBRARY_PATH) without the
  /// entries inside the directories Mist loads its own libraries from. Empty if none are left.
  std::string withoutOwnLibraryDirs(const std::string & searchPath);

  /// The environment envp with the library search paths of the dynamic loader (LD_LIBRARY_PATH,
  /// DYLD_LIBRARY_PATH, DYLD_FALLBACK_LIBRARY_PATH) reduced by withoutOwnLibraryDirs, and removed
  /// where nothing is left. Every program that is not Mist's own starts with it, so no command
  /// loads the libraries Mist bundles in place of its own.
  std::deque<std::string> environmentForOtherPrograms(char *const *envp);

  /// Applies environmentForOtherPrograms to this process's environment. For single-threaded
  /// programs only, right before they execute another program.
  void dropOwnLibraryDirsFromEnvironment();

  /// Keeps the last lines a child writes to a pipe, usually its stderr. A thread reads the pipe
  /// as fast as the child writes, so a chatty child never blocks on it; only the last bytes stay.
  class ErrorTail {
    public:
      ErrorTail() = default;
      ~ErrorTail();
      ErrorTail(const ErrorTail &) = delete;
      ErrorTail & operator=(const ErrorTail &) = delete;
      /// Starts reading fd, which this object then owns. Stops reading an earlier one first.
      void start(int fd);
      /// Stops reading and closes the pipe.
      void stop();
      /// Waits up to maxMs for the writers to close the pipe. Returns whether they did.
      bool waitForEnd(uint64_t maxMs) const;
      /// The last complete or partial lines read, at most maxLines of them, joined by " | ".
      std::string lastLines(size_t maxLines = 5) const;

    private:
      void readLoop();
      int fd = -1;
      std::atomic<bool> reading{false};
      std::thread *reader = 0;
      mutable std::mutex mutex;
      std::string tail;
  };

  /// Deals with spawning, monitoring and stopping child processes
  class Procs{
  public:
    static bool childRunning(pid_t p);
    static void fork_prepare();
    static void reap();
    static void fork_complete();
    static void setHandler();
    static std::string getOutputOf(const char *const *argv, uint64_t maxWait = 10000);
    static std::string getOutputOf(const std::deque<std::string> & argDeq, uint64_t maxWait = 10000);
    static std::string getLimitedOutputOf(char *const *argv, uint64_t maxWait, uint32_t maxValBytes);
    static std::string getLimitedOutputOf(const std::deque<std::string> & argDeq, uint64_t maxWait, uint32_t maxValBytes);
    static pid_t StartPiped(const char *const *argv, int *fdIn, int *fdOut, int *fdErr);
    static pid_t StartPiped(const char *const *argv);
    static pid_t StartPiped(const std::deque<std::string> & argDeq, int *fdIn, int *fdOut, int *fdErr);
    static pid_t StartPiped(const char *const *argv, int *fdIn, int *fdOut, int *fdErr, char *const *envp);
    static pid_t StartPiped(const std::deque<std::string> & argDeq, int *fdIn, int *fdOut, int *fdErr,
                            const std::deque<std::string> & env);
    static bool mayRunConfigured(const std::deque<std::string> & argDeq);
    static bool prepareConfigured(std::deque<std::string> & args);
    static void Stop(pid_t name);
    static void hangup(pid_t name);
    static void Murder(pid_t name);
    static void StopAll();
    static int Count();
    static bool isActive(pid_t name);
    static bool isRunning(pid_t pid);
    static void forget(pid_t pid);
    static void remember(pid_t pid);
    static void blockSignals();
    static void unblockSignals();
    static void ignoreExitCode(pid_t pid); ///< Discards any stored exit code and ignores the next reap for this pid
    static bool getExitCode(pid_t pid, int & code); ///< Returns true and sets code for a reaped process, false if not found
    /// Logs how the source command it started ended: why a source keeps restarting must show in the
    /// log. Waits up to a second for pid to exit, then logs its exit status and the last lines of tail.
    static void logSourceExit(pid_t pid, const std::string & command, const ErrorTail *tail);
    static std::set<int> socketList; ///< Holds sockets that should be closed before forking
    static int kill_timeout;
  };
}// namespace Util
