/// MistUtilSandbox: confines a command from the configuration with Landlock, then executes it.
///
/// Mist puts this program in front of a configured command (a source, target, process, trigger
/// handler or custom variable command that MIST_ALLOWED_COMMANDS allowed) when the environment
/// configures a sandbox; see Util::Procs::prepareConfigured. It is single-threaded and runs once per
/// start, so its rules see the files and device nodes that exist at that moment.
///
/// Usage: MistUtilSandbox [--print] --policy-version 1 -- program [arguments...]
///
/// The policy comes from the environment, which the command inherits unchanged:
///  - MIST_CONFIGURED_READ_PATHS: colon-separated files and folders the command may read and execute.
///  - MIST_CONFIGURED_WRITE_PATHS: colon-separated files and folders it may also write, create and
///    remove in.
///  - MIST_CONFIGURED_NET: "any" allows network access; anything else allows none (TCP always, UDP
///    where the kernel can restrict it, and MPTCP sockets and io_uring through a seccomp filter).
///  - MIST_CONFIGURED_SANDBOX_TEST_ABI: for tests only, acts as if the kernel had this older
///    Landlock ABI, or none with 0.
///  - MIST_CONFIGURED_DEVICES: colon-separated glob patterns of device nodes the command may open
///    for reading and writing and send ioctls to. Unset, these are the basic character devices and
///    the nodes of GPUs, video capture and accelerators, so hardware encoding and decoding keep
///    working. Never all of /dev: that holds Mist's stream memory in /dev/shm.
/// Hardware drivers also read /sys and /proc/driver, which every sandboxed command may read.
///
/// Without Landlock in the kernel, Mist does not start this helper (see prepareConfigured). When the
/// kernel has Landlock but a rule or the restriction cannot be applied, the command does not run:
/// this program exits with 126. --print prints the rules instead of running anything.
#include <mist/defines.h>
#include <mist/procs.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <glob.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace {
  // The Landlock interface, defined here because distribution kernel headers lag the kernel.
  const uint64_t FS_EXECUTE = 1ULL << 0, FS_WRITE_FILE = 1ULL << 1, FS_READ_FILE = 1ULL << 2, FS_READ_DIR = 1ULL << 3,
                 FS_REFER = 1ULL << 13, FS_TRUNCATE = 1ULL << 14, FS_IOCTL_DEV = 1ULL << 15;
  const uint64_t FS_ABI1 = (1ULL << 13) - 1; // execute through make_sym
  const uint64_t NET_BIND_TCP = 1ULL << 0, NET_CONNECT_TCP = 1ULL << 1, NET_BIND_UDP = 1ULL << 2, NET_SEND_UDP = 1ULL << 3;
  const uint64_t SCOPE_ABSTRACT_UNIX = 1ULL << 0, SCOPE_SIGNAL = 1ULL << 1;
  const uint32_t CREATE_RULESET_VERSION = 1U << 0;
  const uint32_t RULE_PATH_BENEATH = 1;
  const uint32_t RESTRICT_SELF_LOG_NEW_EXEC_ON = 1U << 1;
  const int POLICY_VERSION = 1;
  const int REFUSED = 126;

  struct RulesetAttr {
      uint64_t fs, net, scoped;
  };
  struct PathBeneath {
      uint64_t allowed;
      int32_t parentFd;
  } __attribute__((packed));

  const char *DEFAULT_DEVICES = "/dev/null:/dev/zero:/dev/full:/dev/random:/dev/urandom:/dev/dri/*:/dev/nvidia*:"
                                "/dev/nvidia-caps/*:/dev/video*:/dev/media*:/dev/accel/*:/dev/dma_heap/*:"
                                "/dev/kfd:/dev/vchiq:/dev/vcsm-cma";
  const char *HARDWARE_READ = "/sys:/proc/driver";

#ifdef SYS_landlock_create_ruleset
  long createRuleset(const RulesetAttr *attr, size_t size, uint32_t flags) {
    return syscall(SYS_landlock_create_ruleset, attr, size, flags);
  }
  long addRule(int ruleset, const PathBeneath & rule) {
    return syscall(SYS_landlock_add_rule, ruleset, RULE_PATH_BENEATH, &rule, 0);
  }
  long restrictSelf(int ruleset, uint32_t flags) {
    return syscall(SYS_landlock_restrict_self, ruleset, flags);
  }
#else
  long createRuleset(const RulesetAttr *, size_t, uint32_t) {
    errno = ENOSYS;
    return -1;
  }
  long addRule(int, const PathBeneath &) {
    errno = ENOSYS;
    return -1;
  }
  long restrictSelf(int, uint32_t) {
    errno = ENOSYS;
    return -1;
  }
