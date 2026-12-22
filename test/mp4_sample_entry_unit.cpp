/// Counts the boxes in a sample entry whose last box has a size that cannot be right.
#include <mist/mp4_generic.h>

#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {
  std::string b32(uint32_t v) {
    return std::string({(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v});
  }

  std::string box(const std::string & type, const std::string & payload) {
    return b32(payload.size() + 8) + type + payload;
  }

  /// Runs in its own process, because a count that does not end cannot be stopped otherwise.
  template<class Entry> bool counts(const char *name, const std::string & data, size_t expected) {
    const pid_t child = fork();
    if (!child) {
      alarm(5);
      std::string copy = data + std::string(16, 0);
      MP4::Box whole(&copy[0], false);
      const size_t count = ((Entry &)whole).getBoxEntryCount();
      if (count != expected) { std::cerr << name << ": counted " << count << ", expected " << expected << std::endl; }
      _exit(count != expected);
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (WIFSIGNALED(status)) { std::cerr << name << ": stopped by signal " << WTERMSIG(status) << std::endl; }
    return WIFEXITED(status) && !WEXITSTATUS(status);
  }

  template<class Entry> bool all(const std::string & type, size_t headerSize) {
    const std::string header(headerSize, 0);
    const std::string good = box("free", std::string(12, 0));
    const std::string end(16, 0);
    bool ok = true;
    ok &= counts<Entry>("two boxes", box(type, header + good + good), 2);
    ok &= counts<Entry>("a box without a size", box(type, header + good + b32(0) + "free" + end), 1);
    ok &= counts<Entry>("a box smaller than its header", box(type, header + good + b32(4) + "free" + end), 1);
    ok &= counts<Entry>("a box larger than its entry", box(type, header + good + b32(4000) + "free" + end), 1);
    // A 64-bit size that brings the offset back to the start of this box
    ok &= counts<Entry>("a size that wraps",
                        box(type, header + good + b32(1) + "free" + b32(0xffffffff) + b32(0xffffffec) + end), 1);
    return ok;
  }
} // namespace

int main() {
  const bool video = all<MP4::VisualSampleEntry>("avc1", 78);
  const bool audio = all<MP4::AudioSampleEntry>("mp4a", 28);
  return video && audio ? 0 : 1;
}
