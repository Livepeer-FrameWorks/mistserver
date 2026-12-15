#pragma once

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <istream>
#include <set>
#include <string>
#include <vector>

namespace Controller {
  namespace RuntimeStats {
    struct PsiTotals {
        uint64_t some = 0;
        uint64_t full = 0;
        bool hasSome = false;
        bool hasFull = false;
    };

    inline PsiTotals parsePsiTotals(std::istream & input) {
      PsiTotals result;
      std::string line;
      while (std::getline(input, line)) {
        const size_t position = line.find("total=");
        if (position == std::string::npos) { continue; }
        const char *number = line.c_str() + position + 6;
        char *end = 0;
        errno = 0;
        const unsigned long long total = strtoull(number, &end, 10);
        if (errno || end == number || (*end && *end != ' ' && *end != '\t')) { continue; }
        if (line.rfind("some ", 0) == 0) {
          result.some = total;
          result.hasSome = true;
        } else if (line.rfind("full ", 0) == 0) {
          result.full = total;
          result.hasFull = true;
        }
      }
      return result;
    }

    struct PsiSample {
        uint64_t timeMs = 0;
        PsiTotals cpu;
        PsiTotals memory;
        PsiTotals io;

        bool complete() const { return cpu.hasSome && memory.hasSome && memory.hasFull && io.hasSome && io.hasFull; }
    };

    struct PsiRatios {
        uint16_t cpuSome = 0;
        uint16_t memorySome = 0;
        uint16_t memoryFull = 0;
        uint16_t ioSome = 0;
        uint16_t ioFull = 0;
    };

    inline uint16_t pressureRatioQ0_16(uint64_t current, uint64_t previous, uint64_t intervalUs) {
      if (!intervalUs || current < previous) { return 0; }
      const uint64_t delta = current - previous;
      if (delta >= intervalUs) { return 65535; }
      return (uint16_t)((long double)delta * 65535.0L / (long double)intervalUs);
    }

    class PsiDeltaTracker {
      public:
        bool update(const PsiSample & sample, PsiRatios & result) {
          result = PsiRatios();
          if (!sample.complete()) {
            haveBaseline = false;
            return false;
          }
          if (!haveBaseline || sample.timeMs <= previous.timeMs || !monotonic(sample)) {
            previous = sample;
            haveBaseline = true;
            return false;
          }
          const uint64_t intervalUs = (sample.timeMs - previous.timeMs) * 1000;
          result.cpuSome = pressureRatioQ0_16(sample.cpu.some, previous.cpu.some, intervalUs);
          result.memorySome = pressureRatioQ0_16(sample.memory.some, previous.memory.some, intervalUs);
          result.memoryFull = pressureRatioQ0_16(sample.memory.full, previous.memory.full, intervalUs);
          result.ioSome = pressureRatioQ0_16(sample.io.some, previous.io.some, intervalUs);
          result.ioFull = pressureRatioQ0_16(sample.io.full, previous.io.full, intervalUs);
          previous = sample;
          return true;
        }

      private:
        bool monotonic(const PsiSample & sample) const {
          return sample.cpu.some >= previous.cpu.some && sample.memory.some >= previous.memory.some &&
            sample.memory.full >= previous.memory.full && sample.io.some >= previous.io.some &&
            sample.io.full >= previous.io.full;
        }

        bool haveBaseline = false;
        PsiSample previous;
    };

    inline uint16_t cpuUsePermille(uint64_t previousTotal, uint64_t previousIdle, uint64_t currentTotal,
                                   uint64_t currentIdle, uint16_t fallback) {
      if (!previousTotal || currentTotal <= previousTotal || currentIdle < previousIdle) { return fallback; }
      const uint64_t totalDelta = currentTotal - previousTotal;
      const uint64_t idleDelta = currentIdle - previousIdle;
      if (idleDelta > totalDelta) { return fallback; }
      const uint64_t busyDelta = totalDelta - idleDelta;
      return (uint16_t)((long double)busyDelta * 1000.0L / (long double)totalDelta);
    }

