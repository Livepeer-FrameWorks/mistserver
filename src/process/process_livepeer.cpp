#include "process_livepeer.h"

#include "../input/input.h"
#include "livepeer_diagnostics.h"
#include "livepeer_order.h"
#include "livepeer_request.h"
#include "process.hpp"
#include "process_outputs.h"
#include "source_mask.h"

#include <mist/downloader.h>
#include <mist/encode.h>
#include <mist/proc_stats.h>
#include <mist/procs.h>
#include <mist/shared_memory.h>
#include <mist/timing.h>
#include <mist/triggers.h>
#include <mist/util.h>

#ifdef SSL
#include <psa/crypto.h>
#endif

#include <algorithm>
#include <atomic>
#include <mutex>
#include <ostream>
#include <set>
#include <sys/stat.h> //for stat
#include <sys/types.h> //for stat
#include <thread>
#include <unistd.h> //for stat

std::mutex segMutex;
std::mutex broadcasterMutex;
std::string cookie;
// Per broadcaster, the segment that started this process's session there (see
// Mist::livepeerSegmentStartsSession); guarded by broadcasterMutex.
std::map<std::string, uint64_t> sessionStarts;

//Stat related stuff
JSON::Value pStat;
JSON::Value & pData = pStat["proc_status_update"]["status"];
std::mutex statsMutex;
std::atomic<uint64_t> statSwitches{0};
// Failure counters: written from uploadThread(s), read from main's periodic
// publisher for control decisions -> must be atomic.
std::atomic<uint64_t> statFailN200{0};
std::atomic<uint64_t> statFailTimeout{0};
std::atomic<uint64_t> statFailParse{0};
std::atomic<uint64_t> statFailOther{0};
std::atomic<uint64_t> statSinkMs{0};
std::atomic<uint64_t> statSourceMs{0};

// Pressure-publisher inputs. Updated from uploadThread(s); consumed by the
// periodic ProcState writer in main(). Atomics to avoid the statsMutex hot path.
std::atomic<uint64_t> statTotalExternalUs{0}; // sum of POST-to-response time (us)
std::atomic<uint64_t> statTotalLocalWorkUs{0}; // sum of local muxing/parse/insert time (us)
std::atomic<uint64_t> statTotalSourceWaitUs{0}; // sum of time uploadThreads waited for input
std::atomic<uint64_t> statTotalSinkWaitUs{0}; // sum of time uploadThreads waited their insert turn
std::atomic<uint32_t> statActiveUploads{0}; // # uploadThreads currently mid-POST
std::atomic<uint32_t> statLastSegSpeedQ16_16{0}; // last observed segDuration/turnaround (Q16.16)
// Slots currently occupied (filled by source, not yet released by upload).
// Read by the periodic publisher into ProcState.queueDepth without a lock;
// the previous approach of summing presegs[i].fullyWritten/fullyRead was a
// data race against the source and upload threads.
std::atomic<uint32_t> statQueueDepth{0};

std::string api_url;

Util::Config co;
Util::Config conf;

IPC::sharedPage procStatePage;
ProcExitState procExit;

Mist::LivepeerInsertOrder insertOrder(PRESEG_COUNT);
std::atomic<bool> isStuck{false};
std::atomic<size_t> sourceIndex{INVALID_TRACK_ID};
std::atomic<bool> livepeerSourceEOF{false};
std::atomic<bool> livepeerStopRequested{false};
// Segments whose budget was spent without a result since the last delivered
// segment, across all upload threads.
std::atomic<uint32_t> consecutiveBudgetMisses{0};
std::string livepeerThreadStreamName;
// The session warm-up (see startSessionWarmup): started at most once, joined at shutdown. The
// thread is held by pointer so that a process ending through exit() never destroys it joinable.
std::atomic<bool> sessionWarmupStarted{false};
std::thread *sessionWarmupThread = 0;

/// Stops both threads of this process. The reason is logged here because the other thread only
/// sees that the process went inactive.
inline void requestLivepeerStop(const char *why) {
  WARN_MSG("Stopping Livepeer process: %s", why);
  livepeerStopRequested.store(true, std::memory_order_release);
  Util::Config::requestStop();
}

static uint32_t evenScaledDimension(uint32_t numerator, uint32_t requested, uint32_t denominator) {
  if (!denominator || !requested) { return 0; }
  uint64_t scaled = ((uint64_t)numerator * requested + (denominator / 2)) / denominator;
  if (scaled & 1) { ++scaled; }
  return (uint32_t)scaled;
}

/// Posts the stream's first keyframe (MPEG-TS, the start of segment 0) to the gateway's session
/// warm-up endpoint from a thread of its own, so the gateway has the orchestrator set the stream's
/// session up while segment 0 is still being read, instead of within segment 0's budget. Runs at
/// most once per process; a failed or unsupported warm-up changes nothing and is only logged.
void startSessionWarmup(const std::string & keyframeTS, uint64_t width, uint64_t height, uint64_t fpks) {
  if (sessionWarmupStarted.exchange(true)) { return; }
  if (!Mist::livepeerSessionWarmupWanted(Mist::opt, Util::streamName)) { return; }
  std::string addr;
  {
    std::lock_guard<std::mutex> guard(broadcasterMutex);
    addr = Mist::currBroadAddr;
  }
  if (addr.empty()) { return; }
  const HTTP::URL target(addr + "/live/" + Mist::lpID + "/session");
  const std::string configuration =
    Mist::buildLivepeerTranscodeConfiguration(Mist::opt, Mist::livepeerSessionWarmupDeadlineMs(Mist::opt)).toString();
  const std::string resolution = JSON::Value(width).asString() + "x" + JSON::Value(height).asString();
  const std::string duration = JSON::Value(Mist::livepeerSessionWarmupFrameMs(fpks)).asString();
  const std::string frameRate = Mist::livepeerSessionWarmupFrameRate(fpks);
  sessionWarmupThread = new std::thread([target, keyframeTS, configuration, resolution, duration, frameRate]() {
    Util::setStreamName(livepeerThreadStreamName);
    HTTP::Downloader warmup;
    warmup.progressCallback = []() { return !livepeerStopRequested.load(std::memory_order_acquire); };
    warmup.dataTimeout = Mist::LIVEPEER_SESSION_WARMUP_TIMEOUT_S;
    warmup.retryCount = Mist::LIVEPEER_DOWNLOADER_RETRY_COUNT;
    warmup.setHeader("Content-Type", "video/mp2t");
    warmup.setHeader("Content-Resolution", resolution);
    warmup.setHeader("Content-Duration", duration);
    if (frameRate.size()) { warmup.setHeader("Content-Frame-Rate", frameRate); }
    warmup.setHeader("Livepeer-Transcode-Configuration", configuration);
    const uint64_t began = Util::bootMS();
    if (warmup.post(target, keyframeTS) && warmup.getStatusCode() == 202) {
      MEDIUM_MSG("Livepeer session warm-up of %zu bytes accepted by %s in %" PRIu64 " ms", keyframeTS.size(),
                 HTTP::logTarget(target.getUrl()).c_str(), Util::bootMS() - began);
    } else {
      MEDIUM_MSG("Livepeer session warm-up to %s failed after %" PRIu64 " ms: %" PRIu32 " %s",
                 HTTP::logTarget(target.getUrl()).c_str(),
                 Util::bootMS() - began, warmup.getStatusCode(), warmup.getStatusText().c_str());
    }
  });
}

namespace Mist{

  bool livepeerQueuesDrained();

  std::set<std::string> broadcasterAddresses() {
    std::set<std::string> addrs;
    jsonForEach (lpBroad, bCast) {
      if (bCast->isMember("address")) { addrs.insert((*bCast)["address"].asStringRef()); }
    }
    return addrs;
  }

