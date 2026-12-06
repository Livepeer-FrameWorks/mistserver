#include "ac3.h"
#include "adts.h"
#include "h265.h"
#include "ts_packet.h"

#include <deque>
#include <map>
#include <set>

#define TS_PTS_ROLLOVER 95443718

namespace TS{
  enum codecType {
    H264 = 0x1B,
    AAC = 0x0F,
    AC3 = 0x81,
    EAC3 = 0x87,
    SCTE35 = 0x86,
    MP3 = 0x03,
    H265 = 0x24,
    ID3 = 0x15,
    MPEG2 = 0x02,
    MPEG4 = 0x10,
    MP2 = 0x03,
    META = 0x06,
  };

  enum rawDataType { NONE = 0x060000, OPUS, JSON, AV1, PCM, PRIVATE };

  class ADTSRemainder{
  private:
    char *data;
    uint64_t max;
    uint64_t now;
    uint64_t len;
    uint64_t bpos;

  public:
    void setRemainder(const aac::adts &p, const void *source, uint32_t avail, uint64_t bPos);

    ADTSRemainder();
    ~ADTSRemainder();
    uint64_t getLength();
    uint64_t getBpos();
    uint64_t getTodo();
    char *getData();

    void append(const char *p, uint32_t pLen);
    bool isComplete();
    void clear();
  };

  class Assembler;

  class Stream{
  friend class Assembler;
  public:
    Stream();
    ~Stream();
    void add(char *newPack, uint64_t bytePos = 0);
    void add(Packet &newPack, uint64_t bytePos = 0);
    void parse(Packet &newPack, uint64_t bytePos);
    void parse(char *newPack, uint64_t bytePos);
    void parse(size_t tid);
    void parseNal(size_t tid, const char *pesPayload, const char *packetPtr, bool &isKeyFrame);
    bool hasPacketOnEachTrack() const;
    bool hasPacket(size_t tid) const;
    bool hasPacket() const;
    void getPacket(size_t tid, DTSC::Packet &pack, size_t mappedAs = INVALID_TRACK_ID);
    uint32_t getEarliestPID();
    void getEarliestPacket(DTSC::Packet &pack);
    void initializeMetadata(DTSC::Meta & meta, size_t tid = INVALID_TRACK_ID, size_t mappingId = INVALID_TRACK_ID,
                            size_t sourceTrack = INVALID_TRACK_ID);
    void partialClear();
    void clear();
    void finish();
    void delay(bool doDelay) { delayTracks = doDelay; }
    void eraseTrack(size_t tid);
    bool isDataTrack(size_t tid) const;
    void setM2TS(bool value) { m2ts = value; }
    void parseBitstream(size_t tid, const char *pesPayload, uint64_t realPayloadSize,
                        uint64_t timeStamp, int64_t timeOffset, uint64_t bPos, bool alignment);
    std::set<size_t> getActiveTracks(bool mediaOnly = false);
    uint64_t getLastMs(size_t tid) const;
    uint64_t newestAddedMs(size_t tid) const;

    void setRawDataParser(rawDataType parser);
    /// Names the process output this stream carries (a rendition), so its tracks are registered
    /// and resumed by output key: the video track under this name, any other track under
    /// "<name>.<type>".
    void setOutputName(const std::string & name) { outputName = name; }
    const std::string & getOutputName() const { return outputName; }

  private:
    bool delayTracks;
    std::string outputName;

    uint64_t lastPAT;
    rawDataType rParser;
    ProgramAssociationTable associationTable;
    std::map<size_t, ADTSRemainder> remainders;

    std::set<unsigned int> pmtTracks;

    std::map<size_t, uint64_t> lastPMT;
    std::map<size_t, ProgramMappingTable> mappingTable;

    std::map<size_t, std::deque<Packet> > pesStreams;
    std::deque<Packet> *psCache; /// Used only for internal speed optimizes.
    uint32_t psCacheTid;         /// Used only for internal speed optimizes.
    std::map<size_t, std::deque<uint64_t> > pesPositions;
    std::map<size_t, std::deque<DTSC::Packet> > outPackets;
    std::map<size_t, DTSC::Packet> buildPacket;
    std::map<size_t, uint32_t> pidToCodec;
    std::map<size_t, aac::adts> adtsInfo;
    std::map<size_t, std::string> spsInfo;
    std::map<size_t, std::string> ppsInfo;
    std::map<size_t, h265::initData> hevcInfo;
    std::map<size_t, std::string> metaInit;
    std::map<size_t, std::string> descriptors;
    std::map<size_t, uint32_t> seenUnitStart;
    std::map<size_t, std::string> mpeg2SeqHdr;
    std::map<size_t, std::string> mpeg2SeqExt;
    std::map<size_t, std::string> mp2Hdr;

    std::map<size_t, size_t> rolloverCount;
    std::map<size_t, uint64_t> lastms;
    std::map<size_t, size_t> addedRolloverCount; ///< rolloverCount, for the PES headers add() saw
    std::map<size_t, uint64_t> addedMs; ///< per track, the time of the newest PES header add() saw

    bool m2ts = false;
    std::map<size_t, ::AC3::Header> ac3Headers;
    void parsePES(size_t tid, uint32_t codec, bool finished = false);
    void noteAddedTime(size_t tid, const Packet & pack);
  };

  class Assembler{
  public:
    Assembler();
    // A zero-length call flushes complete packets buffered at end of input.
    bool assemble(Stream & TSStrm, const char * ptr, size_t len, bool parse = false, uint64_t bytePos = 0);
    void clear();
    void setLive(bool live = true);
    size_t packetSize() const { return packetStride ? packetStride : 188; }
    uint64_t packetBoundary(uint64_t position) const {
      if (!packetStride || position < packetOrigin) { return position; }
      return packetOrigin + (position - packetOrigin) / packetStride * packetStride;
    }

  private:
    bool isLive;
    size_t packetStride;
    size_t prefixBytes;
    uint64_t bufferPos;
    uint64_t packetOrigin;
    std::string leftData;
    TS::Packet tsBuf;
  };

}// namespace TS
