#include "../src/controller/runtime_stats.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>

namespace {
  int fail(const char *message) {
    fprintf(stderr, "%s\n", message);
    return 1;
  }

  Controller::RuntimeStats::PsiTotals parse(const char *text) {
    std::istringstream input(text);
    return Controller::RuntimeStats::parsePsiTotals(input);
  }

  Controller::RuntimeStats::PsiSample sample(uint64_t timeMs, uint64_t base) {
    Controller::RuntimeStats::PsiSample result;
    result.timeMs = timeMs;
    result.cpu = parse(("some avg10=0.00 avg60=0.00 avg300=0.00 total=" + std::to_string(base + 100) + "\n").c_str());
    result.memory =
      parse(("some avg10=0.00 total=" + std::to_string(base + 200) + "\nfull avg10=0.00 total=" + std::to_string(base + 300) + "\n")
              .c_str());
    result.io =
      parse(("full avg10=0.00 total=" + std::to_string(base + 500) + "\nsome avg10=0.00 total=" + std::to_string(base + 400) + "\n")
              .c_str());
    return result;
  }

  // A fake /proc and cgroupfs: the sampler reads only files below the roots it is given.
  struct Fixture {
      std::string root;
      Fixture() {
        char path[] = "/tmp/mist-runtime-stats.XXXXXX";
        root = mkdtemp(path) ? path : "";
      }
      ~Fixture() {
        if (!root.empty()) { (void)!system(("rm -rf '" + root + "'").c_str()); }
      }
      std::string proc() const { return root + "/proc"; }
      std::string cgroup() const { return root + "/cgroup"; }
      void write(const std::string & relative, const std::string & content) const {
        const std::string path = root + "/" + relative;
        (void)!system(("mkdir -p '" + path.substr(0, path.rfind('/')) + "'").c_str());
        std::ofstream(path.c_str()) << content;
      }
  };

  // Four CPUs: cpu0 and cpu1 idle, cpu2 and cpu3 busy for the ticks given, so the host aggregate is half busy.
  std::string procStat(uint64_t busy, uint64_t idle) {
    const std::string idleCpu = "0 0 0 " + std::to_string(busy + idle);
    const std::string busyCpu = std::to_string(busy) + " 0 0 " + std::to_string(idle);
    return "cpu  " + std::to_string(2 * busy) + " 0 0 " + std::to_string(2 * busy + 4 * idle) + " 0 0 0 0 0 0\n" +
      "cpu0 " + idleCpu + "\ncpu1 " + idleCpu + "\ncpu2 " + busyCpu + "\ncpu3 " + busyCpu + "\nintr 1 2 3\n";
  }