  //Source process, takes data from input stream and sends to livepeer
  class ProcessSource : public TSOutput{
  public:
    bool isRecording(){return false;}
    bool isReadyForPlay() { return true; }
    /// The codecs the source sends to the gateway.
    static void addSourceCodecs(JSON::Value & sourceCapa) {
      sourceCapa["codecs"][0u][0u].append("+H264");
      sourceCapa["codecs"][0u][0u].append("+HEVC");
      sourceCapa["codecs"][0u][1u].append("+AAC");
    }
    ProcessSource(Socket::Connection & c, Util::Config & _cfg, JSON::Value & _capa) : TSOutput(c, _cfg, _capa) {
      meta.ignorePid(getpid());
      capa["name"] = "Livepeer";
      addSourceCodecs(capa);
      realTime = 0;
      wantRequest = false;
      parseData = true;
      currPreSeg = 0;
      tailFinalized = false;
    }
    inline virtual bool keepGoing() { return config->is_active; }
    virtual bool onFinish(){
      bool ret = TSOutput::onFinish();
      finishCurrentSegment();
      if (!ret) {
        livepeerSourceEOF.store(true, std::memory_order_release);
        if (!Util::Config::stopRequested()) {
          // Output::run may drop the shared active flag immediately after
          // onFinish returns. Enter drain mode before the sink observes that.
          conf.is_active = true;
          co.is_active = true;
        }
      }
      if (opt.isMember("exit_unmask") && opt["exit_unmask"].asBool()){
        if (userSelect.size()){
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            INFO_MSG("Unmasking source track %zu" PRIu64, it->first);
            meta.validateTrack(it->first, TRACK_VALID_ALL);
          }
        }
      }
      return ret;
    }
    /// A stop (a signal another thread handled, or requestLivepeerStop) ends this thread's read
    /// without a reason of its own; it is no failure of the source.
    virtual void determineExitReason() {
      if (Util::Config::stopRequested()) { Util::logExitReason(ER_CLEAN_SIGNAL, "process stopped"); }
    }
    virtual void dropTrack(size_t trackId, const std::string &reason, bool probablyBad = true){
      if (opt.isMember("exit_unmask") && opt["exit_unmask"].asBool()){
        INFO_MSG("Unmasking source track %zu" PRIu64, trackId);
        meta.validateTrack(trackId, TRACK_VALID_ALL);
      }
      TSOutput::dropTrack(trackId, reason, probablyBad);
    }
    size_t currPreSeg;
    bool tailFinalized;
    void sendTS(const char *tsData, size_t len = 188){
      preparedSegment & segment = presegs[currPreSeg];
      if (!segment.data.size()) {
        segment.time = thisPacket.getTime();
        segment.hasVideo = false;
      }
      if (!segment.hasVideo && M.getType(thisIdx) == "video") {
        segment.videoTime = thisPacket.getTime();
        segment.videoOffset = thisPacket.getInt("offset");
        segment.hasVideo = true;
      }
      segment.data.append(tsData, len);
    };
    bool finishCurrentSegment() {
      if (tailFinalized) { return false; }
      tailFinalized = true;
      Mist::preparedSegment & cur = presegs[currPreSeg];
      if (livepeerStopRequested.load(std::memory_order_acquire) || cur.fullyWritten.load(std::memory_order_acquire) ||
          cur.data.size() <= 187) {
        return false;
      }
      size_t mainIdx = getMainSelectedTrack();
      if (mainIdx == INVALID_TRACK_ID) { mainIdx = sourceIndex.load(std::memory_order_relaxed); }
      if (mainIdx == INVALID_TRACK_ID) { mainIdx = thisIdx; }
      uint64_t endTime = statSourceMs.load(std::memory_order_relaxed);
      if (thisTime > endTime) { endTime = thisTime; }
      if (mainIdx != INVALID_TRACK_ID) {
        sourceIndex.store(mainIdx, std::memory_order_relaxed);
        uint64_t trackEnd = M.getNowms(mainIdx);
        if (M.getLastms(mainIdx) > trackEnd) { trackEnd = M.getLastms(mainIdx); }
        if (trackEnd > endTime) { endTime = trackEnd; }
      }
      cur.keyNo = keyCount;
      cur.width = mainIdx == INVALID_TRACK_ID ? 0 : M.getWidth(mainIdx);
      cur.height = mainIdx == INVALID_TRACK_ID ? 0 : M.getHeight(mainIdx);
      cur.segDuration = endTime > cur.time ? endTime - cur.time : 1;
      cur.fullyRead.store(false, std::memory_order_relaxed);
      cur.fullyWritten.store(true, std::memory_order_release);
      statQueueDepth.fetch_add(1, std::memory_order_relaxed);
      INFO_MSG("Finalizing Livepeer tail segment %" PRIu64 " (%" PRIu64 "-%" PRIu64 " = %" PRIu64 " ms, %zu bytes)",
               cur.keyNo, cur.time, cur.time + cur.segDuration, cur.segDuration, cur.data.size());
      currPreSeg = (currPreSeg + 1) % PRESEG_COUNT;
      ++keyCount;
      return true;
    }
    virtual void initialSeek(bool dryRun = false){
      if (!meta){return;}
      if (!dryRun){
        // Under mask_replaced_originals the buffer masks the source only when the ladder replaces it.
        if (!opt["mask_replaced_originals"].asBool()) { maskSourceTracks(meta, userSelect, opt); }
        if (!meta.getLive() || (opt.isMember("leastlive") && opt["leastlive"].asBool())) {
          INFO_MSG("Seeking to earliest point in stream");
          seek(0);
          return;
        }
        if (processingControlledRealtime()) {
          const uint64_t resumeAt = resumePosition();
          if (resumeAt) {
            INFO_MSG("Continuing renditions that a previous run produced: seeking to source keyframe at %" PRIu64 " ms", resumeAt);
            seek(resumeAt);
            return;
          }
        }
      }
      Output::initialSeek(dryRun);
    }
    /// Where a restarted run in a process-controlled stream continues: the first source keyframe
    /// after the end of what every configured profile already produced (the last keyframe before
    /// it while the source has not reached further; the sink drops what was produced already), or
    /// 0 to start from the beginning (a profile has no rendition yet, or this run has no output
    /// identity).
    uint64_t resumePosition() {
      if (DTSC::outputKeyScope.empty() || !opt["target_profiles"].isArray() || !opt["target_profiles"].size()) {
        return 0;
      }
      uint64_t produced = 0xFFFFFFFFFFFFFFFFull;
      jsonForEach (opt["target_profiles"], prof) {
        const size_t rendition = M.findOutputKeyTrack(DTSC::outputKey(DTSC::outputKeyScope, (*prof)["name"].asString()));
        if (rendition == INVALID_TRACK_ID || !M.getLastms(rendition)) { return 0; }
        if (M.getLastms(rendition) < produced) { produced = M.getLastms(rendition); }
      }
      const size_t mainIdx = getMainSelectedTrack();
      if (mainIdx == INVALID_TRACK_ID || M.getType(mainIdx) != "video") { return 0; }
      DTSC::Keys keys(M.keys(mainIdx));
      uint64_t lastKeyBefore = 0;
      for (size_t i = keys.getFirstValid(); i < keys.getEndValid(); ++i) {
        if (keys.getTime(i) > produced) { return keys.getTime(i); }
        lastKeyBefore = keys.getTime(i);
      }
      return lastKeyBefore;
    }
    void sendNext(){
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        if (pData["source_tracks"].size() != userSelect.size()){
          pData["source_tracks"].null();
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            pData["source_tracks"].append((uint64_t)it->first);
          }
        }
      }
      uint64_t sourceMs = statSourceMs.load(std::memory_order_relaxed);
      while (thisTime > sourceMs && !statSourceMs.compare_exchange_weak(sourceMs, thisTime, std::memory_order_relaxed)) {}

      // Split if we have a keyframe which contains new init data
      if (thisPacket.getFlag("keyframe") && M.trackLoaded(thisIdx) && M.getType(thisIdx) == "video") {
        // Always split if we current segment is long enough
        bool shouldSplit = (thisTime - presegs[currPreSeg].time) >= 1000;
        // Else check for changes to init data
        if (!shouldSplit) {
          char *dataPointer = 0;
          size_t dataLen = 0;
          thisPacket.getString("data", dataPointer, dataLen);
          std::string codec = M.getCodec(thisIdx);
          if (codec == "H264" && dataLen > 3) {
            uint8_t nalType = (dataPointer[4] & 0x1F);
            switch (nalType) {
              case 0x07: // sps
              case 0x08: // pps
                shouldSplit = true;
                HIGH_MSG("Switching to new segment since the current keyframe contains new init data");
              default: break;
            }
          } else if (codec == "HEVC" && dataLen > 3) {
            uint8_t nalType = (dataPointer[4] & 0x7E) >> 1;
            switch (nalType) {
              case 32: // vps
              case 33: // sps
              case 34: // pps
                shouldSplit = true;
                HIGH_MSG("Switching to new segment since the current keyframe contains new init data");
              default: break;
            }
          }
        }
        if (shouldSplit) {
          sourceIndex.store(getMainSelectedTrack(), std::memory_order_relaxed);
          // A segment number belongs to a segment that is sent. The first keyframe of a source
          // whose timestamps start at a second or later (MPEG-TS over SRT starts near 1.4 s) is
          // a split with nothing collected yet; it starts segment 0 instead of consuming its number.
          if (presegs[currPreSeg].data.size() > 187) {
            presegs[currPreSeg].keyNo = keyCount;
            presegs[currPreSeg].width = M.getWidth(thisIdx);
            presegs[currPreSeg].height = M.getHeight(thisIdx);
            presegs[currPreSeg].segDuration = thisTime - presegs[currPreSeg].time;
            presegs[currPreSeg].fullyRead.store(false, std::memory_order_relaxed);
            presegs[currPreSeg].fullyWritten.store(true, std::memory_order_release);
            statQueueDepth.fetch_add(1, std::memory_order_relaxed);
            currPreSeg = (currPreSeg + 1) % PRESEG_COUNT;
            ++keyCount;
          }
          // Both upload slots are busy (a slow gateway, or a segment waiting for its insert
          // turn). The wait keeps this output's session counted: MistSession ends a session whose
          // connection stopped updating, and ending it terminates every process connected to it.
          while (!presegs[currPreSeg].fullyRead.load(std::memory_order_acquire) && conf.is_active &&
                 !livepeerStopRequested.load(std::memory_order_acquire)) {
            Util::sleep(100);
            thisBootMs = Util::bootMS();
            stats();
          }
          presegs[currPreSeg].data.assign(0, 0);
          selectDefaultTracks();
          needsLookAhead = 0;
          maxSkipAhead = 0;
          packCounter = 0;
          sendFirst = true;
        }
      }
      TSOutput::sendNext();
      // The first keyframe is all the gateway needs to have the orchestrator set the stream's
      // session up; segment 0 is complete only at the next keyframe.
      if (!sessionWarmupStarted.load(std::memory_order_relaxed) && thisPacket.getFlag("keyframe") &&
          M.getType(thisIdx) == "video" && presegs[currPreSeg].data.size() > 187) {
        startSessionWarmup(std::string(presegs[currPreSeg].data, presegs[currPreSeg].data.size()), M.getWidth(thisIdx),
                           M.getHeight(thisIdx), M.getFpks(thisIdx));
      }
    }
  };

  /// The validity mask of the renditions: the configured target_mask, or by default visible to
  /// viewers and pushes.
  uint8_t outputTrackMask() {
    if (opt.isMember("target_mask") && !opt["target_mask"].isNull() && opt["target_mask"].asString() != "") {
      return opt["target_mask"].asInt();
    }
    return TRACK_VALID_EXT_HUMAN | TRACK_VALID_EXT_PUSH;
  }

  //sink, takes data from livepeer and ingests
  class ProcessSink : public Input{
  public:
    ProcessSink(Util::Config *cfg) : Input(cfg){
      capa["name"] = "Livepeer";
      streamName = opt["sink"].asString();
      if (!streamName.size()){streamName = opt["source"].asString();}
      Util::streamVariables(streamName, opt["source"].asString());
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        pStat["proc_status_update"]["sink"] = streamName;
        pStat["proc_status_update"]["source"] = opt["source"];
      }
      Util::setStreamName(opt["source"].asString() + "→" + streamName);
      DTSC::trackValidDefault = outputTrackMask();
      preRun();
    }
    virtual bool needsLock(){return false;}
    bool isSingular(){return false;}
  private:
    std::map<std::string, readySegment>::iterator segIt;
    std::map<size_t, uint64_t> decodedUntil; ///< monotonic rendition decode clock across segments
    std::map<size_t, uint64_t> resumedUntil; ///< last packet time of each rendition this run resumed
    bool needHeader(){return false;}
    /// The loop also ends when the process is told to stop (a signal another thread handled, or
    /// requestLivepeerStop) while this thread is between packets; that end is no failure.
    virtual void streamMainLoop() {
      Input::streamMainLoop();
      if (Util::Config::stopRequested()) { Util::logExitReason(ER_CLEAN_SIGNAL, "process stopped"); }
    }
    virtual void getNext(size_t idx = INVALID_TRACK_ID){
      thisPacket.null();
      int64_t timeOffset = 0;
      uint64_t trackId = 0;
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        if (pData["sink_tracks"].size() != userSelect.size()){
          pData["sink_tracks"].null();
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            pData["sink_tracks"].append((uint64_t)it->first);
          }
        }
      }
      while (!thisPacket && !livepeerStopRequested.load(std::memory_order_acquire) &&
             (conf.is_active || !Mist::livepeerQueuesDrained())) {
        bool droppedProduced = false;
        {
          std::lock_guard<std::mutex> guard(segMutex);
          std::string oRend;
          uint64_t lastPacket = 0xFFFFFFFFFFFFFFFFull;
          for (segIt = segs.begin(); segIt != segs.end(); ++segIt){
            if (isStuck){
              WARN_MSG("Considering %s: T%" PRIu64 ", fullyWritten: %s, fullyRead: %s", segIt->first.c_str(), segIt->second.lastPacket, segIt->second.fullyWritten?"Y":"N", segIt->second.fullyRead?"Y":"N");
            }
            if (!segIt->second.fullyWritten){continue;}
            if (segIt->second.lastPacket > lastPacket){continue;}
            oRend = segIt->first;
            lastPacket = segIt->second.lastPacket;
          }
          if (oRend.size()){
            if (isStuck){WARN_MSG("Picked %s!", oRend.c_str());}
            readySegment & S = segs[oRend];
            while (!S.S.hasPacket() && S.byteOffset <= S.data.size() - 188){
              S.S.parse(S.data + S.byteOffset, 0);
              S.byteOffset += 188;
              if (S.byteOffset > S.data.size() - 188){S.S.finish();}
            }
            if (S.S.hasPacket()){
              S.S.getEarliestPacket(thisPacket);
              trackId = (S.ID << 16) + thisPacket.getTrackId();
              thisIdx = M.trackIDToIndex(trackId, getpid());
              if (thisIdx == INVALID_TRACK_ID || !M.getCodec(thisIdx).size()){
                INFO_MSG("Initializing track %zi as %" PRIu64 " for playlist %zu", thisPacket.getTrackId(), trackId, S.ID);
                // initializeMetadata validates the track (trackValidDefault):
                // the proc is segment-based, so the first packet is always a
                // keyframe and the rendition is immediately servable. Audio in
                // returned segments is passthrough we don't publish.
                S.S.initializeMetadata(meta, thisPacket.getTrackId(), trackId, sourceIndex.load(std::memory_order_relaxed));
                thisIdx = M.trackIDToIndex(trackId, getpid());
                if (M.getType(thisIdx) == "audio") { meta.validateTrack(thisIdx, 0); }
                // A resumed rendition already holds data up to its last packet.
                if (thisIdx != INVALID_TRACK_ID && M.getLastms(thisIdx)) {
                  resumedUntil[thisIdx] = M.getLastms(thisIdx);
                }
              }
              if (M.getType(thisIdx) == "audio") {
                thisPacket.null();
                droppedProduced = true;
              } else {
                if (!S.offsetCalcd) {
                  // Each encoder owns its decode lead. Align presentation anchors
                  // without imposing the source encoder's reorder depth on it.
                  S.timeOffset =
                    int64_t(S.time) + S.sourceOffset - int64_t(thisPacket.getTime()) - int64_t(thisPacket.getInt("offset"));
                  S.offsetCalcd = true;
                }
                const int64_t decode = int64_t(thisPacket.getTime()) + S.timeOffset;
                const int64_t presentation = decode + int64_t(thisPacket.getInt("offset"));
                uint64_t aligned = std::max<int64_t>(decode, 0);
                const auto previous = decodedUntil.find(thisIdx);
                if (previous != decodedUntil.end() && aligned <= previous->second) { aligned = previous->second + 1; }
                char *payload = 0;
                size_t bytes = 0;
                thisPacket.getString("data", payload, bytes);
                DTSC::Packet adjusted;
                adjusted.genericFill(aligned, presentation - int64_t(aligned), thisPacket.getTrackId(), payload, bytes,
                                     thisPacket.getInt("bpos"), thisPacket.getFlag("keyframe"), thisPacket.getInt("duration"));
                thisPacket = adjusted;
                decodedUntil[thisIdx] = aligned;
                S.lastPacket = aligned;
                uint64_t sinkMs = statSinkMs.load(std::memory_order_relaxed);
                while (S.lastPacket >= sinkMs &&
                       !statSinkMs.compare_exchange_weak(sinkMs, S.lastPacket, std::memory_order_relaxed)) {}
              }
              // A restarted run may start at the keyframe before the end of what the previous
              // run produced; the part it already produced is dropped.
              std::map<size_t, uint64_t>::iterator resumed = resumedUntil.find(thisIdx);
              if (thisPacket && resumed != resumedUntil.end() && thisPacket.getTime() + timeOffset <= resumed->second) {
                thisPacket.null();
                droppedProduced = true;
              }
            }
            const bool parseExhausted = livepeerSegmentParseExhausted(S.byteOffset, S.data.size(), S.S.hasPacket());
            if (parseExhausted) {
              // A segment that never produced a single packet would otherwise
              // vanish without a trace — the exact failure mode where renditions
              // come back from the gateway but no track ever registers.
              if (livepeerSegmentProducedNoPackets(parseExhausted, S.offsetCalcd)) {
                WARN_MSG("Discarding segment for %s (%zu bytes): TS parse yielded no packets", oRend.c_str(), S.data.size());
              }
              S.fullyWritten = false;
              S.fullyRead = true;
            }
          }
        }
        if (!thisPacket && !droppedProduced) {
          Util::sleep(25);
          if (userSelect.size() && userSelect.begin()->second.getStatus() == COMM_STATUS_REQDISCONNECT){
            procExit.log(ER_CLEAN_LIVE_BUFFER_REQ, 0, "buffer requested shutdown");
            return;
          }
        }
      }

      if (thisPacket){
        char *data = thisPacket.getData();
        //overwrite trackID
        Bit::htobl(data + 8, trackId);
        //overwrite packettime
        thisTime = thisPacket.getTime() + timeOffset;
        Bit::htobll(data + 12, thisTime);
      }
    }
    bool checkArguments(){return true;}
    bool readHeader(){return true;}
    bool openStreamSource(){return true;}
    void parseStreamHeader(){}
    virtual bool publishesTracks(){return false;}
  };



}// namespace Mist

