#include "output.h"
#include "output_http.h"
#include <mist/defines.h>
#include <mist/mp4_generic.h>
#include <mist/ts_packet.h>

#ifndef TS_BASECLASS
#define TS_BASECLASS Output
#endif

namespace Mist{

  class TSOutput : public TS_BASECLASS{
  public:
    TSOutput(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
    virtual ~TSOutput(){};
    virtual void sendNext();
    virtual void sendTS(const char *tsData, size_t len = 188){};
    void fillPacket(const char *data, size_t dataLen, bool & firstPack, bool video, bool keyframe, size_t pkgPid, uint16_t & contPkg);
    virtual void sendHeader(){
      sentHeader = true;
      packCounter = 0;
    }
    size_t pidMapper(const DTSC::Meta & M, size_t idx);

  protected:
    /// Byte-stream outputs set this: the TS packets of one media packet then reach sendTS in a
    /// single call instead of one call (and at least one write) per 188-byte packet.
    bool batchTS;
    Util::ResizeablePointer tsBatch;
    void queueTS(const char *tsData, size_t len = 188);
    void flushTS();
    std::map<size_t, size_t> pidMap;
    virtual bool inlineRestartCapable() const{return true;}
    bool addsLiveTracksMidStream() const override { return true; }
    std::map<size_t, bool> first;
    std::map<size_t, uint64_t> aacPhases; ///< Sample offset of each AAC track's frame grid
    std::map<size_t, uint16_t> contCounters;
    uint16_t contPAT;
    uint16_t contPMT;
    uint16_t contSDT;
    size_t packCounter; ///\todo update constructors?
    TS::Packet packData;
    uint64_t sendRepeatingHeaders; ///< Amount of ms between PAT/PMT. Zero means do not repeat.
    uint64_t lastHeaderTime;       ///< Timestamp last PAT/PMT were sent.
    uint64_t ts_from;              ///< Starting time to subtract from timestamps
  };
}// namespace Mist
