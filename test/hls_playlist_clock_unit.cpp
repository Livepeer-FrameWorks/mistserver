// A live HLS media playlist reads the system boot time it dates its segments from once, not once
// per segment: a long DVR window would otherwise open the global configuration page for every
// line. Runs with global_config_open_preload, which counts those opens and serves a private page.
#include <mist/defines.h>
#include <mist/hls_support.h>
#include <mist/timing.h>
#include <mist/util.h>

#include <dlfcn.h>
#include <iostream>
#include <sys/mman.h>
#include <unistd.h>

int main() {
  typedef void (*Serve)(int);
  typedef size_t (*Opens)();
  Serve serve = (Serve)dlsym(RTLD_DEFAULT, "globalConfigPreloadServe");
  Opens opens = (Opens)dlsym(RTLD_DEFAULT, "globalConfigPreloadOpens");
  if (!serve || !opens) {
    std::cerr << "FAIL run this test with global_config_open_preload in LD_PRELOAD" << std::endl;
    return 1;
  }

  const uint64_t systemBoot = 1700000000000ull;
  const int fd = memfd_create("globalconfig", 0);
  if (fd == -1 || ftruncate(fd, 4096)) {
    std::cerr << "FAIL could not create the private configuration page" << std::endl;
    return 1;
  }
  char *page = (char *)mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  Util::RelAccX config(page, false);
  config.addField("systemBoot", RAX_64UINT);
  config.setRCount(1);
  config.setEndPos(1);
  config.setReady();
  config.setInt("systemBoot", systemBoot);
  serve(fd);

  DTSC::Meta meta;
  meta.reInit("", true);
  meta.setLive(true);
  meta.setMinimumFragmentDuration(1000);
  const size_t track = meta.addTrack(8, 8, 128, 2, true);
  meta.setType(track, "video");
  meta.setCodec(track, "H264");
  const uint64_t segments = 600;
  for (uint64_t time = 0; time <= segments * 1000; time += 40) {
    meta.update(time, 0, track, 20, 0, time % 1000 == 0, 40);
  }
  std::map<size_t, Comms::Users> selection;
  selection[track];

  HLS::Generator generator;
  generator.setParam("llhls", "0");
  const size_t before = opens();
  const HLS::Playlist playlist = generator.mediaPlaylist(meta, selection, track, track);
  const size_t pageOpens = opens() - before;

  bool ok = true;
  size_t dated = 0;
  for (size_t pos = playlist.data.find("#EXT-X-PROGRAM-DATE-TIME:"); pos != std::string::npos;
       pos = playlist.data.find("#EXT-X-PROGRAM-DATE-TIME:", pos + 1)) {
    ++dated;
  }
  if (dated < segments - 10) {
    std::cerr << "FAIL the playlist dates " << dated << " segments, expected about " << segments << std::endl;
    ok = false;
  }
  // The first listed segment is dated from the boot time on the page: its start plus that time.
  const size_t chunk = playlist.data.find("chunk_");
  const uint64_t firstStart = chunk == std::string::npos ? 0 : strtoull(playlist.data.c_str() + chunk + 6, 0, 10);
  const std::string firstDate =
    "#EXT-X-PROGRAM-DATE-TIME:" + Util::getUTCStringMillis(firstStart + systemBoot + meta.getBootMsOffset());
  if (chunk == std::string::npos || playlist.data.rfind(firstDate, chunk) == std::string::npos) {
    std::cerr << "FAIL the first segment is not dated " << firstDate << " in:\n"
              << playlist.data.substr(0, 400) << std::endl;
    ok = false;
  }
  if (pageOpens > 1) {
    std::cerr << "FAIL a playlist of " << dated << " dated segments opened the global configuration page " << pageOpens
              << " times" << std::endl;
    ok = false;
  }
  if (ok) { std::cout << "PASS " << dated << " dated segments, " << pageOpens << " page open" << std::endl; }
  munmap(page, 4096);
  close(fd);
  return ok ? 0 : 1;
}