namespace Mist {
  bool livepeerQueuesDrained() {
    if (statQueueDepth.load(std::memory_order_relaxed) || statActiveUploads.load(std::memory_order_relaxed)) {
      return false;
    }
    std::lock_guard<std::mutex> guard(segMutex);
    for (std::map<std::string, readySegment>::iterator it = segs.begin(); it != segs.end(); ++it) {
      if (it->second.fullyWritten || !it->second.fullyRead) { return false; }
    }
    return true;
  }

  bool waitForLivepeerDrain() {
    uint64_t start = Util::bootMS();
    uint64_t lastLog = start;
    size_t pendingSegments = 0;
    uint64_t longestSegmentMs = 0;
    // The source owns these buffers and has finished writing before entering drain.
    for (size_t i = 0; i < PRESEG_COUNT; ++i) {
      if (presegs[i].fullyWritten.load(std::memory_order_acquire) && !presegs[i].fullyRead.load(std::memory_order_acquire)) {
        ++pendingSegments;
        if (presegs[i].segDuration > longestSegmentMs) { longestSegmentMs = presegs[i].segDuration; }
      }
    }
    const uint64_t drainBudgetMs = livepeerDrainBudgetMs(opt, longestSegmentMs, pendingSegments);
    while (!livepeerStopRequested.load(std::memory_order_acquire) && !Util::Config::stopRequested() && !livepeerQueuesDrained()) {
      uint64_t now = Util::bootMS();
      if (now > start + drainBudgetMs) {
        procExit.log(ER_FORMAT_SPECIFIC, 2, "Timed out waiting for Livepeer segment drain; queueDepth=%u activeUploads=%u",
                     statQueueDepth.load(std::memory_order_relaxed), statActiveUploads.load(std::memory_order_relaxed));
        livepeerStopRequested.store(true, std::memory_order_release);
        return false;
      }
      if (now > lastLog + 1000) {
        lastLog = now;
        INFO_MSG("Waiting for Livepeer segment drain: queueDepth=%u activeUploads=%u",
                 statQueueDepth.load(std::memory_order_relaxed), statActiveUploads.load(std::memory_order_relaxed));
      }
      Util::sleep(25);
    }
    if (Util::Config::stopRequested()) { livepeerStopRequested.store(true, std::memory_order_release); }
    return livepeerQueuesDrained();
  }
} // namespace Mist

void sinkThread(){
  Util::setStreamName(livepeerThreadStreamName);
  Mist::ProcessSink in(&co);
  co.activate();
  co.is_active = true;
  INFO_MSG("Running sink thread...");
  int rc = in.run();
  if (rc == 0) {
    procExit.logThreadFinished("Sink thread finished");
  } else {
    procExit.log(Util::mRExitReason ? Util::mRExitReason : ER_UNKNOWN, rc, "%s",
                 Util::exitReason[0] ? Util::exitReason : "Sink thread failed");
  }
  INFO_MSG("Sink thread shutting down");
  // Without the sink nothing takes the queued renditions any more: a sink that ended (its input
  // session was stopped) before the queue drained stops the process instead of leaving the
  // source and upload threads waiting for it.
  const bool stopped = Util::Config::stopRequested();
  const bool sourceDone = livepeerSourceEOF.load(std::memory_order_acquire);
  if (stopped || !sourceDone || !Mist::livepeerQueuesDrained()) {
    std::string why = "sink thread ended before the segment queue drained";
    if (stopped) {
      why = "sink thread ended after a stop request";
    } else if (!sourceDone) {
      why = "sink thread ended before the source finished";
    }
    if (Util::exitReason[0]) { why += std::string(": ") + Util::exitReason; }
    requestLivepeerStop(why.c_str());
  }
}

/// The audio passed through with the renditions: none unless audio_select names any.
std::string audioSelector() {
  if (Mist::opt.isMember("audio_select") && Mist::opt["audio_select"].isString() && Mist::opt["audio_select"]) {
    return Mist::opt["audio_select"].asStringRef();
  }
  return "none";
}

/// The selector the source reads with: the configured source_track (default maxbps, which reads
/// the transcode source, see Util::transcodeSourceSelector) as video, plus the passed-through audio.
std::string sourceTrackSelector() {
  std::string video_select = "maxbps";
  if (Mist::opt.isMember("source_track") && Mist::opt["source_track"].isString() && Mist::opt["source_track"]) {
    video_select = Mist::opt["source_track"].asStringRef();
  }
  video_select = Util::transcodeSourceSelector(video_select);
  return "audio=" + audioSelector() + "&video=" + video_select;
}

/// The input selection and renditions of this configuration (see process_outputs.h): an H264 track
/// per named profile, which carries the profile's track_inhibit, track_retain and target bitrate
/// (track_retain_bitrate) so the processing graph drops what they rule out, and its passed-through audio,
/// which no reader sees (see ProcessSink::streamMainLoop).
JSON::Value processDeclaration() {
  JSON::Value sourceCapa;
  Mist::ProcessSource::addSourceCodecs(sourceCapa);
  JSON::Value declaration;
  declaration["select"] = Mist::declaredSelection(Mist::selectionQuery(sourceTrackSelector()), sourceCapa);
  declaration["outputs"].append(JSON::Value());
  declaration["outputs"].shrink(0);
  if (!Mist::opt["target_profiles"].isArray()) { return declaration; }
  jsonForEachConst (Mist::opt["target_profiles"], prof) {
    if (!prof->isObject() || !(*prof)["name"].isString() || !(*prof)["name"].asStringRef().size()) { continue; }
    DTSC::TrackMetadata rendition;
    rendition.type = "video";
    rendition.codec = "H264";
    rendition.output = (*prof)["name"].asStringRef();
    JSON::Value output = Mist::declaredOutput(rendition, Mist::outputTrackMask());
    if (prof->isMember("track_inhibit")) { output["track_inhibit"] = (*prof)["track_inhibit"]; }
    if (prof->isMember("track_retain")) {
      output["track_retain"] = (*prof)["track_retain"];
      output["track_retain_bitrate"] = (*prof)["bitrate"].asInt();
    }
    declaration["outputs"].append(output);
    if (audioSelector() == "none") { continue; }
    DTSC::TrackMetadata audio;
    audio.type = "audio";
    audio.codec = "AAC";
    audio.output = rendition.output + ".audio";
    output = Mist::declaredOutput(audio, 0);
    if (prof->isMember("track_inhibit")) { output["track_inhibit"] = (*prof)["track_inhibit"]; }
    if (prof->isMember("track_retain")) {
      output["track_retain"] = (*prof)["track_retain"];
      output["track_retain_bitrate"] = (*prof)["bitrate"].asInt();
    }
    declaration["outputs"].append(output);
  }
  return declaration;
}

void sourceThread(){
  Util::setStreamName(livepeerThreadStreamName);
  conf.addOption("streamname",
                 JSON::fromString("{\"arg\":\"string\",\"short\":\"s\",\"long\":"
                                  "\"stream\",\"help\":\"The name of the stream "
                                  "that this connector will transmit.\"}"));
  JSON::Value opt;
  opt["arg"] = "string";
  opt["default"] = "";
  opt["arg_num"] = 1;
  opt["help"] = "Target filename to store EBML file as, or - for stdout.";
  conf.addOption("target", opt);
  conf.getOption("streamname", true).append(Mist::opt["source"].c_str());
  conf.getOption("target", true).append("-?" + sourceTrackSelector());
  JSON::Value capa;
  Mist::ProcessSource::init(&conf, capa);
  conf.is_active = true;
  Socket::Connection c;
  Mist::ProcessSource out(c, conf, capa);
  if (conf.is_active){
    INFO_MSG("Running source thread...");
    int rc = out.run();
    std::string sourceExitReason = Util::mRExitReason ? Util::mRExitReason : "";
    bool cleanExit = (sourceExitReason.compare(0, 5, "CLEAN") == 0);
    if (rc == 0 && cleanExit) {
      livepeerSourceEOF.store(true, std::memory_order_release);
      procExit.log(sourceExitReason.size() ? sourceExitReason.c_str() : ER_CLEAN_EOF, 0, "%s",
                   sourceExitReason == ER_CLEAN_CONTROLLER_REQ ? Util::exitReason : "Source thread finished");
      if (!Util::Config::stopRequested()) {
        // Output::run uses Util::Config::is_active as a process-wide flag and
        // may clear it on clean VOD EOF. Keep the process alive long enough for
        // Livepeer uploads, retries and sink insertion to drain.
        conf.is_active = true;
        co.is_active = true;
      }
    } else if (livepeerStopRequested.load(std::memory_order_acquire)) {
      // Another thread stopped the process and recorded why (its sink's session was stopped, an
      // upload failed for good): the source ending under that stop is no failure of its own.
      INFO_MSG("Source thread ended after a stop request: %s", Util::exitReason);
    } else {
      procExit.log(Util::mRExitReason ? Util::mRExitReason : ER_UNKNOWN, rc, "%s",
                   Util::exitReason[0] ? Util::exitReason : "Source thread failed");
      livepeerStopRequested.store(true, std::memory_order_release);
    }
    // A stopped process does not wait for its queued segments.
    if (cleanExit && !Util::Config::stopRequested()) {
      if (!Mist::waitForLivepeerDrain()) { WARN_MSG("Livepeer drain did not complete cleanly"); }
    }
    INFO_MSG("Stopping source thread");
  }else{
    procExit.log(ER_READ_START_FAILURE, 2, "Source thread failed to initialize");
    livepeerStopRequested.store(true, std::memory_order_release);
  }
  std::string why = "source thread ended";
  if (Util::exitReason[0]) { why += std::string(": ") + Util::exitReason; }
  requestLivepeerStop(why.c_str());
}

/// Structure to hold per-rendition information
struct RenditionInfo {
    std::string name;
    size_t bytes;
};

/// Result from parsing multipart response
struct MultipartResult {
    size_t renditionCount;
    size_t totalOutputBytes;
    std::vector<RenditionInfo> renditions;
    size_t partsSeen; ///< renditions in the response, inserted or not
};