  int cgroupAccounting() {
    using namespace Controller::RuntimeStats;
    std::set<uint64_t> cpus;
    if (!parseCpuList("0-2,5,7-8\n", cpus) || cpus.size() != 6 || !cpus.count(5) || cpus.count(6) ||
        parseCpuList("3-1", cpus) || parseCpuList("x", cpus)) {
      return fail("cpuset lists were not parsed exactly");
    }
    uint64_t quota = 0, period = 0;
    if (parseCpuMax("max 100000", quota, period) || !parseCpuMax("250000 100000", quota, period) || quota != 250000 ||
        period != 100000) {
      return fail("cgroup cpu.max quota was not parsed exactly");
    }

    {
      // An unlimited cgroup on the host: the whole host is this node, as before.
      Fixture f;
      f.write("proc/self/cgroup", "0::/system.slice/mistserver.service\n");
      f.write("cgroup/system.slice/mistserver.service/cgroup.procs", "1\n");
      f.write("cgroup/system.slice/mistserver.service/cpu.max", "max 100000\n");
      f.write("cgroup/system.slice/mistserver.service/cpuset.cpus.effective", "0-3\n");
      NodeCpuSampler sampler(f.proc(), f.cgroup());
      f.write("proc/stat", procStat(1000, 1000));
      sampler.sample(1000000, 0);
      f.write("proc/stat", procStat(2000, 1000));
      const uint16_t host = sampler.sample(2000000, 0);
      if (sampler.source() != NodeCpuSampler::HOST || host != 500) {
        return fail("an unlimited cgroup did not report whole-host CPU use from /proc/stat");
      }
    }

    {
      // A container with a two-CPU quota in a private cgroup namespace, on a host whose other CPUs are
      // saturated: the container used one CPU-second per second, half of its quota.
      Fixture f;
      f.write("proc/self/cgroup", "0::/\n");
      f.write("cgroup/cgroup.procs", "1\n");
      f.write("cgroup/cpu.max", "200000 100000\n");
      f.write("cgroup/cpuset.cpus.effective", "0-3\n");
      NodeCpuSampler sampler(f.proc(), f.cgroup());
      f.write("proc/stat", "cpu  4000 0 0 0\ncpu0 1000 0 0 0\n");
      f.write("cgroup/cpu.stat", "usage_usec 5000000\nuser_usec 4000000\n");
      sampler.sample(10000000, 0);
      f.write("proc/stat", "cpu  8000 0 0 0\ncpu0 2000 0 0 0\n");
      f.write("cgroup/cpu.stat", "usage_usec 6000000\nuser_usec 5000000\n");
      const uint16_t quotaUse = sampler.sample(11000000, 0);
      if (sampler.source() != NodeCpuSampler::CGROUP_QUOTA || quotaUse != 500) {
        return fail("a container under a CPU quota reported host CPU instead of its use of the quota");
      }
      f.write("cgroup/cpu.stat", "usage_usec 9000000\n");
      if (sampler.sample(12000000, 0) != 1000) { return fail("use above the CPU quota was not capped at 1000"); }
    }

    {
      // A container (host cgroup namespace) inside a one-CPU slice that is tighter than its own four-CPU
      // quota: the slice's limit and its usage decide.
      Fixture f;
      f.write("proc/self/cgroup", "0::/lane.slice/docker-1.scope\n");
      f.write("cgroup/lane.slice/docker-1.scope/cgroup.procs", "1\n");
      f.write("cgroup/lane.slice/docker-1.scope/cpu.max", "400000 100000\n");
      f.write("cgroup/lane.slice/docker-1.scope/cpu.stat", "usage_usec 0\n");
      f.write("cgroup/lane.slice/cpu.max", "100000 100000\n");
      f.write("cgroup/lane.slice/cpu.stat", "usage_usec 1000000\n");
      f.write("proc/stat", procStat(1000, 1000));
      NodeCpuSampler sampler(f.proc(), f.cgroup());
      sampler.sample(1000000, 0);
      f.write("cgroup/lane.slice/cpu.stat", "usage_usec 1250000\n");
      if (sampler.sample(2000000, 0) != 250) { return fail("the tightest ancestor CPU quota did not decide CPU use"); }
    }

    {
      // A container pinned to cpu0-cpu1 without a quota while cpu2-cpu3 are busy: its own CPUs are idle.
      Fixture f;
      f.write("proc/self/cgroup", "0::/\n");
      f.write("cgroup/cgroup.procs", "1\n");
      f.write("cgroup/cpu.max", "max 100000\n");
      f.write("cgroup/cpuset.cpus.effective", "0-1\n");
      NodeCpuSampler sampler(f.proc(), f.cgroup());
      f.write("proc/stat", procStat(1000, 1000));
      sampler.sample(1000000, 0);
      f.write("proc/stat", procStat(2000, 1000));
      const uint16_t pinned = sampler.sample(2000000, 0);
      if (sampler.source() != NodeCpuSampler::CPUSET || pinned != 0) {
        return fail("a container pinned to idle CPUs reported the busy host CPUs");
      }
    }

    {
      Fixture f;
      f.write("proc/self/cgroup", "0::/lane.slice/docker-1.scope\n");
      f.write("cgroup/lane.slice/docker-1.scope/cgroup.procs", "1\n");
      f.write("cgroup/lane.slice/docker-1.scope/memory.max", "max\n");
      f.write("cgroup/lane.slice/docker-1.scope/memory.current", "100\n");
      CgroupMemory memory;
      if (readCgroupMemory(f.proc(), f.cgroup(), memory)) {
        return fail("an unlimited cgroup reported a memory limit");
      }
      f.write("cgroup/lane.slice/docker-1.scope/memory.max", "4294967296\n");
      f.write("cgroup/lane.slice/docker-1.scope/memory.stat", "anon 1\nfile 536870912\nkernel 3\n");
      f.write("cgroup/lane.slice/docker-1.scope/memory.current", "1073741824\n");
      if (!readCgroupMemory(f.proc(), f.cgroup(), memory) || memory.limitBytes != 4294967296ULL ||
          memory.currentBytes != 1073741824ULL || memory.fileBytes != 536870912ULL) {
        return fail("a container memory limit, charge and page cache were not read");
      }
      f.write("cgroup/lane.slice/memory.max", "2147483648\n");
      f.write("cgroup/lane.slice/memory.current", "2000000000\n");
      if (!readCgroupMemory(f.proc(), f.cgroup(), memory) || memory.limitBytes != 2147483648ULL ||
          memory.currentBytes != 2000000000ULL || memory.fileBytes != 0) {
        return fail("the tightest ancestor memory limit did not decide node memory");
      }
    }
    return 0;
  }
} // namespace

