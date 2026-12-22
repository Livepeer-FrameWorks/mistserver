/// Reads DTSC data whose sizes do not match the data that is there, and headers whose tracks do not
/// fit in memory. Each case runs in its own process, with the data right before an inaccessible
/// page, so that reading past its end stops the case with or without a sanitizer.
#include <mist/bitfields.h>
#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/h264.h>
#include <mist/h265.h>
#include <mist/util.h>

#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
  using std::string;

  /// A copy of data that ends where readable memory ends.
  class Edge {
    public:
      explicit Edge(const string & data) : size(data.size()) {
        const size_t page = sysconf(_SC_PAGESIZE);
        room = (size + page - 1) / page * page;
        map = (char *)mmap(0, room + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        mprotect(map + room, page, PROT_NONE);
        memcpy(ptr(), data.data(), size);
      }
      char *ptr() const { return map + room - size; }
      DTSC::Scan scan() const { return DTSC::Scan(ptr(), size); }
      const size_t size;

    private:
      size_t room;
      char *map;
  };

  string b16(uint16_t v) {
    char r[2];
    Bit::htobs(r, v);
    return string(r, 2);
  }
  string b32(uint32_t v) {
    char r[4];
    Bit::htobl(r, v);
    return string(r, 4);
  }
  string num(uint64_t v) {
    char r[9] = {DTSC_INT};
    Bit::htobll(r + 1, v);
    return string(r, 9);
  }
  string str(const string & v) {
    return string(1, (char)DTSC_STR) + b32(v.size()) + v;
  }
  string name(const string & n) {
    return b16(n.size()) + n;
  }
  const string END("\000\000\356", 3);
  string obj(const string & members) {
    return string(1, (char)DTSC_OBJ) + members + END;
  }
  string videoTrack(const string & codec, uint64_t width, uint64_t height, const string & more = "") {
    return obj(name("type") + str("video") + name("codec") + str(codec) + name("trackid") + num(1) + name("width") +
               num(width) + name("height") + num(height) + more);
  }
  string header(const string & track) {
    return obj(name("version") + num(DTSH_VERSION) + name("tracks") + obj(name("track1") + track));
  }

  bool check(bool ok, const char *what) {
    if (!ok) { std::cerr << "  " << what << std::endl; }
    return ok;
  }

  bool frameSizes() {
    const size_t max = UINT32_MAX;
    bool ok = true;
    ok &= check(Util::pixfmtToSize("UYVY", 1920, 1080) == 4147200, "1080p UYVY");
    ok &= check(Util::pixfmtToSize("YUYV", 7680, 4320) == 66355200, "8K YUYV");
    ok &= check(Util::pixfmtToSize("UYVY", 15360, 8640) == 265420800, "16K UYVY");
    ok &= check(Util::pixfmtToSize("V210", 1920, 1080) == 5529600, "1080p V210");
    ok &= check(Util::pixfmtToSize("V210", 1280, 720) == 2488320, "720p V210, padded rows");
    ok &= check(Util::pixfmtToSize("V210", 7680, 4320) == 88473600, "8K V210");
    ok &= check(!Util::pixfmtToSize("NV12", 1920, 1080), "NV12 has no static size here");
    ok &= check(!Util::pixfmtToSize("UYVY", 3811004679u, 752949357u), "a product that wraps 64 bits");
    ok &= check(!Util::pixfmtToSize("UYVY", 65536, 32768), "a frame of 4 GiB");
    ok &= check(!Util::pixfmtToSize("V210", max, max) && !Util::pixfmtToSize("UYVY", (size_t)-1, 2), "extreme dimensions");
    return ok;
  }

  /// Packets on a track as an input would store them.
  void storePackets(DTSC::Meta & M, size_t track, size_t count, size_t size) {
    const std::vector<char> data(size, 1);
    for (size_t i = 0; i < count; ++i) {
      if (M.hasEmbeddedFrames(track)) {
        M.storeFrame(track, i * 20, data.data(), data.size());
      } else {
        M.update(i * 20, 0, track, data.size(), 0, !(i % 10));
      }
    }
  }

  bool storesHeaderTrack(const string & track, size_t count, size_t size) {
    const Edge head(header(track));
    DTSC::Meta M("", head.scan());
    for (const size_t T : M.getValidTracks()) { storePackets(M, T, count, size); }
    // The same header as an input that pulls it uses it
    DTSC::Meta dst;
    dst.reInit("", true);
    dst.merge(M, true, false);
    for (const size_t T : dst.getValidTracks()) { storePackets(dst, T, count, size); }
    return check(dst.getValidTracks().size() == 1, "the track was not added");
  }

  bool wrappingDimensions() {
    return storesHeaderTrack(videoTrack("UYVY", 3811004679u, 752949357u), 3, 1 << 20);
  }
  bool noPixels() {
    return storesHeaderTrack(videoTrack("YUYV", 0, 0), 5000, 1000);
  }
  bool rawWithoutStaticSize() {
    return storesHeaderTrack(videoTrack("NV12", 640, 480), 5000, 460800);
  }
  bool emptyTables() {
    const string tables =
      name("fragments") + str("") + name("keys") + str("") + name("parts") + str("") + name("keysizes") + str("");
    return storesHeaderTrack(videoTrack("H264", 640, 480, tables), 5000, 1000);
  }

  bool rawTrackStaysRaw() {
    const Edge head(header(videoTrack("UYVY", 64, 32)));
    DTSC::Meta M("", head.scan());
    const std::set<size_t> tracks = M.getValidTracks();
    if (!check(tracks.size() == 1 && M.hasEmbeddedFrames(*tracks.begin()), "not a raw track")) { return false; }
    storePackets(M, *tracks.begin(), RAW_FRAME_COUNT * 2, 4096);
    char *data = 0;
    size_t len = 0;
    return check(M.getEmbeddedData(*tracks.begin(), string::npos, data, len) && len == 4096 && data[4095] == 1, "frame lost");
  }

  /// All frames of an 8K track together are larger than 4 GiB, which only the page size may be.
  bool raw8K() {
    const size_t size = Util::pixfmtToSize("UYVY", 7680, 4320);
    const string stream = "bounds8k" + std::to_string(getpid());
    DTSC::Meta writer(stream, true);
    const size_t T = writer.addTrack(0, 0, 0, 0, true, size);
    if (!check(T != INVALID_TRACK_ID && writer.hasEmbeddedFrames(T), "no 8K raw track")) { return false; }
    std::vector<char> frame(size, 1);
    writer.storeFrame(T, 0, frame.data(), size);
    writer.storeFrame(T, 20, frame.data(), size);
    DTSC::Meta reader(stream, false);
    char *data = 0;
    size_t len = 0;
    return check(reader.getEmbeddedData(T, 1, data, len) && len == size && !memcmp(data, frame.data(), size), "8K frame differs");
  }

  bool resizedRawTrack() {
    DTSC::Meta M;
    M.reInit("", true);
    const size_t T = M.addTrack(0, 0, 0, 0, true, 100000);
    storePackets(M, T, 3, 100000);
    M.resizeTrack(T, 0, 0, 0, 0, "test", 1000);
    storePackets(M, T, 0, 0);
    const std::vector<char> data(1000, 7);
    for (size_t i = 0; i < RAW_FRAME_COUNT * 2; ++i) { M.storeFrame(T, 100 + i, data.data(), data.size()); }
    char *ptr = 0;
    size_t len = 0;
    return check(M.getEmbeddedData(T, string::npos, ptr, len) && len == 1000 && ptr[0] == 7, "frame lost");
  }

  bool cutOffString() {
    const Edge data(string(1, (char)DTSC_OBJ) + name("a") + string(1, (char)DTSC_STR) + b32(1 << 20) + "xyz" + END);
    char *ptr = 0;
    size_t len = 1;
    data.scan().getMember("a").getString(ptr, len);
    bool ok = check(!len && !ptr, "a string longer than its data was returned");
    ok &= check(data.scan().getMember("a").asString().empty(), "asString");
    ok &= check(!data.scan().getMember("a").asInt(), "asInt");
    ok &= check(!data.scan().getMember("b"), "found a member after it");
    data.scan().asJSON();
    data.scan().toPrettyString();
    return ok;
  }

  /// Every way to cut a valid header short, through every accessor.
  bool cutOffAnywhere() {
    const string full =
      obj(name("cmd") + str("play") + name("n") + num(5) + name("list") + string(1, (char)DTSC_ARR) + str("12") +
          num(3) + string(1, (char)DTSC_NULL) + END + name("tracks") + obj(name("t") + obj(name("w") + num(1))));
    for (size_t len = 0; len <= full.size(); ++len) {
      const Edge data(full.substr(0, len));
      const DTSC::Scan S = data.scan();
      const DTSC::Scan list = S.getMember("list");
      S.getMember("cmd").asString();
      S.getMember("n").asInt();
      S.getMember("missing");
      S.getMember("tracks").getMember("t").getMember("w").asDouble();
      list.asBool();
      for (size_t i = 0; i < 5; ++i) {
        list.getIndice(i).asInt();
        S.getIndice(i).asBool();
        S.getIndiceName(i);
      }
      S.getSize();
      S.forEachMember([](const DTSC::Scan & m, const string &) { m.asString(); });
      S.forEachMember([](const DTSC::Scan & m) { m.asInt(); });
      S.asJSON();
      S.toPrettyString();
      DTSC::Scan(S).nullMember("missing");
      for (const char *magic : {"DTSC", "DTPD", "DTP2", "DTCM"}) {
        const Edge raw(magic + b32(len) + full.substr(0, len));
        const DTSC::Packet pkt(raw.ptr(), raw.size, true);
        pkt.getTrackId();
        pkt.getTime();
        pkt.getFlag("keyframe");
        pkt.toJSON();
        pkt.toSummary();
      }
    }
    const Edge whole(full);
    return check(whole.scan().getMember("list").getIndice(0).asInt() == 12 && whole.scan().getMember("n").asInt() == 5 &&
                   whole.scan().getMember("tracks").getMember("t").getMember("w").asInt() == 1 &&
                   whole.scan().getMember("list").getSize() == 3 && whole.scan().asJSON()["tracks"]["t"]["w"].asInt() == 1,
                 "the whole header reads differently");
  }

  bool deepNesting() {
    const Edge arrays(string(4 << 20, (char)DTSC_ARR));
    string members;
    for (size_t i = 0; i < 1 << 20; ++i) { members += string(1, (char)DTSC_OBJ) + name("a"); }
    const Edge objects(members);
    for (const Edge *data : {&arrays, &objects}) {
      data->scan().getSize();
      data->scan().getMember("b");
      data->scan().asJSON();
      data->scan().toPrettyString();
    }
    return true;
  }

  /// An element that does not fit must end the array, not be read again without end.
  bool cutOffElement() {
    alarm(5); // It took memory without end as well
    const Edge data(string(1, (char)DTSC_ARR) + num(1) + string("\001\000\000", 3));
    return check(data.scan().asJSON().size() <= 2, "more elements than there are");
  }

  bool shortKeySizes() {
    const string tables = name("fragments") + str(string(DTSH_FRAGMENT_SIZE, 1)) + name("keys") +
      str(string(DTSH_KEY_SIZE * 5000, 0)) + name("parts") + str(string(DTSH_PART_SIZE, 0)) + name("keysizes") + str("1234");
    // Last in the data, so that nothing readable follows the key sizes
    const Edge head(string(1, (char)DTSC_OBJ) + name("tracks") + string(1, (char)DTSC_OBJ) + name("t") +
                    videoTrack("H264", 640, 480, tables));
    DTSC::Meta M("", head.scan());
    return check(M.getValidTracks().size() == 1 && M.keys(*M.getValidTracks().begin()).getPresent() == 5000, "keys not read");
  }

  bool tooManyTracks() {
    const Edge head(obj(name("tracks") + string(1, (char)DTSC_ARR) + string(3000000, (char)DTSC_NULL) + END));
    DTSC::Meta M("", head.scan());
    return check(M.getValidTracks().empty(), "tracks were added");
  }

  /// Counts in a parameter set that has no data left for them must not be looped over.
  bool cutOffHevcInit() {
    alarm(5);
    const string vps("\x40\x01\x0c", 3), pps("\x44\x01\xc1", 3);
    const string sps = string("\x42\x01\x01\x01\x60", 5) + string(9, 0) + "\x5d";
    h265::initData made;
    made.addUnit(vps);
    made.addUnit(sps);
    made.addUnit(pps);
    const string init = made.generateHVCC();
    const h265::initData read(init);
    if (!check(read.getVPS().count(vps) && read.getSPS().count(sps) && read.getPPS().count(pps), "init reads differently")) {
      return false;
    }
    for (size_t len = 0; len <= init.size(); ++len) { h265::initData(init.substr(0, len)).getMeta(); }
    const Edge head(obj(name("tracks") + obj(name("t") + videoTrack("HEVC", 0, 0, name("init") + str(init)))));
    DTSC::Meta M("", head.scan());
    // Units that claim more than there is
    const string claims = string(22, 0) + "\xff" + string("\x21\xff\xff\xff\xff", 5);
    h265::initData(claims).getMeta();
    const Edge units(b32(3) + sps.substr(0, 3) + b32(0x7fffffff) + "\x42");
    return check(h265::analysePackets(units.ptr(), units.size).size() == 1, "a unit that does not fit was used") &&
      check(M.getValidTracks().size() == 1, "track not added");
  }

  struct Case {
      const char *name;
      std::function<bool()> run;
  };
} // namespace

