#include "input.h"

#include <mist/dtsc.h>
#include <mist/ogg.h>
#include <mist/vorbis.h>

#include <deque>
#include <map>
#include <string>
#include <vector>

namespace Mist {

  /// One Ogg page: its header fields and its lacing-joined segments. A segment is complete unless
  /// its last lacing value is 255, in which case its packet continues on a later page.
  struct OggPage {
      uint64_t offset;
      uint8_t type;
      uint64_t granule;
      uint32_t serial;
      std::vector<std::string> segments;
      std::vector<bool> complete;
  };

  /// A complete packet of one logical bitstream.
  struct OggPacket {
      std::string data;
      uint64_t bpos; ///< (offset of the page the packet starts on) * 256 + packets started on it before
      uint64_t time;
      uint64_t units; ///< duration in granule units
      bool keyframe;
      bool emit;
  };

  /// One logical bitstream, which is one track, and where its reading stands.
  struct OggStream {
      OggStream();
      size_t idx;
      uint32_t serial;
      OGG::oggCodec codec;
      size_t headersLeft;
      std::vector<std::string> headers;
      // Granule units: samples (Vorbis, Opus) or frames (Theora), at unitsNum / unitsDen per second.
      uint64_t unitsNum;
      uint64_t unitsDen;
      uint32_t kfgShift;
      bool theoraOneBased;
      char channels;
      uint32_t blockSize[2];
      std::deque<vorbis::mode> modes;
      // Reading
      uint64_t nextPage;
      std::string partial;
      uint64_t partialBpos;
      bool havePartial;
      bool dropContinuation;
      uint64_t skipStarts;
      std::deque<OggPacket> untimed;
      std::deque<OggPacket> ready;
      uint64_t lastTime;
      bool ended;
  };

  class InputOGG : public Input {
    public:
      InputOGG(Util::Config *cfg);

    protected:
      bool checkArguments();
      bool preRun();
      bool needHeader();
      bool readHeader();
      void getNext(size_t idx = INVALID_TRACK_ID);
      void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID);

    private:
      FILE *inFile;
      uint64_t fileSize;
      std::map<uint32_t, OggStream> streams;
      bool readPage(uint64_t offset, OggPage & page, uint64_t & next);
      bool parseHeaders(bool createTracks);
      void addHeader(OggStream & stream, const std::string & packet, bool createTracks);
      void resetReading(OggStream & stream, uint64_t pageOffset);
      bool fill(OggStream & stream);
      void timePackets(OggStream & stream, uint64_t granule);
      uint64_t packetUnits(const OggStream & stream, const std::string & data) const;
      OggStream *streamForTrack(size_t idx);
  };
} // namespace Mist

typedef Mist::InputOGG mistIn;
