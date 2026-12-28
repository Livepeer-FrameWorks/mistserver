#pragma once
#include "bitfields.h"
#include "dtsc.h"
#include "ebml.h"
#include "orientation.h"
#include "socket.h"

// Holds a full reorder window of slow video plus the audio interleaved with it.
#define PKT_COUNT 256

namespace EBML{
  void sendUniInt(Socket::Connection &C, const uint64_t val);
  void sendElemHead(Socket::Connection &C, uint32_t ID, const uint64_t size);
  void sendElemUInt(Socket::Connection &C, uint32_t ID, const uint64_t val);
  void sendElemID(Socket::Connection &C, uint32_t ID, const uint64_t val);
  void sendElemDbl(Socket::Connection &C, uint32_t ID, const double val);
  void sendElemStr(Socket::Connection &C, uint32_t ID, const std::string &val);
  void sendElemEBML(Socket::Connection & C, const std::string & doctype, bool orientation = false);
  void sendElemInfo(Socket::Connection &C, const std::string &appName, double duration, int64_t date = 0);
  uint32_t sizeElemEBML(const std::string &doctype);
  uint32_t sizeElemInfo(const std::string &appName, double duration, int64_t date = 0);

  void sendElemSeek(Socket::Connection &C, uint32_t ID, uint64_t bytePos);
  uint32_t sizeElemSeek(uint32_t ID, uint64_t bytePos);
  void sendElemCuePoint(Socket::Connection &C, uint64_t time, uint64_t track, uint64_t clusterPos, uint64_t relaPos);
  uint32_t sizeElemCuePoint(uint64_t time, uint64_t track, uint64_t clusterPos, uint64_t relaPos);

  uint8_t sizeUInt(const uint64_t val);
  uint32_t sizeElemHead(uint32_t ID, const uint64_t size);
  uint32_t sizeElemUInt(uint32_t ID, const uint64_t val);
  uint32_t sizeElemID(uint32_t ID, const uint64_t val);
  uint32_t sizeElemDbl(uint32_t ID, const double val);
  uint32_t sizeElemStr(uint32_t ID, const std::string &val);

  void sendSimpleBlock(Socket::Connection & C, const char *dataPointer, const size_t dataLen, size_t trackId,
                       uint64_t time, bool keyFrame, uint64_t clusterTime);
  void appendElemHead(std::string & buffer, uint32_t ID, const uint64_t size);
  void appendElemUInt(std::string & buffer, uint32_t ID, const uint64_t val);
  void appendSimpleBlock(std::string & buffer, const char *dataPointer, const size_t dataLen, size_t trackId,
                         uint64_t time, bool keyFrame, uint64_t clusterTime);
  uint32_t sizeSimpleBlock(uint64_t trackId, uint32_t dataSize);

  void appendSubtitleBlock(std::string & buffer, const char *data, size_t bytes, size_t track, uint64_t time,
                           uint64_t duration, uint64_t clusterTime);
  uint32_t sizeSubtitleBlock(uint64_t track, uint32_t bytes);
  uint32_t sizeVideoProjection(uint16_t rotation, bool mirror = false);
  void sendVideoProjection(Socket::Connection & connection, uint16_t rotation, bool mirror = false);
  Mist::Orientation videoOrientation(const Element & entry);
  bool parseTrackEntry(const Element & E, DTSC::Meta & meta);

  class packetData {
    public:
      uint64_t time;
      int64_t offset;
      uint64_t track, dsize, bpos;
      uint64_t duration{0};
      bool key;
      Util::ResizeablePointer ptr;
      packetData() : time(0), offset(0), track(0), dsize(0), bpos(0), key(false) {}
      void set(uint64_t packTime, int64_t packOffset, uint64_t packTrack, uint64_t packDataSize, uint64_t packBytePos,
               bool isKeyframe, void *dataPtr = 0) {
        duration = 0;
        time = packTime;
        offset = packOffset;
        track = packTrack;
        dsize = packDataSize;
        bpos = packBytePos;
        key = isKeyframe;
        if (dataPtr) { ptr.assign(dataPtr, packDataSize); }
      }
      packetData(uint64_t packTime, int64_t packOffset, uint64_t packTrack, uint64_t packDataSize, uint64_t packBytePos,
                 bool isKeyframe, void *dataPtr = 0) {
        set(packTime, packOffset, packTrack, packDataSize, packBytePos, isKeyframe, dataPtr);
      }
  };

  class trackPredictor {
    public:
      packetData pkts[PKT_COUNT]; /// Buffer for packet data
      uint64_t times[PKT_COUNT]; /// Sorted timestamps of buffered packets
      size_t maxDelay{0}; /// Maximum amount of bframes we expect
      /// maxDelay is the worst case the codec allows, not a depth the stream declared. It then
      /// only sizes the startup window; the startup lag follows the reordering seen in it.
      bool inferredDelay{false};
      size_t seenDelay{0}; /// Deepest reordering seen before the decode clock started
      uint64_t ctr{0}; /// ingested frame count
      uint64_t rem{0}; /// removed frame count
      uint64_t finished{INVALID_TRACK_ID};
      bool initialized{false};
      uint64_t decodeDelay{0};
      uint64_t decodeOrigin{0};
      uint64_t lastDecode{0};
      bool haveDecode{false};
      // Lag checkpoints use the sorted presentation clock and survive seeks.
      std::map<uint64_t, uint64_t> decodeDelays;
      /// Added to every timestamp: the shared timeline lead minus this track's codec delay, so the decode
      /// clock can start one reorder span before the first presentation.
      uint64_t lead{0};
      bool hasPackets();
      uint64_t startupLag() const;
      void finish();
      void flush();
      packetData & getPacketData(bool mustCalcOffsets);

      void add(uint64_t packTime, uint64_t packTrack, uint64_t packDataSize, uint64_t packBytePos, bool isKeyframe,
               bool isVideo, void *dataPtr = 0);
      void remove();
  };

  class toDTSC {
    public:
      void enableData(bool enable);
      void parseElement(const Element & E, const uint64_t bpos, DTSC::Meta & meta);
      void parseBlock(const Block & B, const DTSC::Meta & M, uint64_t duration = 0, int groupKeyframe = -1);
      void finish();
      void flush();
      void postHeader(DTSC::Meta & meta);
      bool hasPackets();
      bool fillPacket(const DTSC::Meta & M, size_t & thisIdx, uint64_t & thisTime, DTSC::Packet & thisPacket);
      void fillPacketData(DTSC::Meta & meta);

      uint64_t lastClusterBPos{0};
      uint64_t lastClusterTime{0};
      uint64_t bufferedPacks{0};
      std::map<uint64_t, EBML::trackPredictor> packBuf;
      std::set<uint64_t> swapEndianness; ///< Matroska track numbers of the little-endian PCM tracks
      /// Timeline shift shared by all tracks; see trackPredictor::lead.
      uint64_t lead{0};
      bool leadKnown{false};
      /// Matroska CodecDelay per track number, in ms; presentation is the block time minus it.
      std::map<uint64_t, uint64_t> codecDelays;
      uint64_t codecDelay(uint64_t track) const;

    private:
      bool decideLead();
      std::set<uint64_t> reorderedTracks; ///< H264/HEVC track numbers whose first window sets the lead
      bool withData{true};
      bool finishing{false};
      double timeScale{0};
      int64_t dateVal{0};
  };

}// namespace EBML