int main(int argc, char **argv) {
  const std::vector<Case> cases = {{"frame sizes", frameSizes},
                                   {"raw track with dimensions that wrap", wrappingDimensions},
                                   {"raw track without pixels", noPixels},
                                   {"raw format without a static size", rawWithoutStaticSize},
                                   {"header with empty tables", emptyTables},
                                   {"raw track from a header", rawTrackStaysRaw},
                                   {"8K raw track", raw8K},
                                   {"raw track with a new frame size", resizedRawTrack},
                                   {"string longer than its data", cutOffString},
                                   {"data cut off anywhere", cutOffAnywhere},
                                   {"nesting without end", deepNesting},
                                   {"array element that is cut off", cutOffElement},
                                   {"fewer key sizes than keys", shortKeySizes},
                                   {"HEVC init data that is cut off", cutOffHevcInit},
                                   {"more tracks than a list holds", tooManyTracks}};
  int failures = 0;
  for (const Case & c : cases) {
    // Without the limit this case takes all memory, so it can be left out.
    if (argc > 1 && c.name == string(argv[1])) { continue; }
    const pid_t child = fork();
    if (!child) {
      alarm(60); // Some cases never ended before their sizes were checked
      _exit(c.run() ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    const bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
    std::cerr << (ok ? "ok   " : "FAIL ") << c.name;
    if (WIFSIGNALED(status)) { std::cerr << " (signal " << WTERMSIG(status) << ")"; }
    if (WIFEXITED(status) && WEXITSTATUS(status)) { std::cerr << " (exit " << WEXITSTATUS(status) << ")"; }
    std::cerr << std::endl;
    failures += !ok;
  }
  return failures ? 1 : 0;
}
