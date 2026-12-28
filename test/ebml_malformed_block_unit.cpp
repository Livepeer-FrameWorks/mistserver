// A seek that lands inside media (a cached header that does not describe its file) makes the EBML
// input parse frame bytes as elements. Whatever those bytes declare, no frame, packet or element
// may reach past the bytes that hold it.
#include "../src/input/input_ebml.h"

#include <mist/bitfields.h>
#include <mist/ebml.h>
#include <mist/ebml_socketglue.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace {

  int failures = 0;

  void check(bool ok, const std::string & what) {
    if (!ok) {
      fprintf(stderr, "FAIL: %s\n", what.c_str());
      ++failures;
    }
  }

  /// A SimpleBlock element whose payload is `payload`, in a heap buffer of exactly its size.
  struct HeapElement {
      std::vector<char> bytes;
      explicit HeapElement(const std::string & payload) {
        std::string elem;
        EBML::appendElemHead(elem, EBML::EID_SIMPLEBLOCK, payload.size());
        elem += payload;
        bytes.assign(elem.begin(), elem.end());
      }
      const char *data() const { return bytes.data(); }
  };

  /// Bytes whose end is the end of readable memory: reading one byte further ends the test.
  class GuardedBytes {
    public:
      explicit GuardedBytes(const std::string & bytes) {
        const size_t page = sysconf(_SC_PAGESIZE);
        const size_t room = (bytes.size() + page - 1) / page * page;
        size = room + page;
        map = (char *)mmap(0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (map == MAP_FAILED || mprotect(map + room, page, PROT_NONE)) {
          perror("guarded bytes");
          exit(1);
        }
        ptr = map + room - bytes.size();
        memcpy(ptr, bytes.data(), bytes.size());
      }
      ~GuardedBytes() { munmap(map, size); }
      const char *data() const { return ptr; }

    private:
      GuardedBytes(const GuardedBytes &);
      char *map;
      char *ptr;
      size_t size;
  };

  std::string element(uint32_t id, const std::string & payload) {
    std::string elem;
    EBML::appendElemHead(elem, id, payload.size());
    return elem + payload;
  }

  /// An element whose one byte size field says that its size is unknown.
  std::string endless(uint32_t id, const std::string & payload) {
    std::string elem = element(id, "");
    elem.back() = (char)0xFF;
    return elem + payload;
  }

  std::string number(uint32_t id, uint8_t value) {
    return element(id, std::string(1, (char)value));
  }

  std::string real(uint32_t id, double value) {
    char bytes[8];
    Bit::htobd(bytes, value);
    return element(id, std::string(bytes, 8));
  }

  std::string blockPayload(uint8_t flags, const std::string & rest) {
    std::string p;
    p += (char)0x81; // track 1
    p += (char)0x00; // timecode
    p += (char)0x00;
    p += (char)flags;
    p += rest;
    return p;
  }

  /// Every frame the block hands out lies inside its payload.
  void framesInside(const std::string & name, const std::string & payload) {
    HeapElement elem(payload);
    EBML::Block B(elem.data());
    const char *begin = B.getPayload();
    const char *end = begin + B.getPayloadLen();
    for (uint64_t no = 0; no < B.getFrameCount(); ++no) {
      const uint32_t size = B.getFrameSize(no);
      if (!size) { continue; }
      const char *data = B.getFrameData(no);
      check(data && data >= begin && data <= end && size <= (uint64_t)(end - data),
            name + ": frame " + std::to_string(no) + " of " + std::to_string(size) + " bytes lies outside the " +
              std::to_string(payload.size()) + " byte payload");
    }
  }

  /// The frames of a well-formed block keep their sizes and data.
  void framesAre(const std::string & name, const std::string & payload, const std::vector<std::string> & frames) {
    HeapElement elem(payload);
    EBML::Block B(elem.data());
    check(B.getFrameCount() == frames.size(), name + ": frame count " + std::to_string(B.getFrameCount()));
    for (size_t no = 0; no < frames.size() && no < B.getFrameCount(); ++no) {
      const uint32_t size = B.getFrameSize(no);
      const char *data = B.getFrameData(no);
      check(size == frames[no].size() && data && std::string(data, size) == frames[no],
            name + ": frame " + std::to_string(no) + " has " + std::to_string(size) + " bytes, expected " +
              std::to_string(frames[no].size()));
    }
  }

  std::vector<std::string> malformedBlocks() {
    std::vector<std::string> blocks;
    // EBML lacing whose first lace declares 256 MiB of an 8 byte payload.
    blocks.push_back(blockPayload(0x86, std::string("\x01\x1F\xFF\xFF\xFF", 5) + "abcdefgh"));
    // EBML lacing whose second lace turns negative.
    blocks.push_back(blockPayload(0x86, std::string("\x02\x84\x80", 3) + "abcdefgh"));
    // Xiph lacing whose laces add up past the payload.
    blocks.push_back(blockPayload(0x82, std::string("\x01\xFF\xFF\x10", 4) + "abcdefgh"));
    // Xiph lacing whose lace bytes run off the payload.
    blocks.push_back(blockPayload(0x82, std::string("\x01\xFF\xFF", 3)));
    // Laced block without its frame count byte.
    blocks.push_back(blockPayload(0x86, ""));
    // A payload shorter than the block header.
    blocks.push_back(std::string("\x81\x00", 2));
    blocks.push_back(std::string());
    return blocks;
  }

  void blockCases() {
    const std::vector<std::string> blocks = malformedBlocks();
    for (size_t i = 0; i < blocks.size(); ++i) { framesInside("malformed block " + std::to_string(i), blocks[i]); }

    framesAre("unlaced", blockPayload(0x80, "abcdef"), {"abcdef"});
    framesAre("fixed lacing", blockPayload(0x84, std::string("\x02", 1) + "aabbcc"), {"aa", "bb", "cc"});
    framesAre("EBML lacing", blockPayload(0x86, std::string("\x02\x82\xC0", 3) + "aabbbccc"), {"aa", "bbb", "ccc"});
    framesAre("Xiph lacing", blockPayload(0x82, std::string("\x02\x02\x03", 3) + "aabbbcccc"), {"aa", "bbb", "cccc"});
    const std::string big(300, 'x');
    framesAre("Xiph lacing of a frame over 255 bytes", blockPayload(0x82, std::string("\x01\xFF\x2D", 3) + big + "yy"), {big, "yy"});
    std::vector<std::string> most;
    std::string mostData;
    for (int i = 0; i < 256; ++i) {
      most.push_back(std::string(1, (char)i));
      mostData += (char)i;
    }
    framesAre("fixed lacing of 256 frames", blockPayload(0x84, std::string("\xFF", 1) + mostData), most);
  }

  /// The parser turns a malformed block into packets without copying bytes beyond the element.
  void parserCases() {
    const std::vector<std::string> blocks = malformedBlocks();
    for (size_t i = 0; i < blocks.size(); ++i) {
      DTSC::Meta meta;
      meta.reInit("", true);
      const size_t track = meta.addTrack();
      meta.setID(track, 1);
      meta.setType(track, "video");
      meta.setCodec(track, "VP8");
      meta.inputLocalVars["timescale"] = 1000000;
      EBML::toDTSC parser;
      HeapElement elem(blocks[i]);
      parser.parseElement(EBML::Element(elem.data()), 0, meta);
      for (const auto & it : parser.packBuf) {
        const EBML::trackPredictor & TP = it.second;
        for (uint64_t n = TP.rem; n < TP.ctr; ++n) {
          check(TP.pkts[n % PKT_COUNT].dsize <= blocks[i].size(),
                "malformed block " + std::to_string(i) + " became a packet of " +
                  std::to_string(TP.pkts[n % PKT_COUNT].dsize) + " bytes");
        }
      }
    }
  }

  /// Feeds elements to a parser, each one at the end of readable memory.
  struct ParserRun {
      DTSC::Meta meta;
      EBML::toDTSC parser;
      explicit ParserRun(const std::string & streamName = "") { meta.reInit(streamName, true); }
      void feed(const std::string & elem) {
        GuardedBytes bytes(elem);
        parser.parseElement(EBML::Element(bytes.data()), 0, meta);
      }
      /// The packets still held for a track.
      std::vector<const EBML::packetData *> held(uint64_t track) {
        std::vector<const EBML::packetData *> ret;
        const EBML::trackPredictor & TP = parser.packBuf[track];
        for (uint64_t n = TP.rem; n < TP.ctr; ++n) { ret.push_back(&TP.pkts[n % PKT_COUNT]); }
        return ret;
      }
  };

  std::string audioTrack(uint8_t number_, const std::string & codec, const std::string & audio) {
    return element(EBML::EID_TRACKENTRY,
                   number(EBML::EID_TRACKNUMBER, number_) + element(EBML::EID_CODECID, codec) + element(EBML::EID_AUDIO, audio));
  }

  /// An element of unknown size inside a track or block group has no end to read up to.
  void unknownSizeCases() {
    const std::string track = number(EBML::EID_TRACKNUMBER, 1);
    ParserRun run;
    run.feed(element(EBML::EID_TIMECODESCALE, std::string("\x0F\x42\x40", 3)));
    run.feed(element(EBML::EID_TRACKENTRY, track + endless(EBML::EID_CODECID, "V_VP8")));
    run.feed(element(EBML::EID_TRACKENTRY, track + endless(EBML::EID_VIDEO, number(EBML::EID_PIXELWIDTH, 64))));
    run.feed(element(EBML::EID_TRACKENTRY, track + element(EBML::EID_CODECID, "A_OPUS") + endless(EBML::EID_CODECPRIVATE, "OpusHead")));
    run.feed(element(EBML::EID_TRACKENTRY, track + element(EBML::EID_CODECID, "V_VP8") + endless(EBML::EID_LANGUAGE, "und")));
    run.feed(endless(EBML::EID_TRACKENTRY, ""));
    run.feed(endless(EBML::EID_BLOCKGROUP, ""));
    run.feed(endless(EBML::EID_SIMPLEBLOCK, ""));
    for (uint8_t flags : {0x80, 0x82, 0x84, 0x86}) {
      run.feed(endless(EBML::EID_SIMPLEBLOCK, blockPayload(flags, "")));
      run.feed(element(EBML::EID_BLOCKGROUP, endless(EBML::EID_BLOCK, blockPayload(flags, ""))));
    }
    run.feed(element(EBML::EID_BLOCKGROUP, endless(EBML::EID_VIDEO, number(EBML::EID_PIXELWIDTH, 64))));
    check(run.held(1).empty(), "a block of unknown size became a packet");

    // What follows the header of such an element is still found.
    const std::string open = element(EBML::EID_BLOCKGROUP, endless(EBML::EID_VIDEO, number(EBML::EID_PIXELWIDTH, 64)));
    GuardedBytes bytes(open);
    const EBML::Element width = EBML::Element(bytes.data()).findChild(EBML::EID_PIXELWIDTH);
    check(width && width.getValUInt() == 64, "the element after a header of unknown size was not found");
  }

  /// Children nested deeper than any Matroska file nests them do not use up the stack.
  void nestedCase() {
    std::string nested;
    // Built from the inside out, in reverse, so that every level is an append.
    for (size_t level = 0; level < 400000; ++level) {
      std::string head;
      EBML::appendElemHead(head, EBML::EID_VIDEO, nested.size());
      nested.append(head.rbegin(), head.rend());
    }
    ParserRun run;
    run.feed(element(EBML::EID_TRACKENTRY, std::string(nested.rbegin(), nested.rend())));
    check(run.meta.getValidTracks().empty(), "a track of nested elements was accepted");
  }

  /// Track properties no codec has must not stop the input when a laced block is timed by them.
  void trackPropertyCases() {
    const std::string lacedBlock = element(EBML::EID_SIMPLEBLOCK, blockPayload(0x84, std::string("\x02", 1) + "aabbcc"));
    for (const char *codec : {"A_AAC", "A_MPEG/L3", "A_DTS"}) {
      for (double rate : {0.0, -1.0, 1e300}) {
        ParserRun run;
        run.feed(element(EBML::EID_TIMECODESCALE, std::string("\x0F\x42\x40", 3)));
        run.feed(audioTrack(1, codec, real(EBML::EID_SAMPLINGFREQUENCY, rate)));
        run.feed(lacedBlock);
        const std::vector<const EBML::packetData *> packets = run.held(1);
        check(packets.size() == 3 && packets[2]->time < 1000,
              std::string(codec) + " at " + std::to_string(rate) + " Hz: laced frames got no usable time");
      }
    }
  }

  /// A block before the start of the timeline starts at 0, and a time beyond any clock stays ordered.
  void timeCases() {
    ParserRun run;
    run.feed(element(EBML::EID_TIMECODESCALE, std::string("\x0F\x42\x40", 3)));
    run.feed(audioTrack(1, "A_OPUS", ""));
    run.feed(element(EBML::EID_SIMPLEBLOCK, std::string("\x81\xFF\xD8\x80", 4) + "before"));
    run.feed(element(EBML::EID_TIMECODE, std::string(8, (char)0xFF)));
    run.feed(element(EBML::EID_SIMPLEBLOCK, std::string("\x81\x00\x28\x80", 4) + "beyond"));
    const std::vector<const EBML::packetData *> packets = run.held(1);
    check(packets.size() == 2 && packets[0]->time == 0, "a block 40 ms before the timeline does not start at 0");
    check(packets.size() == 2 && packets[1]->time > 0 && packets[1]->time <= (uint64_t)INT64_MAX,
          "a cluster time beyond the clock wrapped around");
  }

  /// Blocks of a track that no header describes have nowhere to go.
  void unknownTrackCase() {
    ParserRun run;
    run.feed(element(EBML::EID_TIMECODESCALE, std::string("\x0F\x42\x40", 3)));
    run.feed(audioTrack(2, "A_OPUS", ""));
    run.feed(element(EBML::EID_SIMPLEBLOCK, blockPayload(0x80, "abcdef")));
    check(!run.parser.packBuf.count(1), "a block of a track that does not exist was buffered");
  }

  /// Swapping the bytes of little-endian samples leaves an incomplete last sample alone.
  void incompleteSampleCase() {
    for (uint8_t bits : {16, 24, 32}) {
      // Only a stream has tracks that belong to a process, which are the ones converted.
      ParserRun run("ebmlsamples" + std::to_string(getpid()));
      run.feed(element(EBML::EID_TIMECODESCALE, std::string("\x0F\x42\x40", 3)));
      run.feed(audioTrack(1, "A_PCM/INT/LIT", number(EBML::EID_BITDEPTH, bits) + number(EBML::EID_CHANNELS, 1)));
      run.parser.postHeader(run.meta);
      const std::string sample = std::string("abcd", bits / 8);
      run.feed(element(EBML::EID_SIMPLEBLOCK, blockPayload(0x80, sample + "z")));
      run.parser.finish();
      size_t idx = 0;
      uint64_t time = 0;
      DTSC::Packet packet;
      check(run.parser.fillPacket(run.meta, idx, time, packet), "no packet of little-endian samples");
      char *data = 0;
      size_t len = 0;
      packet.getString("data", data, len);
      check(len == sample.size() + 1 && data[len - 1] == 'z',
            std::to_string(bits) + " bit samples: the incomplete last sample was swapped with bytes after the packet");
      check(len > sample.size() && std::string(data, sample.size()) == std::string(sample.rbegin(), sample.rend()),
            std::to_string(bits) + " bit little-endian samples were not turned into big-endian ones");
    }
  }

  class InputEBMLReadProbe : public Mist::InputEBML {
    public:
      explicit InputEBMLReadProbe(Util::Config *config) : Mist::InputEBML(config) {}

      bool open(const char *path) {
        standAlone = true;
        return inFile.open(path);
      }

      /// Reads elements until the input stops; false when one it returned is not fully buffered.
      bool everyElementBuffered(size_t & count) {
        count = 0;
        while (readElement() && count < 16) {
          ++count;
          const EBML::Element E(readBuffer + readBufferOffset);
          const uint64_t have = readBuffer.size() - readBufferOffset;
          if (E.getOuterLen() > have) {
            fprintf(stderr, "element %zu declares %" PRIu64 " bytes, %" PRIu64 " buffered\n", count, E.getOuterLen(), have);
            return false;
          }
        }
        return true;
      }

      /// Goes back to a byte position that is still buffered, as a seek does.
      void rewindTo(uint64_t pos) {
        readBufferOffset = pos - readPos;
        firstRead = true;
      }

      /// Whether readElement() returns an element there, and how many of its bytes are buffered.
      bool read(uint64_t & declared, uint64_t & have) {
        if (!readElement()) { return false; }
        declared = EBML::Element(readBuffer + readBufferOffset).getOuterLen();
        have = readBuffer.size() - readBufferOffset;
        return true;
      }

      /// Reads the element there the way a page load does.
      bool loadHere() {
        getNext(INVALID_TRACK_ID);
        return thisPacket;
      }
  };

  class InputEBMLMismatchProbe : public Mist::InputEBML {
    public:
      explicit InputEBMLMismatchProbe(Util::Config *config) : Mist::InputEBML(config) {}

      bool needsLock() { return true; }

      /// Indexes `headerSource`, then reads `media` by that index: a cached header written for other bytes.
      bool load(const char *headerSource, const char *media) {
        standAlone = true;
        if (!inFile.open(headerSource) || !readHeader()) { return false; }
        inFile.close();
        readBuffer.truncate(0);
        readBufferOffset = 0;
        readPos = 0;
        firstRead = true;
        parser.flush();
        return inFile.open(media);
      }

      /// Loads every key of every track the way a page load does; returns the packets read.
      size_t loadEveryKey() {
        size_t packets = 0;
        std::set<size_t> tracks = M.getValidTracks();
        for (size_t track : tracks) {
          DTSC::Keys keys(M.keys(track));
          for (size_t key = keys.getFirstValid(); key < keys.getEndValid(); ++key) {
            config->is_active = true;
            const uint64_t stop = key + 1 < keys.getEndValid() ? keys.getTime(key + 1) : UINT64_MAX;
            seek(keys.getTime(key), track);
            for (size_t n = 0; n < 1000 && config->is_active; ++n) {
              getNext(track);
              if (!thisPacket || thisTime >= stop) { break; }
              ++packets;
            }
          }
        }
        return packets;
      }
  };

  /// A cached header that does not describe the media only ever costs packets.
  void mismatchCase(const char *headerSource, const char *media) {
    Util::Config config("ebml-mismatched-header-probe");
    config.is_active = true;
    InputEBMLMismatchProbe input(&config);
    if (!input.load(headerSource, media)) {
      check(false, std::string("could not index ") + headerSource + " and open " + media);
      return;
    }
    fprintf(stderr, "%s read by the header of %s: %zu packets\n", media, headerSource, input.loadEveryKey());
  }

  /// An element whose size field declares more than 4 GiB is not returned as read.
  void oversizedElementCase() {
    char path[] = "/tmp/mist-ebml-oversized-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) {
      check(false, "could not create the oversized element fixture");
      return;
    }
    std::string file;
    EBML::appendElemHead(file, 0xEC, 2); // Void
    file += "vv";
    // SimpleBlock with an 8 byte size field of 4 GiB + 16 bytes.
    file += (char)0xA3;
    file += std::string("\x01\x00\x00\x01\x00\x00\x00\x10", 8);
    file += blockPayload(0x80, std::string(36, 'z'));
    if (write(fd, file.data(), file.size()) != (ssize_t)file.size()) { check(false, "could not write the fixture"); }
    close(fd);
    Util::Config config("ebml-oversized-element-probe");
    config.is_active = true;
    InputEBMLReadProbe input(&config);
    size_t count = 0;
    if (!input.open(path)) {
      check(false, "could not open the oversized element fixture");
    } else {
      check(input.everyElementBuffered(count), "an element of 4 GiB + 16 bytes was returned with 40 bytes buffered");
    }
    unlink(path);
  }

  /// Block groups and tracks are parsed with their children, so one is not returned with only its
  /// header buffered, also when a seek lands on it while its header is buffered already.
  void bufferedHeaderCase() {
    for (uint32_t id : {EBML::EID_BLOCKGROUP, EBML::EID_TRACKENTRY}) {
      char path[] = "/tmp/mist-ebml-buffered-header-XXXXXX";
      const int fd = mkstemp(path);
      if (fd < 0) {
        check(false, "could not create the buffered header fixture");
        return;
      }
      const std::string before = element(0xEC, "vv"); // Void
      std::string file = before;
      file += (char)(id == EBML::EID_BLOCKGROUP ? 0xA0 : 0xAE);
      file += std::string("\x01\x00\x7C\xDA\x32\x8E\x65\x25", 8); // 137 TB
      file += element(EBML::EID_VIDEO, std::string("\xB0\x90", 2)); // A child that reaches past its parent
      if (write(fd, file.data(), file.size()) != (ssize_t)file.size()) { check(false, "could not write the fixture"); }
      close(fd);
      Util::Config config("ebml-buffered-header-probe");
      config.is_active = true;
      InputEBMLReadProbe input(&config);
      if (!input.open(path)) {
        check(false, "could not open the buffered header fixture");
      } else {
        uint64_t declared = 0, have = 0;
        check(input.read(declared, have) && !input.read(declared, have), "an element larger than its file was returned");
        input.rewindTo(0);
        check(input.read(declared, have) && declared == before.size(), "the element before it was not returned");
        check(!input.read(declared, have), "an element larger than its file was returned after the one before it");
        input.rewindTo(before.size());
        const bool returned = input.read(declared, have);
        check(!returned || have >= declared,
              "a seek to a buffered header returned an element of " + std::to_string(declared) + " bytes with " +
                std::to_string(have) + " bytes buffered");
        // Parsed only when it is safe to: the failed check above is the report.
        if (!returned) {
          input.rewindTo(before.size());
          check(!input.loadHere(), "a packet was read from an element larger than its file");
        }
      }
      unlink(path);
    }
  }

  /// A seek to a cluster reads the blocks in it, also when the last element before the seek was read
  /// with its children.
  void clusterAfterGroupCase() {
    char path[] = "/tmp/mist-ebml-cluster-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) {
      check(false, "could not create the cluster fixture");
      return;
    }
    const std::string timecode = number(EBML::EID_TIMECODE, 0);
    const std::string cluster =
      element(EBML::EID_CLUSTER, timecode + element(EBML::EID_SIMPLEBLOCK, blockPayload(0x80, "abcdef")));
    const std::string file = cluster + element(EBML::EID_BLOCKGROUP, element(EBML::EID_BLOCK, blockPayload(0, "ghijkl")));
    if (write(fd, file.data(), file.size()) != (ssize_t)file.size()) { check(false, "could not write the fixture"); }
    close(fd);
    Util::Config config("ebml-cluster-probe");
    config.is_active = true;
    InputEBMLReadProbe input(&config);
    uint64_t declared = 0, have = 0;
    if (!input.open(path)) {
      check(false, "could not open the cluster fixture");
    } else {
      // The cluster header, its timecode, its block and the block group after it.
      for (int i = 0; i < 4; ++i) { check(input.read(declared, have), "an element of the fixture was not returned"); }
      input.rewindTo(0);
      check(input.read(declared, have) && declared == cluster.size(), "a seek did not return the cluster it went to");
      check(input.read(declared, have) && declared == timecode.size(), "a seek to a cluster skipped the elements in it");
    }
    unlink(path);
  }

  void run(const std::string & name) {
    if (name == "blocks") { blockCases(); }
    if (name == "oversized") { oversizedElementCase(); }
    if (name == "parser") { parserCases(); }
    if (name == "buffered-header") { bufferedHeaderCase(); }
    if (name == "cluster-after-group") { clusterAfterGroupCase(); }
    if (name == "unknown-size") { unknownSizeCases(); }
    if (name == "nested") { nestedCase(); }
    if (name == "track-properties") { trackPropertyCases(); }
    if (name == "times") { timeCases(); }
    if (name == "unknown-track") { unknownTrackCase(); }
    if (name == "incomplete-sample") { incompleteSampleCase(); }
  }

} // namespace

int main(int argc, char **argv) {
  if (argc == 3) {
    mismatchCase(argv[1], argv[2]);
    return failures ? 1 : 0;
  }
  if (argc == 2) {
    run(argv[1]);
    return failures ? 1 : 0;
  }
  for (const char *name : {"blocks", "oversized", "parser", "buffered-header", "cluster-after-group", "unknown-size",
                           "nested", "track-properties", "times", "unknown-track", "incomplete-sample"}) {
    run(name);
  }
  if (failures) { return 1; }
  fprintf(stderr, "EBML malformed blocks: OK\n");
  return 0;
}