/// Inserts a part into the queue of parts to parse, once the sink finished the previous part of
/// this rendition. Returns false when the process stopped before it could.
bool insertPart(const Mist::preparedSegment & mySeg, const std::string & rendition, void *ptr, size_t len) {
  uint64_t waitTime = Util::bootMS();
  uint64_t lastAlert = waitTime;
  while (!livepeerStopRequested.load(std::memory_order_acquire)) {
    {
      std::lock_guard<std::mutex> guard(segMutex);
      Mist::readySegment & seg = Mist::segs[rendition];
      // The rendition name is the profile name: the output this process continues across restarts.
      if (seg.S.getOutputName().empty()) { seg.S.setOutputName(rendition); }
      if (seg.fullyRead) {
        HIGH_MSG("Inserting %zi bytes of %s, originally for time %" PRIu64, len, rendition.c_str(), mySeg.time);
        seg.set(mySeg.hasVideo ? mySeg.videoTime : mySeg.time, ptr, len, mySeg.videoOffset);
        return true;
      }
    }
    uint64_t currMs = Util::bootMS();
    isStuck = false;
    if (currMs-waitTime > 5000 && currMs-lastAlert > 1000){
      lastAlert = currMs;
      INFO_MSG("Waiting for %s to finish parsing current part (%" PRIu64 "ms)...", rendition.c_str(), currMs-waitTime);
      isStuck = true;
    }
    Util::sleep(100);
  }
  return false;
}

/// Parses a multipart response, returns rendition details
MultipartResult parseMultipart(const Mist::preparedSegment & mySeg, const std::string & cType, const std::string & d) {
  MultipartResult result;
  result.renditionCount = 0;
  result.totalOutputBytes = 0;
  result.partsSeen = 0;
  std::string bound;
  if (cType.find("boundary=") != std::string::npos){
    bound = "--"+cType.substr(cType.find("boundary=")+9);
  }
  if (!bound.size()){
    FAIL_MSG("Could not parse boundary string from Content-Type header!");
    return result;
  }
  size_t startPos = 0;
  size_t nextPos = d.find(bound, startPos);
  //While there is at least one boundary to be found
  while (nextPos != std::string::npos){
    startPos = nextPos+bound.size()+2;
    nextPos = d.find(bound, startPos);
    if (nextPos != std::string::npos){
      //We have a start and end position, looking good so far...
      size_t headEnd = d.find("\r\n\r\n", startPos);
      if (headEnd == std::string::npos || headEnd > nextPos){
        FAIL_MSG("Could not find end of headers for multi-part part; skipping to next part");
        continue;
      }
      //Alright, we know where our headers and data are. Parse the headers
      std::map<std::string, std::string> partHeaders;
      size_t headPtr = startPos;
      size_t nextNL = d.find("\r\n", headPtr);
      while (nextNL != std::string::npos && nextNL <= headEnd){
        size_t col = d.find(":", headPtr);
        if (col != std::string::npos && col < nextNL){
          partHeaders[d.substr(headPtr, col-headPtr)] = d.substr(col+2, nextNL-col-2);
        }
        headPtr = nextNL+2;
        nextNL = d.find("\r\n", headPtr);
      }
      for (std::map<std::string, std::string>::iterator it = partHeaders.begin(); it != partHeaders.end(); ++it){
        VERYHIGH_MSG("Header %s = %s", it->first.c_str(), it->second.c_str());
      }
      size_t bodyLen = nextPos - headEnd - 6;
      VERYHIGH_MSG("Body has length %zi", bodyLen);
      std::string preType = partHeaders["Content-Type"].substr(0, 10);
      Util::stringToLower(preType);
      if (preType == "video/mp2t"){
        ++result.partsSeen;
        // Stopped while waiting to insert: the rest of the response is not inserted either.
        if (!insertPart(mySeg, partHeaders["Rendition-Name"], (void *)(d.data() + headEnd + 4), bodyLen)) { break; }
        ++result.renditionCount;
        result.totalOutputBytes += bodyLen;
        RenditionInfo rInfo;
        rInfo.name = partHeaders["Rendition-Name"];
        rInfo.bytes = bodyLen;
        result.renditions.push_back(rInfo);
      }
    }
  }
  return result;
}

/// Gives up a segment without renditions: waits for its insertion turn and
/// passes it, so the renditions continue with the next segment.
void skipSegment(size_t myNum, Mist::preparedSegment & mySeg) {
  uint64_t sinkWaitStart = Util::getMicros();
  while (!insertOrder.isCurrent(myNum) && !livepeerStopRequested.load(std::memory_order_acquire)) { Util::sleep(100); }
  statTotalSinkWaitUs.fetch_add(Util::getMicros(sinkWaitStart), std::memory_order_relaxed);
  if (livepeerStopRequested.load(std::memory_order_acquire)) { return; }

  mySeg.fullyWritten.store(false, std::memory_order_relaxed);
  mySeg.fullyRead.store(true, std::memory_order_release);
  statQueueDepth.fetch_sub(1, std::memory_order_relaxed);
  if (!insertOrder.complete(myNum)) {
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer segment skip completed out of order");
    requestLivepeerStop("segment skip completed out of order");
  }
}

void segmentRejectedTrigger(size_t myNum, Mist::preparedSegment & mySeg, const std::string & bc1, const std::string & bc2) {
  if (Triggers::shouldTrigger("LIVEPEER_SEGMENT_REJECTED", Util::streamName)){
    FAIL_MSG("Segment could not be transcoded, skipping to next and submitting for analysis");
    JSON::Value trackInfo;
    trackInfo["width"] = mySeg.width;
    trackInfo["height"] = mySeg.height;
    trackInfo["duration"] = mySeg.segDuration;
    std::string payload = Mist::opt.toString()+"\n"+Encodings::Base64::encode(std::string(mySeg.data, mySeg.data.size()))+"\n"+trackInfo.toString()+"\n"+bc1+"\n"+bc2;
    Triggers::doTrigger("LIVEPEER_SEGMENT_REJECTED", payload, Util::streamName);
  }else{
    FAIL_MSG("Segment could not be transcoded, skipping to next");
  }
  skipSegment(myNum, mySeg);
}

/// Gives up a segment every broadcaster rejected. Returns true when the job was
/// stopped instead (VOD processing), in which case the upload thread must exit.
bool rejectSegment(size_t myNum, Mist::preparedSegment & mySeg, const std::string & bc1, const std::string & bc2) {
  if (Mist::livepeerRejectedSegmentStopsJob(Mist::opt, Util::streamName)) {
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer rejected segment %s (422); stopping so the local fallback transcodes the whole source",
                 JSON::Value(mySeg.keyNo).asString().c_str());
    requestLivepeerStop("rejected segment (422) stops this job");
    return true;
  }
  segmentRejectedTrigger(myNum, mySeg, bc1, bc2);
  return false;
}

