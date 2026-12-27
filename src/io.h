#pragma once

#include "packet_drop_limiter.h"

#include <mist/comms.h>
#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/shared_memory.h>

#include <map>
#include <set>

namespace Mist{
  ///\brief Class containing all basic input and output functions.
  class InOutBase{
  public:
    InOutBase();
    ~InOutBase();

    /// The tracks of a stream that a reader in a process reads.
    struct ReadTracks {
        std::string stream;
        std::set<size_t> tracks;
        uint64_t readMs = 0; ///< source time this reader has read up to, 0 before its first packet
    };

    bool isBuffered(size_t idx, uint32_t keyNum, DTSC::Meta & aMeta);
    uint32_t bufferedOnPage(size_t idx, uint32_t keyNum, DTSC::Meta & aMeta);

    size_t getMainSelectedTrack();
    void trackSelectionChanged();

    bool bufferStart(size_t idx, uint32_t pageNumber, IPC::sharedPage & page, DTSC::Meta & aMeta);
    void liveFinalize(size_t idx);
    bool isRecentLivePage(size_t idx, uint32_t pageNumber, uint64_t maxAge);
    void bufferRemove(size_t idx, uint32_t pageNumber, uint32_t pageIdx = INVALID_KEY_NUM);
    void bufferLivePacket(const DTSC::Packet &packet);

    bool bufferNext(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData, size_t packDataSize,
                    uint64_t packBytePos, bool isKeyframe, IPC::sharedPage & page, DTSC::Meta & aMeta, uint64_t duration = 0);
    bool bufferNext(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData, size_t packDataSize,
                    uint64_t packBytePos, bool isKeyframe, IPC::sharedPage & page, uint64_t duration = 0);
    void bufferLivePacket(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData,
                          size_t packDataSize, uint64_t packBytePos, bool isKeyframe, uint64_t duration = 0);
    void bufferLivePacket(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData, size_t packDataSize,
                          uint64_t packBytePos, bool isKeyframe, DTSC::Meta & aMeta,
                          uint64_t duration = 0, uint64_t keySize = 0);
    const std::string & getStreamName() const{return streamName;}

  protected:
    void updateTrackFromKeyframe(uint32_t packTrack, const char *packData, size_t packDataSize, DTSC::Meta & aMeta);
    /// Rate-limits the live-packet drop warnings (per track, ~10s) so silent
    /// data loss is visible without flooding the log per packet.
    bool shouldLogPacketDrop(uint32_t packTrack);
    void markFrameRefused(uint8_t reason, uint64_t packTime, uint64_t prevMs);
    void noteLostFrame(uint64_t packTime, uint64_t prevMs);
    IPC::sharedPage lostFrameState; ///< the stream state page noteLostFrame() writes to
    void publishProcessSource(uint64_t readMs, bool waited);
    void measureJitterAgainstSource(uint32_t packTrack, DTSC::Meta & aMeta);
    ReadTracks publishedSource; ///< what this reader in a process last published as its source
    bool followsProcessSource = false; ///< whether this writer in a process has tracks in processWriters
    std::set<std::string> pagesWithoutRoom; ///< data pages whose last load found no shared memory for them
    bool pageLoadHadNoRoom = false; ///< whether the last bufferStart failed for want of shared memory
    /// The streams other than its own that the readers of this process read, for its writer.
    std::map<std::string, DTSC::Meta> sourceMetas;
    uint8_t backLivePage(uint32_t packTrack, IPC::sharedPage & page, uint64_t pageSize, uint64_t begin, uint64_t end, bool isKeyframe);
    PacketDropLogLimiter packetDropLogLimiter;
    bool standAlone;
    /// Least size of a new live data page for video. Space on a page only takes memory once written.
    uint64_t videoPageReserve;
    /// What to report for a live frame that does not fit its data page.
    uint8_t pageFullReason;

    DTSC::Packet thisPacket; // The current packet that is being parsed
    size_t thisIdx; ///< Track index of current packet
    uint64_t thisTime; /// < Timestamp of current packet
    char *thisData; ///< Pointer to codec data of current packet
    size_t thisDataLen; ///< Byte count of codec data of current packet

    std::string streamName;

    DTSC::Meta meta;
    const DTSC::Meta &M;

    std::map<size_t, Comms::Users> userSelect;

    size_t getCurrentLivePage(uint32_t trackIdx){
      if (!curPageNum.count(trackIdx)){
        return INVALID_KEY_NUM;
      }
      return curPageNum[trackIdx];
    };

  private:
    std::map<uint32_t, IPC::sharedPage> livePage;
    std::map<uint32_t, size_t> curPageNum;
    /// For a live track that needed a data page larger than the default size: how far its current
    /// page has memory, and why it got no more.
    struct PageBacking {
        std::string name;
        uint64_t end = 0;
        uint8_t refused = FRAME_REFUSED_NONE;
    };
    std::map<uint32_t, PageBacking> pageBacking;
    size_t mainSelTrackCache;

  };
}// namespace Mist
