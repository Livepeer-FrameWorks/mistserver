#pragma once
#include "output_http.h"

#include <mist/ebml_socketglue.h>

namespace Mist{
  class OutEBML : public HTTPOutput{
  public:
    OutEBML(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
    static void init(Util::Config *cfg, JSON::Value & capa);
    void respondHTTP(const HTTP::Parser & req, bool headersOnly);
    void sendNext();
    void sendHeader();
    void initialSeek(bool dryRun = false);
    bool selectDefaultTracks() override;
    bool onFinish();
    bool reachedPlannedStop() override;
    size_t clusterSize(uint64_t start, uint64_t end, size_t sendingTrack = INVALID_TRACK_ID);
    uint64_t firstPacketFrom(uint64_t time);
    void preHTTP();
    virtual void dataCallback(const char *ptr, size_t size);

  protected:
    bool recordingHeaderContainsTrack(size_t track) const override { return declaredTracks.count(track); }
    virtual bool inlineRestartCapable() const { return true; }
    bool isFileTarget(){
      if (config->getString("target").size() && config->getString("target").substr(0, 9) != "mkv-exec:"){return true;}
      return false;
    }
    int64_t subtractTime;

  private:
    // For PUT input
    void bufferParsedPackets();
    EBML::toDTSC parser;
    Util::ResizeablePointer readBuffer;
    size_t readPos;
    bool seenTime;
    int64_t timeOffset;
    size_t getDataCallbackPos() const { return readPos + readBuffer.size(); }

    bool boundedStop(uint64_t & stop);
    uint64_t trackStop(size_t track, uint64_t stop) const;
    struct DecodeTail {
        size_t cursor{0};
        int64_t minimum{0};
        int64_t maximum{0};
    };
    std::map<size_t, DecodeTail> decodeTails;

    std::string doctype;
    void sendElemTrackEntry(size_t idx);
    size_t sizeElemTrackEntry(size_t idx);
    std::string trackCodecID(size_t idx);
    uint64_t trackCodecDelay(size_t idx);
    std::map<size_t, uint64_t> sentCodecDelays; ///< The CodecDelay each sent track entry declared
    uint64_t currentClusterTime;
    uint64_t newClusterTime;
    // VoD-only
    void calcVodSizes();
    uint64_t segmentSize;                    // size of complete segment contents (excl. header)
    size_t tracksSize;                     // size of Tracks (incl. header)
    size_t infoSize;                       // size of Info (incl. header)
    size_t cuesSize;                       // size of Cues (excl. header)
    size_t seekheadSize;                   // size of SeekHead (incl. header)
    size_t seekSize;                       // size of contents of SeekHead (excl. header)
    std::map<size_t, size_t> clusterSizes; // sizes of Clusters (incl. header)
    void byteSeek(size_t startPos);
    bool liveEBMLMode();
    bool sourceWasLive;
    bool boundedCut; ///< An HTTP request for a time range of the stream instead of the whole file
    std::set<size_t> declaredTracks;
    bool liveClusterBoundaryReady(uint64_t clusterEnd, size_t *readyTracks = 0, size_t *totalTracks = 0);
    void waitForLiveClusterBoundary(uint64_t clusterEnd);
    bool bufferedLiveFileClusters();
    void startLiveFileCluster();
    void flushLiveFileCluster();
    bool liveFileClusterOpen;
    std::string liveFileClusterBuffer;
  };
}// namespace Mist

typedef Mist::OutEBML mistOut;