#endif

  std::vector<std::string> split(const char *list) {
    std::vector<std::string> out;
    if (!list) { return out; }
    const std::string all = list;
    for (size_t start = 0; start <= all.size();) {
      const size_t end = std::min(all.find(':', start), all.size());
      if (end > start) { out.push_back(all.substr(start, end - start)); }
      start = end + 1;
    }
    return out;
  }

  /// One rule: a path and the rights it gets. Device rules come from patterns that may match
  /// nothing on this machine.
  struct Rule {
      std::string path;
      uint64_t rights;
      const char *kind;
  };

  bool printOnly = false;

  /// Adds a rule for an existing path. A path that does not exist is left out, so a policy can name
  /// folders that only some machines have. Any other failure refuses the command.
  bool apply(int ruleset, const Rule & rule, uint64_t handled) {
    PathBeneath beneath;
    beneath.parentFd = open(rule.path.c_str(), O_PATH | O_CLOEXEC);
    if (beneath.parentFd < 0) {
      if (errno == ENOENT || errno == ENOTDIR) { return true; }
      FAIL_MSG("Sandbox: cannot use %s %s: %s", rule.kind, rule.path.c_str(), strerror(errno));
      return false;
    }
    struct stat st;
    const bool dir = !fstat(beneath.parentFd, &st) && S_ISDIR(st.st_mode);
    // Rights that only mean something for folders may not be put on a file.
    const uint64_t fileRights = FS_EXECUTE | FS_WRITE_FILE | FS_READ_FILE | FS_TRUNCATE | FS_IOCTL_DEV;
    beneath.allowed = rule.rights & handled & (dir ? handled : fileRights);
    if (printOnly) {
      printf("%s %s 0x%llx\n", rule.kind, rule.path.c_str(), (unsigned long long)beneath.allowed);
      close(beneath.parentFd);
      return true;
    }
    const bool ok = !beneath.allowed || !addRule(ruleset, beneath);
    if (!ok) { FAIL_MSG("Sandbox: cannot add %s %s: %s", rule.kind, rule.path.c_str(), strerror(errno)); }
    close(beneath.parentFd);
    return ok;
  }

  /// With network off, refuses what Landlock's network rules do not see: MPTCP sockets, which reach
  /// the network like TCP ones, and io_uring, which creates sockets without the socket call. A
  /// program of another architecture (a 32-bit one on a 64-bit kernel) gets no system calls at all:
  /// its socket calls have other numbers and arguments this filter cannot check.
  /// \return false if the filter could not be installed.
  bool denySocketsLandlockMisses() {
#if defined(__x86_64__)
    const uint32_t arch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
    const uint32_t arch = AUDIT_ARCH_AARCH64;
#else
    // No filter for this architecture: MPTCP stays open, as on a kernel without seccomp.
    WARN_MSG("Sandbox: MPTCP sockets stay open on this architecture");
    return true;
#endif
    const uint32_t mptcp = 262; // IPPROTO_MPTCP
    struct sock_filter filter[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
      // x32 system calls: another numbering on the same architecture.
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_io_uring_setup, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_socket, 0, 3),
      // The low half of the third argument, the protocol.
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2])),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, mptcp, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {(unsigned short)(sizeof(filter) / sizeof(filter[0])), filter};
    return !prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program, 0, 0);
  }

  /// Closes every descriptor above stderr: one the command inherits would reach past the rules.
  void closeInherited() {
#ifdef SYS_close_range
    if (!syscall(SYS_close_range, 3U, ~0U, 0U)) { return; }
#endif
    const long max = sysconf(_SC_OPEN_MAX);
    for (long fd = 3; fd < (max > 0 ? max : 1024); ++fd) { close(fd); }
  }
} // namespace