    inline uint64_t usedMemoryMiB(uint64_t total, uint64_t free, uint64_t cache) {
      return free >= total || cache >= total - free ? 0 : total - free - cache;
    }

    // /proc/stat and /proc/meminfo describe the whole host even inside a container, so a node whose
    // processes run under a cgroup v2 CPU or memory limit reports its usage against that limit instead.
    // The readers take the /proc and cgroupfs roots as arguments so tests can supply both.

    inline bool readUnsigned(const std::string & text, uint64_t & value) {
      if (text.empty() || text[0] < '0' || text[0] > '9') { return false; }
      char *end = 0;
      errno = 0;
      const unsigned long long parsed = strtoull(text.c_str(), &end, 10);
      if (errno || (*end && *end != '\n' && *end != ' ')) { return false; }
      value = parsed;
      return true;
    }

    inline bool readFirstLine(const std::string & path, std::string & line) {
      std::ifstream input(path.c_str());
      if (!input || !std::getline(input, line)) { return false; }
      return true;
    }

    /// The cgroup v2 path of the reading process ("0::<path>" in /proc/self/cgroup), or "" without one.
    inline std::string cgroupV2Path(std::istream & procSelfCgroup) {
      std::string line;
      while (std::getline(procSelfCgroup, line)) {
        if (line.rfind("0::", 0) == 0) { return line.substr(3); }
      }
      return "";
    }

    /// Directories of the process's cgroup and its ancestors that are visible below cgroupRoot, innermost
    /// first. In a private cgroup namespace the process's own cgroup is the mount root itself.
    inline std::vector<std::string> cgroupLevels(const std::string & procRoot, const std::string & cgroupRoot) {
      std::vector<std::string> levels;
      std::ifstream self((procRoot + "/self/cgroup").c_str());
      if (!self) { return levels; }
      std::string path = cgroupV2Path(self);
      if (path.empty() || path[0] != '/') { return levels; }
      if (path.find("/..") != std::string::npos || !std::ifstream((cgroupRoot + path + "/cgroup.procs").c_str())) {
        path = "/";
      }
      while (true) {
        levels.push_back(path == "/" ? cgroupRoot : cgroupRoot + path);
        if (path == "/") { break; }
        const size_t slash = path.rfind('/');
        path = slash == 0 ? "/" : path.substr(0, slash);
      }
      return levels;
    }

    /// Parses cgroup v2 cpu.max ("<quota> <period>" or "max <period>"); false when no quota applies.
    inline bool parseCpuMax(const std::string & line, uint64_t & quotaUs, uint64_t & periodUs) {
      const size_t space = line.find(' ');
      if (space == std::string::npos) { return false; }
      uint64_t quota = 0, period = 0;
      if (!readUnsigned(line.substr(0, space), quota) || !readUnsigned(line.substr(space + 1), period)) {
        return false;
      }
      if (!quota || !period) { return false; }
      quotaUs = quota;
      periodUs = period;
      return true;
    }

    /// Parses the usage_usec counter of a cgroup v2 cpu.stat.
    inline bool parseCpuStatUsage(std::istream & input, uint64_t & usageUs) {
      std::string line;
      while (std::getline(input, line)) {
        if (line.rfind("usage_usec ", 0) == 0) { return readUnsigned(line.substr(11), usageUs); }
      }
      return false;
    }