void uploadThread(size_t myNum){
  Util::setStreamName(livepeerThreadStreamName);
  Mist::preparedSegment & mySeg = Mist::presegs[myNum];
  HTTP::Downloader upper;
  // A stopping process gives up the upload it is waiting on instead of waiting out the
  // segment's deadline, so it exits as soon as it decided to.
  upper.progressCallback = []() {
    if (livepeerStopRequested.load(std::memory_order_acquire)) { return false; }
    return conf.is_active || livepeerSourceEOF.load(std::memory_order_acquire);
  };
  bool was422 = false;
  uint32_t consecutive422 = 0;
  std::string prevURL;
  while (!livepeerStopRequested.load(std::memory_order_acquire)) {
    // Block until source thread has prepared this slot. Time spent here counts
    // as "source wait"; we are starved for input.
    uint64_t srcWaitStart = Util::getMicros();
    while (!livepeerStopRequested.load(std::memory_order_acquire) && !mySeg.fullyWritten.load(std::memory_order_acquire)) {
      if (livepeerSourceEOF.load(std::memory_order_acquire)) {
        statTotalSourceWaitUs.fetch_add(Util::getMicros(srcWaitStart), std::memory_order_relaxed);
        return;
      }
      if (!conf.is_active) {
        statTotalSourceWaitUs.fetch_add(Util::getMicros(srcWaitStart), std::memory_order_relaxed);
        return;
      }
      Util::sleep(100);
    }
    statTotalSourceWaitUs.fetch_add(Util::getMicros(srcWaitStart), std::memory_order_relaxed);
    if (livepeerStopRequested.load(std::memory_order_acquire) || !mySeg.fullyWritten.load(std::memory_order_acquire)) {
      return;
    } // Exit early on shutdown
    const Mist::LivepeerSegmentInfo seg = {mySeg.keyNo, mySeg.time,   mySeg.segDuration,
                                           mySeg.width, mySeg.height, (uint64_t)mySeg.data.size()};
    size_t attempts = 0;
    // Every attempt for this segment goes to segAddr; it only changes through
    // the broadcaster switch below, so a re-send meant for the same gateway
    // never follows another upload thread's switch.
    std::string segAddr;
    std::set<std::string> failedHere;
    uint64_t segFirstSendMs = 0;
    // When the first upload of this segment finished writing its body: the gateway's budget for
    // the segment starts about then (see livepeerSegmentBudgetSpent).
    uint64_t segBodySentMs = 0;
    do{
      HTTP::URL target;
      bool startsSession = false;
      {
        std::lock_guard<std::mutex> guard(broadcasterMutex);
        if (segAddr.empty()) { segAddr = Mist::currBroadAddr; }
        target = HTTP::URL(segAddr + "/live/" + Mist::lpID + "/" + JSON::Value(mySeg.keyNo).asString() + ".ts");
        upper.setHeader("Cookie", cookie);
        startsSession = Mist::livepeerSegmentStartsSession(sessionStarts, segAddr, mySeg.keyNo);
      }
      // The gateway owns orchestrator selection, retries and hedging within the
      // segment's deadline and answers before it ends; Mist's socket only needs
      // to outlast that, and makes one attempt per request so the loop below
      // decides every re-send. The segment that starts the session on its
      // gateway also waits out the session setup there, and every segment waits
      // for this job's uploads still mid-POST, which are ahead of it in the session.
      uint64_t deadlineMs = Mist::livepeerSegmentDeadlineMs(Mist::opt, mySeg.segDuration, startsSession,
                                                            statActiveUploads.load(std::memory_order_relaxed));
      if (startsSession && !segFirstSendMs) {
        INFO_MSG("Seg %s starts the Livepeer session on %s: %" PRIu64 " ms budget",
                 JSON::Value(mySeg.keyNo).asString().c_str(), segAddr.c_str(), deadlineMs);
      }
      upper.dataTimeout = Mist::livepeerSocketTimeoutSeconds(deadlineMs);
      upper.retryCount = Mist::LIVEPEER_DOWNLOADER_RETRY_COUNT;
      upper.setHeader("Accept", "multipart/mixed");
      upper.setHeader("Content-Duration", JSON::Value(mySeg.segDuration).asString());
      upper.setHeader("Content-Resolution", JSON::Value(mySeg.width).asString()+"x"+JSON::Value(mySeg.height).asString());

      // If the Livepeer API Key hasn't been set then we send the configuration as an HTTP header rather than pushing to the API
      if (!Mist::opt.isMember("access_token") || !Mist::opt["access_token"] || !Mist::opt["access_token"].isString()) {
        // Workload-aware transcode contract: the gateway parses these camelCase keys
        // from the same header to own deadline, selection and retry policy.
        JSON::Value tc = Mist::buildLivepeerTranscodeConfiguration(Mist::opt, deadlineMs);
        upper.setHeader("Livepeer-Transcode-Configuration", tc.toString());
      }

      if (!segFirstSendMs) { segFirstSendMs = Util::bootMS(); }
      uint64_t uplTime = Util::getMicros();
      statActiveUploads.fetch_add(1, std::memory_order_relaxed);
      bool postOk = upper.post(target, mySeg.data, mySeg.data.size());
      statActiveUploads.fetch_sub(1, std::memory_order_relaxed);
      if (!segBodySentMs && upper.requestWasSent()) { segBodySentMs = upper.bodySentAt(); }
      if (postOk) {
        uplTime = Util::getMicros(uplTime);
        statTotalExternalUs.fetch_add(uplTime, std::memory_order_relaxed);
        if (upper.getStatusCode() == 200){
          MEDIUM_MSG("Uploaded %zu bytes (time %" PRIu64 "-%" PRIu64 " = %" PRIu64 " ms) to %s in %.2f ms",
                     mySeg.data.size(), mySeg.time, mySeg.time + mySeg.segDuration, mySeg.segDuration,
                     HTTP::logTarget(target.getUrl()).c_str(), uplTime / 1000.0);
          was422 = false;
          consecutive422 = 0;
          prevURL.clear();
          mySeg.fullyWritten.store(false, std::memory_order_relaxed);
          {
            std::lock_guard<std::mutex> guard(broadcasterMutex);
            std::string newCookie = upper.getCookie();
            if (newCookie.size() && newCookie != cookie) { cookie = newCookie; }
          }
          // Sink wait: blocked waiting for our insertion turn (serialized
          // across uploadThreads).
          uint64_t sinkWaitStart = Util::getMicros();
          while (!insertOrder.isCurrent(myNum) && !livepeerStopRequested.load(std::memory_order_acquire)) {
            Util::sleep(100);
          }
          statTotalSinkWaitUs.fetch_add(Util::getMicros(sinkWaitStart), std::memory_order_relaxed);
          if (livepeerStopRequested.load(std::memory_order_acquire)) { return; } // Exit early on shutdown
          // Local work: multipart parse + per-rendition insert. Whatever
          // happens here is CPU we're spending on this proc.
          uint64_t workStart = Util::getMicros();
          MultipartResult mpResult;
          mpResult.renditionCount = 0;
          mpResult.totalOutputBytes = 0;
          mpResult.partsSeen = 0;
          if (upper.getHeader("Content-Type").substr(0, 10) == "multipart/"){
            mpResult = parseMultipart(mySeg, upper.getHeader("Content-Type"), upper.const_data());
          }else{
            ++statFailParse;
            FAIL_MSG("Non-multipart response (%s, %zu bytes) received - this version only works "
                     "with multipart!",
                     upper.getHeader("Content-Type").c_str(), upper.const_data().size());
          }
          // Stopped before every rendition was inserted: this segment is not complete, and
          // nothing is reported about it.
          if (!Mist::livepeerSegmentInserted(mpResult.partsSeen, mpResult.renditionCount)) { return; }
          mySeg.fullyRead.store(true, std::memory_order_release);
          statQueueDepth.fetch_sub(1, std::memory_order_relaxed);
          consecutiveBudgetMisses.store(0, std::memory_order_relaxed);
          if (!insertOrder.complete(myNum)) {
            procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer response completed out of order");
            requestLivepeerStop("response completed out of order");
            return;
          }
          statTotalLocalWorkUs.fetch_add(Util::getMicros(workStart), std::memory_order_relaxed);

          // Always publish observed speed to ProcState; the controller needs
          // this independent of whether LIVEPEER_SEGMENT_COMPLETE is wired up.
          // Only the trigger payload emission lives behind shouldTrigger().
          uint64_t turnaroundMs = uplTime / 1000;
          double speedFactor = turnaroundMs > 0 ? (double)seg.duration / (double)turnaroundMs : 0.0;
          {
            double sf = speedFactor;
            if (sf < 0) sf = 0;
            if (sf > 65535.0) sf = 65535.0;
            statLastSegSpeedQ16_16.store((uint32_t)(sf * 65536.0), std::memory_order_relaxed);
          }

          if (Triggers::shouldTrigger("LIVEPEER_SEGMENT_COMPLETE", Util::streamName)) {
            // Build renditions JSON array (only this field is JSON since it's variable-length)
            JSON::Value renditionsJson;
            for (size_t i = 0; i < mpResult.renditions.size(); ++i) {
              JSON::Value rend;
              rend["name"] = mpResult.renditions[i].name;
              rend["bytes"] = (uint64_t)mpResult.renditions[i].bytes;
              renditionsJson.append(rend);
            }

            std::string payload = std::string(Util::streamName) + "\n" + // 1. stream name
              Mist::lpID + "\n" + // 2. livepeer session ID
              JSON::Value(seg.keyNo).asString() + "\n" + // 3. segment number
              JSON::Value(seg.time).asString() + "\n" + // 4. segment start ms
              JSON::Value(seg.duration).asString() + "\n" + // 5. segment duration ms
              JSON::Value(seg.width).asString() + "\n" + // 6. source width
              JSON::Value(seg.height).asString() + "\n" + // 7. source height
              JSON::Value(seg.bytes).asString() + "\n" + // 8. input bytes
              JSON::Value((uint64_t)mpResult.totalOutputBytes).asString() + "\n" + // 9. output bytes total
              JSON::Value(mpResult.renditionCount).asString() + "\n" + // 10. rendition count
              JSON::Value((uint64_t)attempts).asString() + "\n" + // 11. attempt count
              target.getUrl() + "\n" + // 12. broadcaster URL
              JSON::Value(turnaroundMs).asString() + "\n" + // 13. turnaround ms
              JSON::Value(speedFactor).asString() + "\n" + // 14. speed factor
              renditionsJson.toString(); // 15. renditions (JSON array)
            Triggers::doTrigger("LIVEPEER_SEGMENT_COMPLETE", payload, Util::streamName);
          }
          break;//Success: no need to retry
        }else if (upper.getStatusCode() == 422){
          // Segment rejected by the broadcaster as faulty: try one other broadcaster, then give it
          // up. The rejecting broadcaster never gets it again (see livepeerRejectionStep).
          ++statFailN200;
          ++consecutive422;
          WARN_MSG("Rejected upload of %zu bytes to %s after %.2f ms: %" PRIu32 " %s", mySeg.data.size(),
                   HTTP::logTarget(target.getUrl()).c_str(), uplTime / 1000.0, upper.getStatusCode(),
                   upper.getStatusText().c_str());
          if (Mist::livepeerShouldFallback(consecutive422)) {
            procExit.log(ER_FORMAT_SPECIFIC, 2,
                         "Livepeer: %" PRIu32 " consecutive segment rejections (422) — falling back", consecutive422);
            requestLivepeerStop("consecutive segment rejections (422)");
            return;
          }
          if (Mist::livepeerRejectionStep(was422) == Mist::LivepeerRejectionStep::RejectSegment) {
            if (rejectSegment(myNum, mySeg, prevURL, target.getUrl())) { return; }
            was422 = false;
            prevURL.clear();
            break;
          }
          prevURL = target.getUrl();
          was422 = true;
        } else if (upper.getStatusCode() == 503) {
          // No result yet: the gateway keeps working on the segment until its
          // deadline, and re-posting it to the same gateway joins that work.
          // Once the segment's whole budget is spent it is given up or, for
          // a VOD job, sent again with a new budget.
          ++statFailN200;
          const uint64_t nowMs = Util::bootMS();
          uint64_t elapsedMs = nowMs - (segBodySentMs ? segBodySentMs : segFirstSendMs);
          WARN_MSG("No result for seg %s from %s after %.2f ms (%" PRIu64 " of %" PRIu64 " ms budget used): %" PRIu32 " %s",
                   JSON::Value(mySeg.keyNo).asString().c_str(), HTTP::logTarget(target.getUrl()).c_str(),
                   uplTime / 1000.0, elapsedMs,
                   deadlineMs, upper.getStatusCode(), upper.getStatusText().c_str());
          if (Mist::livepeerSegmentBudgetSpent(nowMs, segFirstSendMs, segBodySentMs, deadlineMs)) {
            uint32_t misses = consecutiveBudgetMisses.fetch_add(1, std::memory_order_relaxed) + 1;
            Mist::LivepeerBudgetMissStep missStep = Mist::livepeerBudgetMissStep(Mist::opt, Util::streamName, misses);
            if (missStep == Mist::LivepeerBudgetMissStep::Fallback) {
              double minSpeed = Mist::livepeerBudgetMinSpeed(Mist::opt);
              if (minSpeed > 0) {
                procExit.log(ER_FORMAT_SPECIFIC, 2,
                             "Livepeer gateway had no result for segment %s within its %" PRIu64 " ms budget (%" PRIu32
                             " consecutive): the time the job's minimum speed of %.2fx allows",
                             JSON::Value(mySeg.keyNo).asString().c_str(), deadlineMs, misses, minSpeed);
              } else {
                procExit.log(ER_FORMAT_SPECIFIC, 2,
                             "Livepeer gateway had no result for segment %s within its %" PRIu64 " ms budget (%" PRIu32 " consecutive)",
                             JSON::Value(mySeg.keyNo).asString().c_str(), deadlineMs, misses);
              }
              requestLivepeerStop("segment budget spent without a result");
              return;
            }
            if (missStep == Mist::LivepeerBudgetMissStep::ResendSegment) {
              WARN_MSG("Re-sending seg %s with a new %" PRIu64 " ms budget (%" PRIu32 " consecutive misses)",
                       JSON::Value(mySeg.keyNo).asString().c_str(), deadlineMs, misses);
              segFirstSendMs = 0;
              segBodySentMs = 0;
              continue;
            }
            WARN_MSG("Skipping seg %s: no result within its %" PRIu64 " ms budget (%" PRIu32 " consecutive)",
                     JSON::Value(mySeg.keyNo).asString().c_str(), deadlineMs, misses);
            skipSegment(myNum, mySeg);
            break;
          }
          uint64_t remainingMs = deadlineMs - elapsedMs;
          Util::sleep(remainingMs < 250 ? remainingMs : 250);
          continue;
        } else {
          // Failure due to non-200/422/503 status code
          ++statFailN200;
          WARN_MSG("Failed to upload %zu bytes to %s in %.2f ms: %" PRIu32 " %s", mySeg.data.size(),
                   HTTP::logTarget(target.getUrl()).c_str(), uplTime / 1000.0, upper.getStatusCode(),
                   upper.getStatusText().c_str());
          if (Mist::livepeerFatalUploadStatus(upper.getStatusCode())) {
            procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer upload fatal HTTP status %" PRIu32 " %s",
                         upper.getStatusCode(), upper.getStatusText().c_str());
            requestLivepeerStop("fatal upload HTTP status");
            return;
          }
        }
      } else {
        //other failures and aborted uploads
        if (!conf.is_active && !livepeerSourceEOF.load(std::memory_order_acquire)) { return; } // Exit early on shutdown
        uplTime = Util::getMicros(uplTime);
        statTotalExternalUs.fetch_add(uplTime, std::memory_order_relaxed);
        ++statFailTimeout;
        WARN_MSG("Failed to upload %zu bytes to %s in %.2f ms", mySeg.data.size(),
                 HTTP::logTarget(target.getUrl()).c_str(), uplTime / 1000.0);
      }
      //Error handling
      attempts++;
      Util::sleep(100);//Rate-limit retries
      if (attempts > 4){
        procExit.log(ER_FORMAT_SPECIFIC, 2, "too many upload failures");
        requestLivepeerStop("too many upload failures");
        return;
      }
      // We finished writing the request body but got no response in time (the
      // gateway is likely still transcoding). Do NOT switch broadcasters: re-POST
      // the same segment to the SAME gateway, which dedups by (seq, payload hash)
      // and joins the in-flight transcode rather than starting a duplicate.
      // Switching here would spawn a duplicate transcode on another orchestrator
      // and poison state — the original prod failure mode. Only a send/connect
      // failure (request body never fully sent) switches.
      if (Mist::livepeerShouldRetryCurrentBroadcaster(postOk, upper.requestWasSent())) {
        WARN_MSG("Upload of seg %s accepted but response timed out; retrying same broadcaster",
                 JSON::Value(mySeg.keyNo).asString().c_str());
        continue;
      }
      bool switchSuccess = false;
      {
        std::lock_guard<std::mutex> guard(broadcasterMutex);
        failedHere.insert(segAddr);
        Mist::LivepeerSwitchOutcome outcome =
          Mist::livepeerSwitchBroadcaster(Mist::currBroadAddr, segAddr, failedHere, Mist::broadcasterAddresses(), rand());
        if (!Mist::currBroadAddr.size()){
          FAIL_MSG("Cannot switch to new broadcaster: none available");
          procExit.log(ER_FORMAT_SPECIFIC, 2, "no Livepeer broadcasters available");
          requestLivepeerStop("no broadcasters available");
          return;
        }
        if (outcome == Mist::LivepeerSwitchOutcome::Switched) {
          cookie.clear();
          ++statSwitches;
          WARN_MSG("Switched to new broadcaster: %s", Mist::currBroadAddr.c_str());
        } else if (outcome == Mist::LivepeerSwitchOutcome::AlreadySwitched) {
          INFO_MSG("Seg %s follows the concurrent switch from %s to %s", JSON::Value(mySeg.keyNo).asString().c_str(),
                   segAddr.c_str(), Mist::currBroadAddr.c_str());
        } else {
          WARN_MSG("Cannot switch broadcaster for seg %s; every available broadcaster failed it",
                   JSON::Value(mySeg.keyNo).asString().c_str());
        }
        if (outcome != Mist::LivepeerSwitchOutcome::NoAlternative) {
          switchSuccess = true;
          segAddr = Mist::currBroadAddr;
        }
      }
      if (!switchSuccess && was422){
        // No other broadcaster to try the rejected segment on.
        if (rejectSegment(myNum, mySeg, prevURL, "N/A")) { return; }
        was422 = false;
        prevURL.clear();
        break;
      }
    } while (!livepeerStopRequested.load(std::memory_order_acquire));
  }
}