int main() {
  using namespace Controller::RuntimeStats;

  PsiTotals parsed = parse("some avg10=0.10 avg60=0.20 total=123456\nfull avg10=0.01 total=789\n");
  if (!parsed.hasSome || !parsed.hasFull || parsed.some != 123456 || parsed.full != 789) {
    return fail("Linux PSI totals were not parsed exactly");
  }
  parsed = parse("some avg10=0.10 total=broken\nfull avg10=0.01 total=42garbage\n");
  if (parsed.hasSome || parsed.hasFull) { return fail("malformed PSI totals were accepted"); }

  PsiDeltaTracker tracker;
  PsiRatios ratios;
  if (tracker.update(sample(1000, 0), ratios)) { return fail("the first PSI sample must establish a baseline"); }
  if (!tracker.update(sample(2000, 100000), ratios) || ratios.cpuSome != 6553 || ratios.memorySome != 6553 ||
      ratios.memoryFull != 6553 || ratios.ioSome != 6553 || ratios.ioFull != 6553) {
    return fail("PSI counter deltas were not normalized over the sampling interval");
  }
  PsiSample incomplete = sample(3000, 200000);
  incomplete.memory.hasFull = false;
  if (tracker.update(incomplete, ratios)) { return fail("an incomplete PSI sample was published"); }
  if (tracker.update(sample(4000, 300000), ratios)) {
    return fail("a sample after a read failure must rebuild its baseline instead of publishing a spike");
  }
  if (!tracker.update(sample(5000, 400000), ratios) || ratios.cpuSome != 6553) {
    return fail("PSI publication did not recover after rebuilding its baseline");
  }
  if (tracker.update(sample(6000, 10), ratios)) {
    return fail("rolled-back PSI counters must rebuild their baseline instead of publishing");
  }
  if (pressureRatioQ0_16(2000000, 0, 1000000) != 65535) {
    return fail("PSI ratios above one second per second were not saturated");
  }

  if (cpuUsePermille(1000, 400, 2000, 650, 17) != 750 || cpuUsePermille(0, 0, 100, 10, 17) != 17 ||
      cpuUsePermille(1000, 400, 900, 300, 17) != 17 || cpuUsePermille(1000, 400, 2000, 1500, 17) != 17) {
    return fail("platform CPU tick accounting did not preserve or calculate utilization correctly");
  }
  if (usedMemoryMiB(16000, 2000, 3000) != 11000 || usedMemoryMiB(100, 80, 30) != 0) {
    return fail("platform memory accounting underflowed or returned the wrong used amount");
  }
  return cgroupAccounting();
}