    /// Parses a cpuset list such as "0-11,13" into CPU numbers; false on malformed input.
    inline bool parseCpuList(const std::string & text, std::set<uint64_t> & cpus) {
      cpus.clear();
      size_t start = 0;
      while (start < text.size()) {
        size_t end = text.find(',', start);
        if (end == std::string::npos) { end = text.size(); }
        std::string part = text.substr(start, end - start);
        while (!part.empty() && (part[part.size() - 1] == '\n' || part[part.size() - 1] == ' ')) {
          part.erase(part.size() - 1);
        }
        if (!part.empty()) {
          const size_t dash = part.find('-');
          uint64_t first = 0, last = 0;
          if (dash == std::string::npos) {
            if (!readUnsigned(part, first)) { return false; }
            last = first;
          } else if (!readUnsigned(part.substr(0, dash), first) || !readUnsigned(part.substr(dash + 1), last) ||
                     last < first || last - first > 65536) {
            return false;
          }
          for (uint64_t cpu = first; cpu <= last; ++cpu) { cpus.insert(cpu); }
        }
        start = end + 1;
      }
      return !cpus.empty();
    }

    struct CpuTicks {
        uint64_t total = 0;
        uint64_t idle = 0;
    };

    /// Sums user, nice, system and idle ticks of /proc/stat: the aggregate "cpu" line when cpus is empty,
    /// otherwise the per-CPU lines of the listed CPUs. onlineCpus receives the number of per-CPU lines.
    inline bool parseProcStat(std::istream & input, const std::set<uint64_t> & cpus, CpuTicks & ticks, uint64_t & onlineCpus) {
      ticks = CpuTicks();
      onlineCpus = 0;
      bool found = false;
      std::string line;
      while (std::getline(input, line)) {
        if (line.rfind("cpu", 0) != 0) { continue; }
        const size_t space = line.find(' ');
        if (space == std::string::npos) { continue; }
        const std::string name = line.substr(3, space - 3);
        uint64_t user = 0, nice = 0, syst = 0, idle = 0;
        if (sscanf(line.c_str() + space, " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64, &user, &nice, &syst, &idle) != 4) {
          continue;
        }
        if (name.empty()) {
          if (cpus.empty()) {
            ticks.total = user + nice + syst + idle;
            ticks.idle = idle;
            found = true;
          }
          continue;
        }
        uint64_t number = 0;
        if (!readUnsigned(name, number)) { continue; }
        ++onlineCpus;
        if (cpus.count(number)) {
          ticks.total += user + nice + syst + idle;
          ticks.idle += idle;
          found = true;
        }
      }
      return found;
    }

    /// Node CPU use in per-mille of the capacity this node's processes may use: a cgroup v2 CPU quota
    /// (usage against quota), else a cpuset narrower than the host (the busy share of those CPUs), else
    /// the whole host from /proc/stat.
    class NodeCpuSampler {
      public:
        enum Source { HOST, CGROUP_QUOTA, CPUSET };

        NodeCpuSampler(const std::string & procRoot = "/proc", const std::string & cgroupRoot = "/sys/fs/cgroup")
          : procRoot(procRoot), cgroupRoot(cgroupRoot) {}

        uint16_t sample(uint64_t nowUs, uint16_t fallback) {
          const std::vector<std::string> levels = cgroupLevels(procRoot, cgroupRoot);
          // The innermost quota is not always the tightest: a container inside a limited slice is bounded by
          // whichever level allows the fewest CPUs, and that level's usage counts every process it holds.
          long double bestCpus = 0;
          std::string quotaLevel;
          for (size_t i = 0; i < levels.size(); ++i) {
            std::string line;
            uint64_t quota = 0, period = 0;
            if (!readFirstLine(levels[i] + "/cpu.max", line) || !parseCpuMax(line, quota, period)) { continue; }
            const long double cpus = (long double)quota / (long double)period;
            if (quotaLevel.empty() || cpus < bestCpus) {
              bestCpus = cpus;
              quotaLevel = levels[i];
            }
          }
          if (!quotaLevel.empty()) {
            std::ifstream stat((quotaLevel + "/cpu.stat").c_str());
            uint64_t usage = 0;
            if (stat && parseCpuStatUsage(stat, usage)) {
              return quotaSample(quotaLevel, bestCpus, usage, nowUs, fallback);
            }
          }

          std::set<uint64_t> cpuset;
          std::string list;
          if (!levels.empty() && readFirstLine(levels[0] + "/cpuset.cpus.effective", list)) {
            parseCpuList(list, cpuset);
          }
          std::ifstream procStat((procRoot + "/stat").c_str());
          if (!procStat) { return fallback; }
          CpuTicks ticks;
          uint64_t online = 0;
          const std::set<uint64_t> aggregate;
          if (!cpuset.empty()) {
            if (!parseProcStat(procStat, cpuset, ticks, online)) { return fallback; }
            if (cpuset.size() < online) { return ticksSample(CPUSET, ticks, fallback); }
            procStat.clear();
            procStat.seekg(0);
          }
          if (!parseProcStat(procStat, aggregate, ticks, online)) { return fallback; }
          return ticksSample(HOST, ticks, fallback);
        }

        Source source() const { return lastSource; }

      private:
        uint16_t quotaSample(const std::string & level, long double cpus, uint64_t usageUs, uint64_t nowUs, uint16_t fallback) {
          const bool continuous = lastSource == CGROUP_QUOTA && level == lastLevel && previousTimeUs &&
            nowUs > previousTimeUs && usageUs >= previousUsageUs;
          uint16_t result = fallback;
          if (continuous) {
            const long double capacityUs = (long double)(nowUs - previousTimeUs) * cpus;
            const long double share = (long double)(usageUs - previousUsageUs) * 1000.0L / capacityUs;
            result = share >= 1000.0L ? 1000 : (uint16_t)share;
          } else if (lastSource != CGROUP_QUOTA || level != lastLevel) {
            // A changed source has no comparable baseline; a host-wide value must not stand in for it.
            result = 0;
          }
          lastSource = CGROUP_QUOTA;
          lastLevel = level;
          previousUsageUs = usageUs;
          previousTimeUs = nowUs;
          previous = CpuTicks();
          return result;
        }

        uint16_t ticksSample(Source source, const CpuTicks & ticks, uint16_t fallback) {
          uint16_t result = fallback;
          if (source == lastSource) {
            result = cpuUsePermille(previous.total, previous.idle, ticks.total, ticks.idle, fallback);
          } else {
            result = 0;
          }
          lastSource = source;
          lastLevel.clear();
          previous = ticks;
          previousTimeUs = 0;
          return result;
        }

        std::string procRoot;
        std::string cgroupRoot;
        Source lastSource = HOST;
        std::string lastLevel;
        CpuTicks previous;
        uint64_t previousUsageUs = 0;
        uint64_t previousTimeUs = 0;
    };

    struct CgroupMemory {
        uint64_t limitBytes = 0;
        uint64_t currentBytes = 0;
        uint64_t fileBytes = 0;
    };

    /// The tightest cgroup v2 memory.max of this process's cgroup and its visible ancestors, with that
    /// level's memory.current and page cache ("file" in memory.stat); false when no level sets a limit.
    inline bool readCgroupMemory(const std::string & procRoot, const std::string & cgroupRoot, CgroupMemory & memory) {
      const std::vector<std::string> levels = cgroupLevels(procRoot, cgroupRoot);
      bool found = false;
      for (size_t i = 0; i < levels.size(); ++i) {
        std::string line;
        uint64_t limit = 0, current = 0;
        if (!readFirstLine(levels[i] + "/memory.max", line) || !readUnsigned(line, limit) || !limit) { continue; }
        if (found && limit >= memory.limitBytes) { continue; }
        if (!readFirstLine(levels[i] + "/memory.current", line) || !readUnsigned(line, current)) { continue; }
        uint64_t file = 0;
        std::ifstream stat((levels[i] + "/memory.stat").c_str());
        while (stat && std::getline(stat, line)) {
          if (line.rfind("file ", 0) == 0) {
            readUnsigned(line.substr(5), file);
            break;
          }
        }
        memory.limitBytes = limit;
        memory.currentBytes = current;
        memory.fileBytes = file;
        found = true;
      }
      return found;
    }
  } // namespace RuntimeStats
} // namespace Controller