int main(int argc, char *argv[]) {
  int arg = 1;
  int version = 0;
  for (; arg < argc; ++arg) {
    if (!strcmp(argv[arg], "--")) {
      ++arg;
      break;
    }
    if (!strcmp(argv[arg], "--version") || !strcmp(argv[arg], "-v")) {
      printf("Version: " PACKAGE_VERSION ", release " RELEASE "\n");
      return 0;
    }
    if (!strcmp(argv[arg], "--print")) {
      printOnly = true;
    } else if (!strcmp(argv[arg], "--policy-version") && arg + 1 < argc) {
      version = atoi(argv[++arg]);
    } else {
      FAIL_MSG("Sandbox: unknown option %s", argv[arg]);
      return REFUSED;
    }
  }
  if (version != POLICY_VERSION) {
    FAIL_MSG("Sandbox: Mist asks for policy version %d; this helper only knows version %d", version, POLICY_VERSION);
    return REFUSED;
  }
  if (arg >= argc && !printOnly) {
    FAIL_MSG("Sandbox: no command to run");
    return REFUSED;
  }

  // The command runs with the loader search paths every other program Mist starts gets (see
  // Util::Procs::StartPiped). This reads /proc/self/exe, so it comes before the ruleset.
  if (arg < argc && !Util::isOwnProgram(argv[arg])) { Util::dropOwnLibraryDirsFromEnvironment(); }

  long abi = createRuleset(0, 0, CREATE_RULESET_VERSION);
  // Tests act as if the kernel had an older Landlock, or none (0); never a newer one.
  const char *testAbi = getenv("MIST_CONFIGURED_SANDBOX_TEST_ABI");
  const bool olderAbi = testAbi && *testAbi && atol(testAbi) < abi;
  if (olderAbi) {
    abi = atol(testAbi);
    if (abi < 1) { errno = EOPNOTSUPP; }
  }
  if (abi < 1) {
    FAIL_MSG("Sandbox: the kernel has no Landlock (%s); not running %s", strerror(errno), arg < argc ? argv[arg] : "");
    return REFUSED;
  }

  const char *net = getenv("MIST_CONFIGURED_NET");
  const bool netNone = !net || strcmp(net, "any");
  RulesetAttr attr = {FS_ABI1, 0, 0};
  if (abi >= 2) { attr.fs |= FS_REFER; }
  if (abi >= 3) { attr.fs |= FS_TRUNCATE; }
  if (abi >= 5) { attr.fs |= FS_IOCTL_DEV; }
  if (netNone) {
    if (abi < 4) {
      FAIL_MSG("Sandbox: Landlock ABI %ld cannot restrict network access; not running %s", abi, arg < argc ? argv[arg] : "");
      return REFUSED;
    }
    attr.net = NET_BIND_TCP | NET_CONNECT_TCP;
  }
  if (abi >= 6) { attr.scoped = SCOPE_SIGNAL | (netNone ? SCOPE_ABSTRACT_UNIX : 0); }

  // UDP rights have no ABI number this helper can rely on: a kernel that does not know them refuses
  // the ruleset that names them, and then only TCP is restricted.
  long ruleset = -1;
  bool udp = false;
  // An older ABI than the kernel's only stands in for an older kernel when it leaves UDP open too.
  if (netNone && (!olderAbi || abi >= 10)) {
    RulesetAttr withUdp = attr;
    withUdp.net |= NET_BIND_UDP | NET_SEND_UDP;
    ruleset = createRuleset(&withUdp, sizeof(withUdp), 0);
    udp = ruleset >= 0;
  }
  if (ruleset < 0) { ruleset = createRuleset(&attr, sizeof(attr), 0); }
  if (ruleset < 0) {
    FAIL_MSG("Sandbox: cannot create a Landlock ruleset: %s", strerror(errno));
    return REFUSED;
  }
  if (netNone && !udp) { WARN_MSG("Sandbox: Landlock ABI %ld restricts TCP only; UDP stays open", abi); }

  const uint64_t readRights = FS_EXECUTE | FS_READ_FILE | FS_READ_DIR;
  const uint64_t deviceRights = FS_READ_FILE | FS_WRITE_FILE | FS_TRUNCATE | FS_IOCTL_DEV;
  std::vector<Rule> rules;
  for (const std::string & path : split(getenv("MIST_CONFIGURED_READ_PATHS"))) {
    rules.push_back({path, readRights, "read"});
  }
  for (const std::string & path : split(HARDWARE_READ)) { rules.push_back({path, FS_READ_FILE | FS_READ_DIR, "read"}); }
  for (const std::string & path : split(getenv("MIST_CONFIGURED_WRITE_PATHS"))) {
    rules.push_back({path, attr.fs, "write"});
  }
  const char *devices = getenv("MIST_CONFIGURED_DEVICES");
  for (const std::string & pattern : split(devices ? devices : DEFAULT_DEVICES)) {
    glob_t found;
    if (!glob(pattern.c_str(), GLOB_NOSORT, 0, &found)) {
      for (size_t i = 0; i < found.gl_pathc; ++i) {
        struct stat st;
        // Only device nodes: a pattern may not open up a folder or a file.
        if (!stat(found.gl_pathv[i], &st) && (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode))) {
          rules.push_back({found.gl_pathv[i], deviceRights, "device"});
        }
      }
    }
    globfree(&found);
  }
  for (const Rule & rule : rules) {
    if (!apply(ruleset, rule, attr.fs)) { return REFUSED; }
  }
  if (printOnly) {
    printf("abi %ld network %s udp %s\n", abi, netNone ? "none" : "any", udp ? "restricted" : "open");
    return 0;
  }

  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) {
    FAIL_MSG("Sandbox: cannot set no_new_privs: %s", strerror(errno));
    return REFUSED;
  }
  if (netNone && !denySocketsLandlockMisses()) {
    FAIL_MSG("Sandbox: cannot install the socket filter: %s", strerror(errno));
    return REFUSED;
  }
  // Denials are logged to the audit log, also those of the command this program executes.
  if (restrictSelf(ruleset, abi >= 7 ? RESTRICT_SELF_LOG_NEW_EXEC_ON : 0)) {
    FAIL_MSG("Sandbox: cannot restrict %s: %s", argv[arg], strerror(errno));
    return REFUSED;
  }
  closeInherited();
  execvp(argv[arg], argv + arg);
  FAIL_MSG("Sandbox: cannot execute %s: %s", argv[arg], strerror(errno));
  // The sandbox now hides /proc from this process: exit handlers that read it, such as the leak
  // check of a sanitizer build, would fail and turn this exit status into an abort.
  fflush(stderr);
  _exit(127);
}