int main(int argc, char *argv[]){
  DTSC::trackValidMask = TRACK_VALID_INT_PROCESS;
  Util::Config config(argv[0]);
  Util::Config::binaryType = Util::PROCESS;

  // Initialize SHM early so exit reasons are available even for config errors
  {
    char shmName[NAME_BUFFER_SIZE];
    snprintf(shmName, NAME_BUFFER_SIZE, SHM_PROC_STATE, getpid());
    procStatePage.init(shmName, sizeof(ProcState), true, false);
    ProcState::initPage(procStatePage);
  }

  JSON::Value capa;

  {
    JSON::Value opt;
    opt["arg"] = "string";
    opt["default"] = "-";
    opt["arg_num"] = 1;
    opt["help"] = "JSON configuration, or - (default) to read from stdin";
    config.addOption("configuration", opt);
    opt.null();
    opt["long"] = "json";
    opt["short"] = "j";
    opt["help"] = "Output connector info in JSON format, then exit.";
    opt["value"].append(false);
    config.addOption("json", opt);
    opt.null();
    opt["long"] = "kickoff";
    opt["short"] = "K";
    opt["help"] = "Kick off source if not already active";
    opt["value"].append(false);
    config.addOption("kickoff", opt);
    Mist::addDescribeOutputsOption(config);
  }

  capa["codecs"][0u][0u].append("H264");

  if (!(config.parseArgs(argc, argv))) {
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Failed to parse command-line arguments");
    return procExit.flush(procStatePage);
  }
  if (config.getBool("json")){

    capa["name"] = "Livepeer";
    capa["hrn"] = "Encoder: Livepeer network encoding";
    capa["desc"] = "Use livepeer to transcode video.";
    addGenericProcessOptions(capa);
    {
      JSON::Value & genopts = capa["optional"]["general_process_options"]["options"];

      genopts["source_track"]["name"] = "Video input selection";
      genopts["source_track"]["help"] =
        "Track selector(s) of the video portion of the source stream. Defaults to highest bit rate video track.";
      genopts["source_track"]["type"] = "track_selector_parameter";
      genopts["source_track"]["default"] = "maxbps";
      genopts["source_track"]["sort"] = "a";

      genopts["audio_select"]["name"] = "Audio streams";
      genopts["audio_select"]["help"] = "Track selector(s) for the audio portion of the source stream. Defaults to "
                                        "'none' so no audio is passed at all.";
      genopts["audio_select"]["type"] = "track_selector_parameter";
      genopts["audio_select"]["default"] = "none";

      genopts["sink"]["name"] = "Target stream";
      genopts["sink"]["help"] =
        "What stream the encoded track should be added to. Defaults to source stream. May contain variables.";
      genopts["sink"]["type"] = "string";
      genopts["sink"]["validate"][0u] = "streamname_with_wildcard_and_variables";
      genopts["sink"]["sort"] = "b";
      genopts["sink"]["display"] = "always";

      genopts["source_mask"]["name"] = "Source track mask";
      genopts["source_mask"]["help"] = "What internal processes should have access to the source track(s)";
      genopts["source_mask"]["type"] = "select";
      genopts["source_mask"]["select"][0u][0u] = 255;
      genopts["source_mask"]["select"][0u][1u] = "Everything";
      genopts["source_mask"]["select"][1u][0u] = 4;
      genopts["source_mask"]["select"][1u][1u] = "Processing tasks (not viewers, not pushes)";
      genopts["source_mask"]["select"][2u][0u] = 6;
      genopts["source_mask"]["select"][2u][1u] = "Processing and pushing tasks (not viewers)";
      genopts["source_mask"]["select"][3u][0u] = 5;
      genopts["source_mask"]["select"][3u][1u] = "Processing and viewer tasks (not pushes)";
      genopts["source_mask"]["default"] = "Keep original value";
      genopts["source_mask"]["sort"] = "c";
      genopts["source_mask"]["display"] = "hidden";

      genopts["target_mask"]["name"] = "Output track mask";
      genopts["target_mask"]["help"] = "What internal processes should have access to the output track(s)";
      genopts["target_mask"]["type"] = "select";
      genopts["target_mask"]["select"][0u][0u] = 255;
      genopts["target_mask"]["select"][0u][1u] = "Everything";
      genopts["target_mask"]["select"][1u][0u] = 1;
      genopts["target_mask"]["select"][1u][1u] = "Viewer tasks (not processing, not pushes)";
      genopts["target_mask"]["select"][2u][0u] = 2;
      genopts["target_mask"]["select"][2u][1u] = "Pushing tasks (not processing, not viewers)";
      genopts["target_mask"]["select"][3u][0u] = 4;
      genopts["target_mask"]["select"][3u][1u] = "Processing tasks (not pushes, not viewers)";
      genopts["target_mask"]["select"][4u][0u] = 3;
      genopts["target_mask"]["select"][4u][1u] = "Viewer and pushing tasks (not processing)";
      genopts["target_mask"]["select"][5u][0u] = 5;
      genopts["target_mask"]["select"][5u][1u] = "Viewer and processing tasks (not pushes)";
      genopts["target_mask"]["select"][6u][0u] = 6;
      genopts["target_mask"]["select"][6u][1u] = "Pushing and processing tasks (not viewers)";
      genopts["target_mask"]["select"][7u][0u] = 0;
      genopts["target_mask"]["select"][7u][1u] = "Nothing";
      genopts["target_mask"]["default"] = "Keep original value";
      genopts["target_mask"]["sort"] = "d";
      genopts["target_mask"]["display"] = "hidden";

      genopts["exit_unmask"]["name"] = "Undo masks on process exit/fail";
      genopts["exit_unmask"]["help"] = "If/when the process exits or fails, the masks for input tracks will be reset "
                                       "to defaults. (NOT to previous value, but to defaults!)";
      genopts["exit_unmask"]["default"] = false;
      genopts["exit_unmask"]["sort"] = "e";
      genopts["exit_unmask"]["display"] = "hidden";
    }

    capa["required"]["access_token"]["name"] = "Access token";
    capa["required"]["access_token"]["help"] = "Your livepeer access token";
    capa["required"]["access_token"]["type"] = "string";
    capa["required"]["access_token"]["display"] = "always";

    capa["required"]["target_profiles"]["name"] = "Profiles";
    capa["required"]["target_profiles"]["type"] = "sublist";
    capa["required"]["target_profiles"]["itemLabel"] = "profile";
    capa["required"]["target_profiles"]["help"] = "Tracks to transcode the source into";
    capa["required"]["target_profiles"]["sort"] = "n";
    capa["required"]["target_profiles"]["display"] = "always";
    {
      JSON::Value &grp = capa["required"]["target_profiles"]["required"];
      grp["name"]["name"] = "Name";
      grp["name"]["help"] = "Name for the profile. Must be unique within this transcode.";
      grp["name"]["type"] = "str";
      grp["name"]["sort"] = 0;
      grp["bitrate"]["name"] = "Bitrate";
      grp["bitrate"]["help"] = "Target bit rate of the output";
      grp["bitrate"]["type"] = "int";
      grp["bitrate"]["sort"] = 1;
      grp["bitrate"]["unit"][0u][0u] = "1";
      grp["bitrate"]["unit"][0u][1u] = "bit/s";
      grp["bitrate"]["unit"][1u][0u] = "1000";
      grp["bitrate"]["unit"][1u][1u] = "kbit/s";
      grp["bitrate"]["unit"][2u][0u] = "1000000";
      grp["bitrate"]["unit"][2u][1u] = "Mbit/s";
    }{
      JSON::Value & grp = capa["required"]["target_profiles"]["sublist"];
      grp["width"]["name"] = "Width";
      grp["width"]["help"] = "Width in pixels of the output. Defaults to match aspect with height, or source width if both are default.";
      grp["width"]["unit"] = "px";
      grp["width"]["type"] = "int";
      grp["width"]["sort"] = 2;
      grp["height"]["name"] = "Height";
      grp["height"]["help"] = "Height in pixels of the output. Defaults to match aspect with width, or source height if both are default. If only height is given and the source height is greater than the source width, width and height will swap and do what you most likely wanted to do (e.g. follow your config in portrait mode instead of landscape mode).";
      grp["height"]["unit"] = "px";
      grp["height"]["type"] = "int";
      grp["height"]["sort"] = 3;
      grp["fps"]["name"] = "Framerate";
      grp["fps"]["help"] = "Framerate of the output. Zero means to match the input (= the default).";
      grp["fps"]["unit"] = "frames per second";
      grp["fps"]["default"] = 0;
      grp["fps"]["type"] = "int";
      grp["fps"]["sort"] = 4;
      grp["gop"]["name"] = "Keyframe interval / GOP size";
      grp["gop"]["help"] = "Interval of keyframes / duration of GOPs for the transcode. \"0.0\" means to match input (= the default), 'intra' means to send only key frames. Otherwise, fractional seconds between keyframes.";
      grp["gop"]["unit"] = "seconds";
      grp["gop"]["default"] = "0.0";
      grp["gop"]["type"] = "str";
      grp["gop"]["sort"] = 5;

      grp["profile"]["name"] = "H264 Profile";
      grp["profile"]["help"] = "Profile to use. Defaults to \"High\".";
      grp["profile"]["type"] = "select";
      grp["profile"]["select"][0u][0u] = "H264High";
      grp["profile"]["select"][0u][1u] = "High";
      grp["profile"]["select"][1u][0u] = "H264Baseline";
      grp["profile"]["select"][1u][1u] = "Baseline";
      grp["profile"]["select"][2u][0u] = "H264Main";
      grp["profile"]["select"][2u][1u] = "Main";
      grp["profile"]["select"][3u][0u] = "H264ConstrainedHigh";
      grp["profile"]["select"][3u][1u] = "High, without b-frames";
      grp["profile"]["default"] = "H264High";

      grp["track_inhibit"]["name"] = "Track inhibitor(s)";
      grp["track_inhibit"]["help"] =
          "What tracks to use as inhibitors. If this track selector is able to select a track, the profile is not used. Only verified on initial boot of the process and then never again. Defaults to none.";
      grp["track_inhibit"]["type"] = "string";
      grp["track_inhibit"]["validate"][0u] = "track_selector";
      grp["track_inhibit"]["default"] = "audio=none&video=none&subtitle=none";

      grp["track_retain"]["name"] = "Track retainer";
      grp["track_retain"]["help"] =
        "Video track selector for an original track that already is this profile's rendition. If it selects an "
        "original track, the profile is not used; of several, the one whose bitrate is closest to the profile "
        "bitrate counts. Only verified on initial boot of the process. Defaults to none.";
      grp["track_retain"]["type"] = "string";
      grp["track_retain"]["validate"][0u] = "track_selector";
    }

    capa["optional"]["leastlive"]["name"] = "Start in the past";
    capa["optional"]["leastlive"]["help"] =
      "Start the transcode as far back in the past as possible, instead of at the most-live point of the stream.";
    capa["optional"]["leastlive"]["type"] = "bool";
    capa["optional"]["leastlive"]["default"] = false;

    capa["optional"]["min_viewers"]["name"] = "Minimum viewers";
    capa["optional"]["min_viewers"]["help"] =
      "Transcode will only be active while this many viewers are watching the stream.";
    capa["optional"]["min_viewers"]["type"] = "int";
    capa["optional"]["min_viewers"]["default"] = 0;

    capa["optional"]["custom_url"]["name"] = "Custom API URL";
    capa["optional"]["custom_url"]["help"] = "Alternative API URL path";
    capa["optional"]["custom_url"]["type"] = "string";
    capa["optional"]["custom_url"]["default"] = "https://livepeer.live/api";

    capa["optional"]["hardcoded_broadcasters"]["name"] = "Hardcoded broadcasters";
    capa["optional"]["hardcoded_broadcasters"]["help"] =
      "Use hardcoded broadcasters, rather than using Livepeer's gateway.";
    capa["optional"]["hardcoded_broadcasters"]["type"] = "string"; // TODO change to "inputlist" when this process supports it

    capa["ainfo"]["lp_id"]["name"] = "Livepeer transcode ID";
    capa["ainfo"]["lp_id"]["display"] = "hidden";
    capa["ainfo"]["switches"]["name"] = "Broadcaster switches since start";
    capa["ainfo"]["switches"]["display"] = "hidden";
    capa["ainfo"]["fail_non200"]["name"] = "Failures due to non-200 response codes";
    capa["ainfo"]["fail_non200"]["display"] = "hidden";
    capa["ainfo"]["fail_timeout"]["name"] = "Failures due to timeout";
    capa["ainfo"]["fail_timeout"]["display"] = "hidden";
    capa["ainfo"]["fail_parse"]["name"] = "Failures due to parse errors in TS response data";
    capa["ainfo"]["fail_parse"]["display"] = "hidden";
    capa["ainfo"]["fail_other"]["name"] = "Failures due to other reasons";
    capa["ainfo"]["fail_other"]["display"] = "hidden";
    capa["ainfo"]["bc"]["name"] = "Currently used broadcaster";
    capa["ainfo"]["bc"]["display"] = "hidden";
    capa["ainfo"]["sinkTime"]["name"] = "Sink timestamp";
    capa["ainfo"]["sinkTime"]["display"] = "hidden";
    capa["ainfo"]["sourceTime"]["name"] = "Source timestamp";
    capa["ainfo"]["sourceTime"]["display"] = "hidden";
    capa["ainfo"]["percent_done"]["name"] = "Percentage for VoD transcodes";
    capa["ainfo"]["percent_done"]["display"] = "hidden";

    applyDisplayDefaultsToCapabilities(capa);
    std::cout << capa.toString() << std::endl;
    return -1;
  }

  Util::redirectLogsIfNeeded();

  // read configuration
  if (config.getString("configuration") != "-"){
    Mist::opt = JSON::fromString(config.getString("configuration"));
    DTSC::outputKeyScope = DTSC::processIdentity(config.getString("configuration"));
  } else {
    std::string json, line;
    INFO_MSG("Reading configuration from standard input");
    while (std::getline(std::cin, line)) { json.append(line); }
    Mist::opt = JSON::fromString(json.c_str());
  }

  // check config for generic options
  srand(getpid());
  // Check generic configuration variables
  if (!Mist::opt.isMember("source") || !Mist::opt["source"] || !Mist::opt["source"].isString()){
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Missing or blank source in config");
    return procExit.flush(procStatePage);
  }

  if (!Mist::opt.isMember("sink") || !Mist::opt["sink"] || !Mist::opt["sink"].isString()){
    INFO_MSG("No sink explicitly set, using source as sink");
  }
  if (Mist::describeOrDeclare(config, processDeclaration())) { return 0; }
  ProcState::publishStartup(procStatePage, 8.0, PRC_RESOURCE_EXTERNAL);
  if (!Mist::opt.isMember("custom_url") || !Mist::opt["custom_url"] || !Mist::opt["custom_url"].isString()){
    api_url = "https://livepeer.live/api";
  }else{
    api_url = Mist::opt["custom_url"].asStringRef();
  }


  {
    //Ensure stream name is set in all threads
    std::string streamName = Mist::opt["sink"].asString();
    if (!streamName.size()){streamName = Mist::opt["source"].asString();}
    Util::streamVariables(streamName, Mist::opt["source"].asString());
    livepeerThreadStreamName = Mist::opt["source"].asString() + "→" + streamName;
    Util::setStreamName(livepeerThreadStreamName);
  }

#ifdef SSL
  psa_status_t psaStatus = psa_crypto_init();
  if (psaStatus != PSA_SUCCESS) {
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Failed to initialize PSA crypto before Livepeer upload threads");
    FAIL_MSG("Failed to initialize PSA crypto before Livepeer upload threads: %d", (int)psaStatus);
    return procExit.flush(procStatePage);
  }
#endif

  const std::string & srcStrm = Mist::opt["source"].asStringRef();
  if (config.getBool("kickoff")){
    if (!Util::startInput(srcStrm, "")){
      procExit.log(ER_READ_START_FAILURE, 1, "Could not start source stream");
      return procExit.flush(procStatePage);
    }
    uint8_t streamStat = Util::getStreamStatus(srcStrm);
    size_t sleeps = 0;
    while (++sleeps < 2400 && streamStat != STRMSTAT_OFF && streamStat != STRMSTAT_OFFLINE && streamStat != STRMSTAT_READY) {
      if (sleeps >= 16 && (sleeps % 4) == 0){
        INFO_MSG("Waiting for stream to boot... (" PRETTY_PRINT_TIME " / " PRETTY_PRINT_TIME ")", PRETTY_ARG_TIME(sleeps/4), PRETTY_ARG_TIME(2400/4));
      }
      Util::sleep(250);
      streamStat = Util::getStreamStatus(srcStrm);
    }
    if (streamStat != STRMSTAT_READY){
      procExit.log(ER_READ_START_FAILURE, 1, "Source stream not available after kickoff");
      return procExit.flush(procStatePage);
    }
  }

  //connect to source metadata
  DTSC::Meta M(srcStrm, false);

  //find source video track
  std::map<std::string, std::string> targetParams;
  targetParams["video"] = "maxbps";
  JSON::Value sourceCapa;
  sourceCapa["name"] = "Livepeer";
  sourceCapa["codecs"][0u][0u].append("+H264");
  sourceCapa["codecs"][0u][0u].append("+HEVC");
  if (Mist::opt.isMember("source_track") && Mist::opt["source_track"].isString() && Mist::opt["source_track"]){
    targetParams["video"] = Mist::opt["source_track"].asStringRef();
  }
  targetParams["video"] = Util::transcodeSourceSelector(targetParams["video"]);
  size_t sourceIdx = INVALID_TRACK_ID;
  size_t sleeps = 0;
  while (++sleeps < 60 && (sourceIdx == INVALID_TRACK_ID || !M.getWidth(sourceIdx) || !M.getHeight(sourceIdx))){
    M.reloadReplacedPagesIfNeeded();
    std::set<size_t> vidTrack = Util::wouldSelect(M, targetParams, sourceCapa);
    std::set<size_t> pendingVideo;
    if (vidTrack.empty()) {
      // Metadata can precede the first packet. Do not let a preview or an unsupported
      // track force local fallback while the selected transport codec is starting.
      for (const size_t track : M.getValidTracks()) {
        const std::string codec = M.getCodec(track);
        if (M.getType(track) == "video" && (codec == "H264" || codec == "HEVC") && M.getEncryption(track).empty()) {
          pendingVideo.insert(track);
        }
      }
      const std::set<size_t> selected = Util::pickTracks(M, pendingVideo, "video", targetParams["video"]);
      for (std::set<size_t>::iterator it = pendingVideo.begin(); it != pendingVideo.end();) {
        if (!selected.count(*it)) {
          pendingVideo.erase(it++);
        } else {
          ++it;
        }
      }
    }
    if (vidTrack.empty() && pendingVideo.empty()) {
      // Match the sender first. Broaden only to explain a source it cannot carry.
      JSON::Value selectionCapa = sourceCapa;
      selectionCapa.removeMember("codecs");
      const std::set<size_t> validTracks = M.getValidTracks();
      for (std::set<size_t>::const_iterator it = validTracks.begin(); it != validTracks.end(); ++it) {
        if (M.getType(*it) == "video") { selectionCapa["codecs"][0u][0u].append("+" + M.getCodec(*it)); }
      }
      vidTrack = Util::wouldSelect(M, targetParams, selectionCapa);
    }
    sourceIdx = vidTrack.size() ? (*(vidTrack.begin())) : INVALID_TRACK_ID;
    if (sourceIdx == INVALID_TRACK_ID || !M.getWidth(sourceIdx) || !M.getHeight(sourceIdx)){
      Util::sleep(250);
    }
  }
  if (sourceIdx == INVALID_TRACK_ID || !M.getWidth(sourceIdx) || !M.getHeight(sourceIdx)){
    procExit.log(ER_SOURCE_CODEC_UNSUPPORTED, 2, "No usable H264 or HEVC video arrived during startup; local AV must handle this source");
    return procExit.flush(procStatePage);
  }

  if (M.getRotation(sourceIdx) || M.getMirror(sourceIdx)) {
    procExit.log(ER_SOURCE_ROTATED, 2, "Source requires %u degree display rotation or reflection; local AV must rotate or reflect it",
                 (unsigned int)M.getRotation(sourceIdx));
    return procExit.flush(procStatePage);
  }
  const std::string sourceCodec = M.getCodec(sourceIdx);
  if (sourceCodec != "H264" && sourceCodec != "HEVC") {
    procExit.log(ER_SOURCE_CODEC_UNSUPPORTED, 2,
                 "SOURCE_CODEC_UNSUPPORTED: Livepeer transport cannot carry %s; local AV must decode this source",
                 sourceCodec.c_str());
    return procExit.flush(procStatePage);
  }

  // The buffer decided once which profiles its renditions or source rule out (see
  // RenditionDecision in src/process_graph.h); a run it did not start decides here.
  const char *droppedEnv = getenv("MIST_RENDITION_DROPPED");
  const bool bufferDecided = droppedEnv != 0;
  const std::set<std::string> dropped = Mist::livepeerDroppedOutputs(droppedEnv ? droppedEnv : "");

  //build transcode request
  JSON::Value pl;
  pl["name"] = Mist::opt["source"];
  pl["profiles"] = Mist::opt["target_profiles"];
  // Profiles that survive their track inhibitor; built separately so the loop never removes while iterating.
  JSON::Value keptProfiles;
  keptProfiles.append(JSON::Value());
  keptProfiles.shrink(0);
  jsonForEach(pl["profiles"], prof){
    if (!prof->isMember("gop")){(*prof)["gop"] = "0.0";}
    Mist::livepeerApplyProfileFps(*prof, M.getFpks(sourceIdx));
    if (!prof->isMember("profile")){(*prof)["profile"] = "H264High";}
    if ((!prof->isMember("height") || !(*prof)["height"].asInt()) && (!prof->isMember("width") || !(*prof)["width"].asInt())){
      //no width and no height
      (*prof)["width"] = M.getWidth(sourceIdx);
      (*prof)["height"] = M.getHeight(sourceIdx);
    }
    if (!prof->isMember("width") || !(*prof)["width"].asInt()){
      //no width, but we have height
      //first, check if our source is in portrait mode, if so, we assume they meant width instead of height
      if (M.getWidth(sourceIdx) < M.getHeight(sourceIdx)){
        //portrait mode
        uint32_t heightSetting = (*prof)["height"].asInt();
        (*prof)["width"] = heightSetting;
        (*prof)["height"] = evenScaledDimension(M.getHeight(sourceIdx), heightSetting, M.getWidth(sourceIdx));
      }else{
        //landscape mode
        uint32_t heightSetting = (*prof)["height"].asInt();
        (*prof)["width"] = evenScaledDimension(M.getWidth(sourceIdx), heightSetting, M.getHeight(sourceIdx));
      }
    }
    if (!prof->isMember("height") || !(*prof)["height"].asInt()){
      //no height, but we have width
      //No portrait/landscape check, as per documentation
      uint32_t widthSetting = (*prof)["width"].asInt();
      (*prof)["height"] = evenScaledDimension(M.getHeight(sourceIdx), widthSetting, M.getWidth(sourceIdx));
    }

    const std::string profileName = prof->isMember("name") ? (*prof)["name"].asString() : prof->toString();
    if (bufferDecided) {
      if (dropped.count((*prof)["name"].asString())) {
        INFO_MSG("Removing profile the processing graph dropped: %s", profileName.c_str());
        continue;
      }
      prof->removeMember("track_retain");
      prof->removeMember("track_inhibit");
    }
    if (prof->isMember("track_retain")) {
      // An original track that satisfies the profile already is its rendition.
      const size_t retained = Util::retainedTrack(M, (*prof)["track_retain"].asString(), (*prof)["bitrate"].asInt());
      if (retained != INVALID_TRACK_ID) {
        INFO_MSG("Removing profile because original track %zu is its rendition: %s", retained, profileName.c_str());
        continue;
      }
      prof->removeMember("track_retain");
    }
    if (prof->isMember("track_inhibit")){
      // Only the transcode source decides: other originals, renditions, previews and meta tracks
      // never inhibit a profile.
      if (Util::inhibitorMatchesSource(M, (*prof)["track_inhibit"].asStringRef(), sourceIdx)) {
        if (prof->isMember("name")){
          INFO_MSG("Removing profile because track inhibitor matches: %s", (*prof)["name"].asStringRef().c_str());
        }else{
          INFO_MSG("Removing profile because track inhibitor matches: %s", prof->toString().c_str());
        }
        continue;
      }
      prof->removeMember("track_inhibit");
    }
    INFO_MSG("Profile parsed: %s", prof->toString().c_str());
    keptProfiles.append(*prof);
  }
  pl["profiles"] = keptProfiles;
  Mist::opt["target_profiles"] = pl["profiles"];
  if (!keptProfiles.size()) {
    INFO_MSG("Every profile is retained by an original track or inhibited by the source; nothing to transcode");
    return 0;
  }

  //Connect to livepeer API
  HTTP::Downloader dl;
  if (!Mist::opt.isMember("access_token") || !Mist::opt["access_token"] || !Mist::opt["access_token"].isString()) {
    dl.setHeader("Authorization", "Bearer " + Mist::opt["access_token"].asStringRef());
  }

  if (Mist::opt.isMember("hardcoded_broadcasters") && Mist::opt["hardcoded_broadcasters"] &&
      Mist::opt["hardcoded_broadcasters"].isString()) {
    const std::string & hcbc = Mist::opt["hardcoded_broadcasters"].asStringRef();
    // Detect array
    if (hcbc.size() && hcbc[0] == '[') {
      Mist::lpBroad = JSON::fromString(hcbc);
      // If an array element is a string, assume it's the address field only
      jsonForEach (Mist::lpBroad, it) {
        if (it->isString()) {
          std::string tmp = it->asStringRef();
          (*it)["address"] = tmp;
        }
      }
    }
    // If the first letter is H, assume it's a single broadcaster's address field.
    if (hcbc.size() && hcbc[0] == 'h') {
      Mist::lpBroad.null();
      Mist::lpBroad[0u]["address"] = hcbc;
    }
  } else {
    // Get broadcaster list, pick first valid address
    if (!dl.get(HTTP::URL(api_url + "/broadcaster"))) {
      procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer API rejected broadcaster list request");
      return procExit.flush(procStatePage);
    }
    Mist::lpBroad = JSON::fromString(dl.data());
  }
  if (!Mist::lpBroad || !Mist::lpBroad.isArray()){
    procExit.log(ER_FORMAT_SPECIFIC, 2, "No Livepeer broadcasters available (invalid response)");
    return procExit.flush(procStatePage);
  }
  Mist::livepeerSwitchBroadcaster(Mist::currBroadAddr, "", std::set<std::string>(), Mist::broadcasterAddresses(), rand());
  if (!Mist::currBroadAddr.size()){
    procExit.log(ER_FORMAT_SPECIFIC, 2, "No Livepeer broadcasters available (empty list)");
    return procExit.flush(procStatePage);
  }
  INFO_MSG("Using broadcaster: %s", Mist::currBroadAddr.c_str());
  if (Mist::opt.isMember("access_token") && Mist::opt["access_token"] && Mist::opt["access_token"].isString()) {
    // send transcode request
    dl.setHeader("Content-Type", "application/json");
    dl.setHeader("Authorization", "Bearer " + Mist::opt["access_token"].asStringRef());
    if (!dl.post(HTTP::URL(api_url + "/stream"), pl.toString())) {
      procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer API rejected encode request");
      return procExit.flush(procStatePage);
    }
    Mist::lpEnc = JSON::fromString(dl.data());
    if (!Mist::lpEnc) {
      procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer API did not respond with JSON");
      return procExit.flush(procStatePage);
    }
    if (!Mist::lpEnc.isMember("id")) {
      procExit.log(ER_FORMAT_SPECIFIC, 2, "Livepeer API response missing stream ID");
      return procExit.flush(procStatePage);
    }
    Mist::lpID = Mist::lpEnc["id"].asStringRef();
  } else {
    // We don't want to use the same manifest ids for multiple proceses on the same stream
    // name, so we append a random string to the upload URL.
    Mist::lpID = Mist::opt["source"].asStringRef() + "-" + Util::getRandomAlphanumeric(8);
  }

  INFO_MSG("Livepeer transcode ID: %s", Mist::lpID.c_str());
  uint64_t lastProcUpdate = Util::bootSecs();
  pStat["proc_status_update"]["id"] = getpid();
  pStat["proc_status_update"]["proc"] = "Livepeer";
  pData["ainfo"]["lp_id"] = Mist::lpID;
  uint64_t startTime = Util::bootSecs();

  //Here be threads.

  //Source thread, from Mist to LP.
  std::thread source(sourceThread);
  while (!conf.is_active && Util::bootSecs() < lastProcUpdate + 5){Util::sleep(50);}
  if (!conf.is_active){WARN_MSG("Timeout waiting for source thread to boot!");}
  lastProcUpdate = Util::bootSecs();

  //Sink thread, from LP to Mist
  std::thread sink(sinkThread);
  while (!co.is_active && Util::bootSecs() < lastProcUpdate + 5){Util::sleep(50);}
  if (!co.is_active){WARN_MSG("Timeout waiting for sink thread to boot!");}
  lastProcUpdate = Util::bootSecs();

  // These threads upload prepared segments
  std::thread uploader0(uploadThread, 0);
  std::thread uploader1(uploadThread, 1);

  // Previous-window snapshots for pressure derivation.
  uint64_t prevTotalFails = 0;
  uint64_t prevSourceMsForRate = statSourceMs.load(std::memory_order_relaxed);
  uint64_t prevSinkMsForRate = statSinkMs.load(std::memory_order_relaxed);
  uint64_t prevRateUpdateMs = Util::bootMS();
  uint32_t capacitySamples = 0;
  while (!livepeerStopRequested.load(std::memory_order_acquire) && (conf.is_active || !Mist::livepeerQueuesDrained())) {
    Util::sleep(200);
    if (lastProcUpdate + 1 <= Util::bootSecs()) {
      std::lock_guard<std::mutex> guard(statsMutex);
      pData["active_seconds"] = (Util::bootSecs() - startTime);
      pData["ainfo"]["switches"] = statSwitches.load(std::memory_order_relaxed);
      pData["ainfo"]["fail_non200"] = statFailN200.load();
      pData["ainfo"]["fail_timeout"] = statFailTimeout.load();
      pData["ainfo"]["fail_parse"] = statFailParse.load();
      pData["ainfo"]["fail_other"] = statFailOther.load();
      uint64_t sourceMs = statSourceMs.load(std::memory_order_relaxed);
      uint64_t sinkMs = statSinkMs.load(std::memory_order_relaxed);
      pData["ainfo"]["sourceTime"] = sourceMs;
      pData["ainfo"]["sinkTime"] = sinkMs;
      M.reloadReplacedPagesIfNeeded();
      if (M.getVod()) {
        uint64_t start = M.getFirstms(sourceIdx);
        uint64_t end = M.getLastms(sourceIdx);
        pData["ainfo"]["percent_done"] = 100 * (sinkMs - start) / (end - start);
      }
      {
        std::lock_guard<std::mutex> guard(broadcasterMutex);
        pData["ainfo"]["bc"] = Mist::currBroadAddr;
      }
      Util::sendUDPApi(pStat);

      // Publish ProcState v2: timing + normalized pressure for the rate controller.
      if (procStatePage.mapped && ProcState::isValid(procStatePage)) {
        ProcState *s = (ProcState *)procStatePage.mapped;
        uint64_t nowBootMs = Util::bootMS();

        // Backlog: pre-segments that are written but not yet inserted.
        // Maintained as an atomic counter (incremented by the source thread
        // when filling a slot, decremented by the upload thread on insert /
        // reject); free of the data race the previous flag-scan had.
        uint32_t queueDepth = statQueueDepth.load(std::memory_order_relaxed);
        uint32_t inflight = statActiveUploads.load(std::memory_order_relaxed);
        uint64_t totExtUs = statTotalExternalUs.load(std::memory_order_relaxed);
        uint64_t totWorkUs = statTotalLocalWorkUs.load(std::memory_order_relaxed);
        uint64_t totSrcWaitUs = statTotalSourceWaitUs.load(std::memory_order_relaxed);
        uint64_t totSnkWaitUs = statTotalSinkWaitUs.load(std::memory_order_relaxed);
        uint64_t totalFails = statFailN200.load() + statFailTimeout.load() + statFailParse.load() + statFailOther.load();
        uint32_t retryDelta = (uint32_t)(totalFails - prevTotalFails);
        uint32_t obsSpeed = statLastSegSpeedQ16_16.load(std::memory_order_relaxed);
        uint64_t wallDeltaMs = nowBootMs > prevRateUpdateMs ? nowBootMs - prevRateUpdateMs : 0;
        uint32_t inputSpeed = 0, outputSpeed = 0;
        if (wallDeltaMs && sourceMs > prevSourceMsForRate) {
          inputSpeed = ProcState::speedToQ16((double)(sourceMs - prevSourceMsForRate) / (double)wallDeltaMs);
        }
        if (wallDeltaMs && sinkMs > prevSinkMsForRate) {
          outputSpeed = ProcState::speedToQ16((double)(sinkMs - prevSinkMsForRate) / (double)wallDeltaMs);
        }

        // Only retry/queue_full are hard signals. Normal external capacity is
        // expressed through the measured recommendation below, so InputBuffer
        // does not need any Livepeer-specific throughput logic.
        uint8_t reason = PRC_REASON_UNKNOWN;
        uint16_t pressureQ = 0;
        uint8_t accept = 1;
        if (retryDelta > 0) {
          reason = PRC_REASON_RETRY;
          double p = 0.25 * (double)retryDelta;
          if (p > 1.0) p = 1.0;
          pressureQ = (uint16_t)(p * 65535.0);
          accept = 0;
        } else if (queueDepth >= PRESEG_COUNT) {
          reason = PRC_REASON_QUEUE_FULL;
          pressureQ = 60000; // ~0.92
          accept = 0;
        }

        s->beginPublish();
        s->totalWork = totWorkUs;
        s->totalSourceWait = totSrcWaitUs;
        s->totalSinkWait = totSnkWaitUs;
        s->totalExternalWait = totExtUs;
        s->frameCount = 0; // proc-defined; segments are not frames
        s->lastUpdateMs = nowBootMs;
        s->observedSpeedQ16_16 = obsSpeed;
        s->inputSpeedQ16_16 = inputSpeed;
        s->outputSpeedQ16_16 = outputSpeed;
        if (obsSpeed) {
          ++capacitySamples;
          s->capacitySpeedQ16_16 = obsSpeed;
          s->recommendedFeedQ16_16 = ProcState::speedToQ16(std::max(1.0, ((double)obsSpeed / 65536.0) * 0.85));
          s->flags |= PRC_FLAG_CAPACITY_VALID;
        }
        s->flags &= ~(PRC_FLAG_SOURCE_LIMITED | PRC_FLAG_PROCESSOR_LIMITED);
        if (!queueDepth && !inflight && inputSpeed == 0) { s->flags |= PRC_FLAG_SOURCE_LIMITED; }
        if (pressureQ > (uint16_t)(0.7 * 65535.0)) { s->flags |= PRC_FLAG_PROCESSOR_LIMITED; }
        s->phase = capacitySamples >= 3 ? PRC_PHASE_READY : PRC_PHASE_MEASURING;
        s->confidenceQ0_16 = (uint16_t)std::min((uint32_t)65535, capacitySamples * 65535 / 3);
        s->pressureQ0_16 = pressureQ;
        s->canAcceptMore = accept;
        s->reasonCode = reason;
        s->queueDepth = queueDepth;
        s->inflight = inflight;
        s->retryCount = retryDelta;
        s->primaryResource = PRC_RESOURCE_EXTERNAL;
        s->endPublish();

        prevTotalFails = totalFails;
        prevSourceMsForRate = sourceMs;
        prevSinkMsForRate = sinkMs;
        prevRateUpdateMs = nowBootMs;
      }

      lastProcUpdate = Util::bootSecs();
    }
  }
  INFO_MSG("Clean shutdown; joining threads");

  co.is_active = false;
  conf.is_active = false;

  sink.join();
  source.join();
  uploader0.join();
  uploader1.join();
  if (sessionWarmupThread) {
    sessionWarmupThread->join();
    delete sessionWarmupThread;
    sessionWarmupThread = 0;
  }

  INFO_MSG("Shutdown reason: %s", Util::exitReason);
  return procExit.flush(procStatePage);
}
