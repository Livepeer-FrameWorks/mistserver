// A seek that lands inside media (a cached header that does not describe its file) makes the EBML
// input parse frame bytes as elements. Whatever those bytes declare, no frame, packet or element
// may reach past the bytes that hold it.
#include "../src/input/input_ebml.h"

#include <mist/ebml.h>
#include <mist/ebml_socketglue.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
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

} // namespace

int main(int argc, char **argv) {
  if (argc == 3) {
    mismatchCase(argv[1], argv[2]);
    return failures ? 1 : 0;
  }
  blockCases();
  oversizedElementCase();
  parserCases();
  if (failures) { return 1; }
  fprintf(stderr, "EBML malformed blocks: OK\n");
  return 0;
}
