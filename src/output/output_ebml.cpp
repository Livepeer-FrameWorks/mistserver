#include "output_ebml.h"

#include "../processing_lifecycle.h"

#include <mist/ebml_socketglue.h>
#include <mist/opus.h>
#include <mist/procs.h>
#include <mist/riff.h>
#include <mist/triggers.h>

#include <sstream>

namespace Mist{
  static bool isRawVideoCodec(const std::string & codec) {
    return codec == "YUYV" || codec == "UYVY" || codec == "NV12" || codec == "I420" || codec == "I422" || codec == "I444";
  }

  OutEBML::OutEBML(Socket::Connection & conn, Util::Config & _cfg, JSON::Value & _capa)
    : HTTPOutput(conn, _cfg, _capa) {
    subtractTime = 0;
    currentClusterTime = 0;
    newClusterTime = 0;
    segmentSize = 0xFFFFFFFFFFFFFFFFull;
    tracksSize = 0;
    infoSize = 0;
    cuesSize = 0;
    seekheadSize = 0;
    seekSize = 0;
    liveFileClusterOpen = false;
    sourceWasLive = false;
    boundedCut = false;
    doctype = "matroska";
    readPos = 0;
    seenTime = false;
    timeOffset = 0;
    if (config->getString("target").size()){
      if (config->getString("target").substr(0, 9) == "mkv-exec:"){
        std::deque<std::string> args;
        Util::shellSplit(config->getString("target").substr(9), args);
        if (!Util::Procs::prepareConfigured(args)) {
          Util::logExitReason(ER_EXEC_FAILURE, "this command is not allowed as a target");
          onFail("This command is not allowed as a target", true);
          return;
        }

        int fin = -1;
        pid_t outProc = Util::Procs::StartPiped(args, &fin, 0, 0);
        myConn.open(fin, -1);
        INFO_MSG("Sending to process %d: %s", outProc, HTTP::logTarget(config->getString("target")).c_str());

        wantRequest = false;
        parseData = true;
        return;
      }
      if (config->getString("target").find(".webm") != std::string::npos){doctype = "webm";}
      initialize();
      // File recordings are initialized and sought by Output::run(), after it
      // has enabled recording mode. Seeking here would interpret recording
      // options as playback options, apply a stale limiter and seek twice.
      if (isFileTarget()) { return; }
      initialSeek();

      std::string timestamps = "zero";
      if (targetParams.count("ts")){timestamps = targetParams["ts"];}
      if (timestamps == "zero"){
        subtractTime = currentTime();
      } else if (timestamps == "keep"){
        subtractTime = 0;
      }else if (M){
        int64_t utcTime = M.packetTimeToUnixMs(currentTime());
        if (utcTime){subtractTime = currentTime() - utcTime;}
      }
      if (M && !liveEBMLMode()) { calcVodSizes(); }
    }
  }

  void OutEBML::init(Util::Config *cfg, JSON::Value & capa) {
    HTTPOutput::init(cfg, capa);
    capa["name"] = "EBML";
    capa["friendly"] = "WebM/MKV over HTTP";
    capa["desc"] = "Pseudostreaming in MKV and WebM (EBML) formats over HTTP";
    capa["url_rel"] = "/$.webm";
    capa["url_match"].append("/$.mkv");
    capa["url_match"].append("/$.webm");
    capa["push_urls"].append("/*.mkv");
    capa["push_urls"].append("/*.webm");
    capa["push_urls"].append("mkv-exec:*");

    capa["codecs"][0u][0u].append("H264");
    capa["codecs"][0u][0u].append("HEVC");
    capa["codecs"][0u][0u].append("VP8");
    capa["codecs"][0u][0u].append("VP9");
    capa["codecs"][0u][0u].append("theora");
    capa["codecs"][0u][0u].append("MPEG2");
    capa["codecs"][0u][0u].append("MPEG4");
    capa["codecs"][0u][0u].append("AV1");
    capa["codecs"][0u][0u].append("JPEG");
    for (const char *codec : {"YUYV", "UYVY", "NV12", "I420", "I422", "I444"}) { capa["codecs"][0u][0u].append(codec); }
    capa["codecs"][0u][1u].append("AAC");
    capa["codecs"][0u][1u].append("FLAC");
    capa["codecs"][0u][1u].append("vorbis");
    capa["codecs"][0u][1u].append("opus");
    capa["codecs"][0u][1u].append("PCM");
    capa["codecs"][0u][1u].append("ALAW");
    capa["codecs"][0u][1u].append("ULAW");
    capa["codecs"][0u][1u].append("MP2");
    capa["codecs"][0u][1u].append("MP3");
    capa["codecs"][0u][1u].append("FLOAT");
    capa["codecs"][0u][1u].append("AC3");
    capa["codecs"][0u][1u].append("EAC-3");
    capa["codecs"][0u][1u].append("DTS");
    capa["codecs"][0u][2u].append("+JSON");
    capa["codecs"][0u][2u].append("+subtitle");

    { // Progressive MKV playback method
      JSON::Value & M = capa["methods"].append();
      M["hrn"] = "MKV progressive";
      M["handler"] = "http";
      M["type"] = "html5/video/webm";
      M["ttff"] = "bytes_or_ms";
      M["ttff_bytes"] = 5 * 1024 * 1024;
      M["ttff_ms"] = 60000;
      M["latency"] = 3000;
      M["bw"].fromString("[0, 0, 10]");
      M["control"] = 5;
      M["stability"] = 5;
      M["cpu_server"] = 6;
      M["permissibility"] = 10;
    }

    { // Browsers only support VP8/VP9/Opus codecs, except Chrome which is more lenient.
      JSON::Value & E = capa["exceptions"];
      JSON::Value chromeOnly(PARSEJSON, R"-([
        ["blacklist", ["Mozilla/"]],
        ["whitelist",["Chrome","Chromium"]],
        ["blacklist",["Edge","OPR/"]],
        ["blacklist",["Android"]]
      ])-");
      E["codec:H264"] = chromeOnly;
      E["codec:HEVC"] = chromeOnly;
      E["codec:theora"] = chromeOnly;
      E["codec:MPEG2"] = chromeOnly;
      E["codec:AAC"] = chromeOnly;
      E["codec:vorbis"] = chromeOnly;
      E["codec:PCM"] = chromeOnly;
      E["codec:ALAW"] = chromeOnly;
      E["codec:ULAW"] = chromeOnly;
      E["codec:MP2"] = chromeOnly;
      E["codec:MP3"] = chromeOnly;
      E["codec:FLOAT"] = chromeOnly;
      E["codec:AC3"] = chromeOnly;
      E["codec:DTS"] = chromeOnly;
    }

    cfg->addStandardPushCapabilities(capa);
    {
      JSON::Value & p = capa["push_parameters"]["ts"];
      p["name"] = "Timestamps";
      p["help"] = "How to transform the timestamps.";
      p["type"] = "select";
      p["select"].fromString(R"-([
        ["unix", "Convert to unix time in milliseconds, or as-is if unknown time"],
        ["zero", "Start the timestamps at zero"],
        ["keep", "Keep timestamps as-is"]
      ])-");
      p["default"] = "unix";
    }

    cfg->addOption("target", R"-({
      "arg_num": 1, "arg": "string", "default": "",
      "help": "Target filename to store EBML file as, or - for stdout."
    })-");
  }

  /// Calculates the size of a Cluster (contents only) and returns it.
  /// Bases the calculation on the currently selected tracks and the given start/end time for the cluster.
  /// The track of the packet being sent counts as well: loading a track's last packet deselects the
  /// track before that packet is sent.
  size_t OutEBML::clusterSize(uint64_t start, uint64_t end, size_t sendingTrack) {
    size_t sendLen = EBML::sizeElemUInt(EBML::EID_TIMECODE, start - subtractTime);
    // In the simple case of start==end, each packet gets its own cluster
    if (start == end || !end) {
      sendLen += M.getCodec(thisIdx) == "subtitle" ? EBML::sizeSubtitleBlock(thisIdx + 1, thisDataLen)
                                                   : EBML::sizeSimpleBlock(thisIdx + 1, thisDataLen);
      return sendLen;
    }
    // In the rest of the cases, we need to loop over all tracks and calculate what we will send
    std::set<size_t> tracks;
    for (const auto & it : userSelect) { tracks.insert(it.first); }
    if (sendingTrack != INVALID_TRACK_ID) { tracks.insert(sendingTrack); }
    for (const size_t track : tracks) {
      DTSC::Keys keys(M.getKeys(track));

      uint32_t firstPart = keys.getFirstPart(keys.getFirstValid());
      uint64_t curMS = keys.getTime(keys.getFirstValid());

      if (M.hasEmbeddedFrames(track)) {
        for (size_t i = keys.getFirstValid(); i < keys.getEndValid(); ++i) {
          curMS = keys.getTime(i);
          if (curMS >= end) { break; }
          if (curMS >= start) {
            sendLen += M.getCodec(track) == "subtitle" ? EBML::sizeSubtitleBlock(track + 1, keys.getSize(i))
                                                       : EBML::sizeSimpleBlock(track + 1, keys.getSize(i));
          }
        }
      } else {
        for (size_t i = keys.getFirstValid(); i < keys.getEndValid(); ++i) {
          if (keys.getTime(i) > start) { break; }
          firstPart = keys.getFirstPart(i);
          curMS = keys.getTime(i);
        }
        DTSC::Parts parts(M, track);
        for (size_t i = firstPart; i < parts.getEndValid(); ++i) {
          if (curMS >= end) { break; }
          if (curMS >= start) {
            sendLen += M.getCodec(track) == "subtitle" ? EBML::sizeSubtitleBlock(track + 1, parts.getSize(i))
                                                       : EBML::sizeSimpleBlock(track + 1, parts.getSize(i));
          }
          curMS += parts.getDuration(i);
        }
      }
    }
    return sendLen;
  }

  /// The time of the first packet of any selected track at or after time, or the largest
  /// possible time if there is none.
  uint64_t OutEBML::firstPacketFrom(uint64_t time) {
    uint64_t first = 0xFFFFFFFFFFFFFFFFull;
    for (const auto & it : userSelect) {
      DTSC::Keys keys(M.getKeys(it.first));
      if (!keys.getValidCount() || M.getLastms(it.first) < time) { continue; }
      size_t key = M.getKeyNumForTime(it.first, time);
      if (key == INVALID_KEY_NUM || key < keys.getFirstValid()) { key = keys.getFirstValid(); }
      if (M.hasEmbeddedFrames(it.first)) {
        for (size_t i = key; i < keys.getEndValid(); ++i) {
          if (keys.getTime(i) >= time) {
            first = std::min(first, keys.getTime(i));
            break;
          }
        }
        continue;
      }
      uint64_t curMS = keys.getTime(key);
      DTSC::Parts parts(M, it.first);
      for (size_t i = keys.getFirstPart(key); i < parts.getEndValid(); ++i) {
        if (curMS >= time) {
          first = std::min(first, curMS);
          break;
        }
        curMS += parts.getDuration(i);
      }
    }
    return first;
  }

  bool OutEBML::liveClusterBoundaryReady(uint64_t clusterEnd, size_t *readyTracks, size_t *totalTracks) {
    if (readyTracks) { *readyTracks = 0; }
    if (totalTracks) { *totalTracks = 0; }
    if (!M || !liveEBMLMode() || !isRecording() || !isFileTarget() || !clusterEnd) { return true; }
    bool processControlledRealtimeEnded = processingControlledRealtimeSelectionEnded();

    meta.reloadReplacedPagesIfNeeded();
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it) {
      const size_t tid = it->first;
      if (!M.trackLoaded(tid) || !M.getValidTracks().count(tid)) { continue; }
      if (totalTracks) { ++(*totalTracks); }

      if (liveClusterTrackReady(clusterEnd, M.getFirstms(tid), M.getNowms(tid), M.getLastms(tid), M.isClaimed(tid),
                                processControlledRealtimeEnded)) {
        if (readyTracks) { ++(*readyTracks); }
        continue;
      }
      return false;
    }
    return true;
  }

  void OutEBML::waitForLiveClusterBoundary(uint64_t clusterEnd) {
    if (liveClusterBoundaryReady(clusterEnd)) { return; }
    uint64_t lastLog = 0;
    while (keepGoing()) {
      size_t readyTracks = 0;
      size_t totalTracks = 0;
      if (liveClusterBoundaryReady(clusterEnd, &readyTracks, &totalTracks)) { return; }
      uint64_t now = Util::bootSecs();
      if (now != lastLog) {
        INFO_MSG("Waiting for EBML cluster boundary %" PRIu64 "ms: %zu/%zu selected tracks ready", clusterEnd, readyTracks, totalTracks);
        lastLog = now;
      }
      stats();
      Util::sleep(50);
    }
  }

  bool OutEBML::selectDefaultTracks() {
    if (doctype != "webm") {
      const bool explicitSubtitles = targetParams.count("subtitle");
      if (!explicitSubtitles) { targetParams["subtitle"] = "none"; }
      const bool changed = Output::selectDefaultTracks();
      if (!explicitSubtitles) { targetParams.erase("subtitle"); }
      return changed;
    }
    const auto requested = targetParams.find("subtitle");
    const bool hadRequest = requested != targetParams.end();
    const std::string value = hadRequest ? requested->second : "";
    const auto metadata = targetParams.find("meta");
    const bool hadMetadata = metadata != targetParams.end();
    const std::string metadataValue = hadMetadata ? metadata->second : "";
    targetParams["subtitle"] = "none";
    // Subtitle tracks have type meta, so an explicit metadata selector must exclude them too.
    if (hadMetadata) { targetParams["meta"] = metadataValue + ",!subtitle"; }
    const bool changed = Output::selectDefaultTracks();
    if (hadMetadata) { targetParams["meta"] = metadataValue; }
    if (hadRequest) {
      targetParams["subtitle"] = value;
    } else {
      targetParams.erase("subtitle");
    }
    return changed;
  }

  void OutEBML::initialSeek(bool dryRun) {
    // A bounded playback limiter makes live metadata appear to be VOD, but
    // it does not make predicted file/cluster byte counts exact.
    if (M && M.getLive()) { sourceWasLive = true; }
    Output::initialSeek(dryRun);
  }

  bool OutEBML::liveEBMLMode() {
    if (!M) { return false; }
    return sourceWasLive || boundedCut || useLiveEbmlLayout(M.getLive(), isRecording(), isFileTarget(), recordingSourceWasLive);
  }

  bool OutEBML::bufferedLiveFileClusters() {
    return liveEBMLMode() && ((isRecording() && isFileTarget()) || targetParams.count("stop"));
  }

  void OutEBML::startLiveFileCluster() {
    liveFileClusterBuffer.clear();
    EBML::appendElemUInt(liveFileClusterBuffer, EBML::EID_TIMECODE, currentClusterTime - subtractTime);
    liveFileClusterOpen = true;
  }

  void OutEBML::flushLiveFileCluster() {
    if (!liveFileClusterOpen) { return; }
    EBML::sendElemHead(myConn, EBML::EID_CLUSTER, liveFileClusterBuffer.size());
    myConn.SendNow(liveFileClusterBuffer);
    liveFileClusterBuffer.clear();
    liveFileClusterOpen = false;
  }

  bool OutEBML::onFinish() {
    if (pushing) {
      parser.finish();
      bufferParsedPackets();
    }
    flushLiveFileCluster();
    return false;
  }

  bool OutEBML::boundedStop(uint64_t & stop) {
    bool bounded = false;
    for (const char *key : {"stop", "recstop"}) {
      if (!strcmp(key, "recstop") && !(isRecording() && isFileTarget())) { continue; }
      const auto it = targetParams.find(key);
      if (it == targetParams.end()) { continue; }
      const int64_t value = atoll(it->second.c_str());
      if (value < 0) { continue; }
      if (!bounded || (uint64_t)value < stop) { stop = value; }
      bounded = true;
    }
    return bounded;
  }

  uint64_t OutEBML::trackStop(size_t track, uint64_t stop) const {
    const auto tail = decodeTails.find(track);
    if (tail == decodeTails.end() || tail->second.minimum >= 0) { return stop; }
    return stop + std::max((uint64_t)-tail->second.minimum, (uint64_t)tail->second.maximum);
  }

  bool OutEBML::reachedPlannedStop() {
    if (!liveEBMLMode()) { return Output::reachedPlannedStop(); }
    uint64_t stop = 0;
    if (!boundedStop(stop)) { return Output::reachedPlannedStop(); }
    uint64_t tailMs = 0;
    for (const auto & track : userSelect) {
      if (M.getType(track.first) != "video") { continue; }
      DTSC::Parts parts(M, track.first);
      auto & tail = decodeTails[track.first];
      if (tail.cursor < parts.getFirstValid() || tail.cursor > parts.getEndValid()) {
        tail.cursor = parts.getFirstValid();
      }
      while (tail.cursor < parts.getEndValid()) {
        const int64_t offset = parts.getOffset(tail.cursor++);
        tail.minimum = std::min(tail.minimum, offset);
        tail.maximum = std::max(tail.maximum, offset);
      }
      tailMs = std::max(tailMs, trackStop(track.first, 0));
    }
    if (!tailMs) { return Output::reachedPlannedStop(); }
    // B-frames presented before the bound can arrive after its decode clock.
    // Extend only video consumption; sendNext keeps other tracks at their bound.
    std::map<std::string, std::string> saved;
    for (const char *key : {"stop", "recstop"}) {
      if (!strcmp(key, "recstop") && !(isRecording() && isFileTarget())) { continue; }
      auto it = targetParams.find(key);
      if (it != targetParams.end() && atoll(it->second.c_str()) >= 0) {
        saved[key] = it->second;
        it->second = std::to_string((uint64_t)atoll(it->second.c_str()) + tailMs);
      }
    }
    const bool ended = Output::reachedPlannedStop();
    for (const auto & entry : saved) { targetParams[entry.first] = entry.second; }
    return ended;
  }

  void OutEBML::sendNext(){
    uint64_t stop = 0;
    if (liveEBMLMode() && boundedStop(stop) && thisTime >= trackStop(thisIdx, stop)) { return; }

    if (myConn.sendLimitReached()) {
      parseData = false;
      return;
    }
    if (isRecording() && isFileTarget() && !declaredTracks.count(thisIdx)) {
      std::stringstream reason;
      reason << "EBML track " << thisIdx << " (" << M.getCodec(thisIdx) << ") was not declared in the recording header; declared:";
      for (const size_t track : declaredTracks) { reason << " " << track; }
      // An EBML header cannot be extended. A processing output that appears
      // after it (a producer replaced mid-job) makes this recording
      // unfinishable, but a fresh attempt would declare the new track: say so
      // with a reason callers can tell apart from a broken recording.
      if (M.getSourceTrack(thisIdx) != INVALID_TRACK_ID && processingControlledRealtime()) {
        Util::logExitReason(ER_PROCESS_TRACKS_CHANGED, "%s", reason.str().c_str());
      }
      onFail(reason.str(), true);
      return;
    }
    if (thisTime >= newClusterTime) {
      if (liveSeek()){return;}
      if (bufferedLiveFileClusters() && liveFileClusterOpen) {
        waitForLiveClusterBoundary(newClusterTime);
        flushLiveFileCluster();
      }
      currentClusterTime = thisTime;
      if (!liveEBMLMode() && !clusterSizes.empty() && clusterSizes.begin()->first <= thisTime) {
        // A VoD file follows the clusters calcVodSizes laid out, which its header sizes and Cues
        // describe: the one this packet falls in, up to the next one.
        std::map<size_t, size_t>::iterator next = clusterSizes.upper_bound(thisTime);
        currentClusterTime = std::prev(next)->first;
        newClusterTime = next == clusterSizes.end() ? 0xFFFFFFFFFFFFFFFFull : next->first;
      } else if (!liveEBMLMode()) {
        // In case of VoD, clusters are aligned with the main track fragments
        // EXCEPT when they are more than 30 seconds long, because clusters are limited to -32 to 32
        // seconds.
        size_t idx = getMainSelectedTrack();
        DTSC::Fragments fragments(M.fragments(idx));
        // Past the main track's last packet, such as in audio that goes on after the video stopped,
        // no fragment holds the time: that is part of the last fragment as well.
        uint32_t fragIndice = M.getFragmentIndexForTime(idx, currentClusterTime);
        if (fragIndice >= fragments.getEndValid()) { fragIndice = fragments.getEndValid() - 1; }
        newClusterTime = M.getTimeForFragmentIndex(idx, fragIndice) + fragments.getDuration(fragIndice);
        // Limit clusters to 30s, and the last fragment should always be 30s, just in case.
        if ((newClusterTime - currentClusterTime > 30000) || (fragIndice == fragments.getEndValid() - 1)){
          newClusterTime = currentClusterTime + 30000;
        }
        EXTREME_MSG("Cluster: %" PRIu64 " - %" PRIu64 " (%" PRIu32 "/%zu) = %zu",
                    currentClusterTime, newClusterTime, fragIndice, fragments.getEndValid(),
                    clusterSize(currentClusterTime, newClusterTime, thisIdx));
      } else {
        // In live, clusters are aligned with the lookAhead time
        newClusterTime = currentClusterTime + needsLookAhead;
        // EXCEPT if there's a keyframe within the lookAhead window, then align to that keyframe
        // instead This makes sure that inlineRestartCapable works as intended
        if (needsLookAhead) {
          uint64_t nxtKTime = nextKeyTime();
          if (nxtKTime && nxtKTime < newClusterTime) { newClusterTime = nxtKTime; }
        } else {
          newClusterTime = 0;
        }
      }
      if (bufferedLiveFileClusters()) {
        startLiveFileCluster();
      } else {
        waitForLiveClusterBoundary(newClusterTime);
        EBML::sendElemHead(myConn, EBML::EID_CLUSTER, clusterSize(currentClusterTime, newClusterTime, thisIdx));
        EBML::sendElemUInt(myConn, EBML::EID_TIMECODE, currentClusterTime - subtractTime);
      }
    }

    bool isKey = (M.getType(thisIdx) != "video") || M.hasEmbeddedFrames(thisIdx) || thisPacket.getFlag("keyframe");
    uint64_t blockTime = thisTime;
    int64_t packetOffset = thisPacket.getInt("offset");
    if (packetOffset < 0 && (uint64_t)(-packetOffset) > blockTime) {
      blockTime = 0;
    } else {
      blockTime += packetOffset;
    }
    // The declared CodecDelay is subtracted on playback, so blocks carry it on top of presentation.
    const auto declared = sentCodecDelays.find(thisIdx);
    blockTime += (declared != sentCodecDelays.end() ? declared->second : trackCodecDelay(thisIdx)) / 1000000;
    if (M.getCodec(thisIdx) == "subtitle") {
      std::string block;
      EBML::appendSubtitleBlock(block, thisData, thisDataLen, thisIdx + 1, blockTime, thisPacket.getInt("duration"), currentClusterTime);
      if (bufferedLiveFileClusters()) {
        liveFileClusterBuffer += block;
      } else {
        myConn.SendNow(block);
      }
    } else if (bufferedLiveFileClusters()) {
      EBML::appendSimpleBlock(liveFileClusterBuffer, thisData, thisDataLen, thisIdx + 1, blockTime, isKey, currentClusterTime);
    } else {
      EBML::sendSimpleBlock(myConn, thisData, thisDataLen, thisIdx + 1, blockTime, isKey, currentClusterTime);
    }
    if (myConn.sendLimitReached()) { parseData = false; }
  }

  /// The Matroska CodecDelay of a track, in nanoseconds: what playback skips of the decoded start.
  /// Opus says it in its header. For other audio it is the priming the source declared, which the
  /// output only has when it starts the track at its very first packet.
  uint64_t OutEBML::trackCodecDelay(size_t idx) {
    if (M.getCodec(idx) == "opus") {
      return M.getInit(idx).size() > 11 ? Opus::getPreSkip(M.getInit(idx).data()) * 1000000 / 48 : 0;
    }
    if (M.getType(idx) != "audio" || !includesFirstPacket(idx)) { return 0; }
    return M.getCodecDelay(idx);
  }

  std::string OutEBML::trackCodecID(size_t idx){
    std::string codec = M.getCodec(idx);
    if (codec == "opus"){return "A_OPUS";}
    if (codec == "H264"){return "V_MPEG4/ISO/AVC";}
    if (codec == "HEVC"){return "V_MPEGH/ISO/HEVC";}
    if (codec == "VP8"){return "V_VP8";}
    if (codec == "VP9"){return "V_VP9";}
    if (codec == "AV1"){return "V_AV1";}
    if (codec == "AAC"){return "A_AAC";}
    if (codec == "vorbis"){return "A_VORBIS";}
    if (codec == "theora"){return "V_THEORA";}
    if (codec == "MPEG2"){return "V_MPEG2";}
    if (codec == "MPEG4") { return "V_MPEG4/ISO/ASP"; }
    if (codec == "subtitle") { return "S_TEXT/UTF8"; }
    if (codec == "JPEG"){return "V_MJPEG";}
    if (codec == "PCM"){return "A_PCM/INT/BIG";}
    if (codec == "MP2"){return "A_MPEG/L2";}
    if (codec == "MP3"){return "A_MPEG/L3";}
    if (codec == "FLAC"){return "A_FLAC";}
    if (codec == "AC3"){return "A_AC3";}
    if (codec == "EAC-3") { return "A_EAC3"; }
    if (codec == "ALAW"){return "A_MS/ACM";}
    if (codec == "ULAW"){return "A_MS/ACM";}
    if (codec == "FLOAT"){return "A_PCM/FLOAT/IEEE";}
    if (codec == "DTS"){return "A_DTS";}
    if (codec == "JSON"){return "M_JSON";}
    if (isRawVideoCodec(codec)) { return "V_UNCOMPRESSED"; }
    return "E_UNKNOWN";
  }

  void OutEBML::bufferParsedPackets() {
    while (parser.fillPacket(M, thisIdx, thisTime, thisPacket)) {
      if (thisIdx == INVALID_TRACK_ID) { continue; }
      if (!userSelect.count(thisIdx)) {
        userSelect[thisIdx].reload(streamName, thisIdx, COMM_STATUS_SOURCE | COMM_STATUS_DONOTTRACK);
      }
      if (!seenTime) {
        if (!M.getBootMsOffset()) {
          meta.setBootMsOffset(Util::bootMS() - thisTime);
        } else {
          timeOffset = (Util::bootMS() - thisTime) - M.getBootMsOffset();
        }
        seenTime = true;
      }
      bufferLivePacket(DTSC::RetimedPacket(thisTime + timeOffset, thisPacket));
    }
  }

  void OutEBML::dataCallback(const char *ptr, size_t size) {
    if (!pushing) { return; }
    readBuffer.append(ptr, size);

    bool readingMinimal = true;
    uint64_t needed = EBML::Element::needBytes(readBuffer, readBuffer.size(), readingMinimal);
    while (readBuffer.size() >= needed) {
      // Make sure TrackEntry types are read whole
      if (readingMinimal &&
          (EBML::Element(readBuffer).getID() == EBML::EID_TRACKENTRY || EBML::Element(readBuffer).getID() == EBML::EID_BLOCKGROUP)) {
        readingMinimal = false;
        needed = EBML::Element::needBytes(readBuffer, readBuffer.size(), readingMinimal);
        continue;
      }

      EBML::Element E(readBuffer, readingMinimal);
      parser.parseElement(E, 0, meta);
      bufferParsedPackets();
      readBuffer.shift(needed);

      readingMinimal = true;
      needed = EBML::Element::needBytes(readBuffer, readBuffer.size(), readingMinimal);
    }
    // The read buffer holds at most 4 GiB; a larger element cannot be received whole.
    if (needed > UINT32_MAX) {
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Matroska element of %" PRIu64 " bytes does not fit the read buffer", needed);
      pushing = false;
      readBuffer.truncate(0);
      myConn.close();
      return;
    }
    stats();
  }

  void OutEBML::preHTTP() {
    if (H.method != "PUT" && H.method != "POST") {
      HTTPOutput::preHTTP();
      return;
    }
    if (urlStreamRaw.size()) { streamName = urlStreamRaw; }
    if (checkStreamKey()) {
      if (!streamName.size()) {
        onFail("Stream key rejected for push");
        return;
      }
    } else {
      if (Triggers::shouldTrigger("PUSH_REWRITE")) {
        std::string payload = Triggers::payload({reqUrl, getConnectedHost(), streamName, capa["name"].asStringRef()});
        std::string newStream = streamName;
        Triggers::doTrigger("PUSH_REWRITE", payload, "", false, newStream);
        if (!newStream.size()) {
          FAIL_MSG("Push from %s rejected - PUSH_REWRITE trigger blanked the URL", getConnectedHost().c_str());
          onFail("Pushing not allowed");
          return;
        } else {
          streamName = newStream;
        }
      }
      if (!allowPush(H.GetVar("password"))) {
        onFail("Pushing not allowed");
        return;
      }
    }
    H.headerOnly = false;
  }

  void OutEBML::sendElemTrackEntry(size_t idx){
    // First calculate the sizes of the TrackEntry and Audio/Video elements.
    size_t sendLen = 0;
    size_t subLen = 0;
    sendLen += EBML::sizeElemUInt(EBML::EID_TRACKNUMBER, idx + 1);
    sendLen += EBML::sizeElemUInt(EBML::EID_TRACKUID, idx + 1);
    sendLen += EBML::sizeElemStr(EBML::EID_CODECID, trackCodecID(idx));
    sendLen += EBML::sizeElemStr(EBML::EID_LANGUAGE, M.getLang(idx).size() ? M.getLang(idx) : "und");
    sendLen += EBML::sizeElemUInt(EBML::EID_FLAGLACING, 0);
    std::string codec = M.getCodec(idx);
    if (codec == "ALAW" || codec == "ULAW"){
      sendLen += EBML::sizeElemStr(EBML::EID_CODECPRIVATE, std::string((size_t)18, '\000'));
    }else{
      if (codec != "subtitle" && M.getInit(idx).size()) {
        sendLen += EBML::sizeElemStr(EBML::EID_CODECPRIVATE, M.getInit(idx));
      }
    }
    const uint64_t codecDelay = trackCodecDelay(idx);
    if (codecDelay) { sendLen += EBML::sizeElemUInt(EBML::EID_CODECDELAY, codecDelay); }
    if (codec == "opus" && M.getInit(idx).size() > 11){
      sendLen += EBML::sizeElemUInt(EBML::EID_SEEKPREROLL, 80000000);
    }
    std::string type = M.getType(idx);
    if (type == "video"){
      sendLen += EBML::sizeElemUInt(EBML::EID_TRACKTYPE, 1);
      subLen += EBML::sizeVideoProjection(M.getRotation(idx), M.getMirror(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_PIXELWIDTH, M.getWidth(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_PIXELHEIGHT, M.getHeight(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_DISPLAYWIDTH, M.getWidth(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_DISPLAYHEIGHT, M.getHeight(idx));
      if (isRawVideoCodec(codec)) { subLen += EBML::sizeElemStr(EBML::EID_UNCOMPRESSEDFOURCC, codec); }
      sendLen += EBML::sizeElemHead(EBML::EID_VIDEO, subLen);
    }
    if (type == "audio"){
      sendLen += EBML::sizeElemUInt(EBML::EID_TRACKTYPE, 2);
      subLen += EBML::sizeElemUInt(EBML::EID_CHANNELS, M.getChannels(idx));
      subLen += EBML::sizeElemDbl(EBML::EID_SAMPLINGFREQUENCY, M.getRate(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_BITDEPTH, M.getSize(idx));
      sendLen += EBML::sizeElemHead(EBML::EID_AUDIO, subLen);
    }
    if (type == "meta") { sendLen += EBML::sizeElemUInt(EBML::EID_TRACKTYPE, codec == "subtitle" ? 17 : 3); }
    sendLen += subLen;

    // Now actually send.
    EBML::sendElemHead(myConn, EBML::EID_TRACKENTRY, sendLen);
    EBML::sendElemUInt(myConn, EBML::EID_TRACKNUMBER, idx + 1);
    EBML::sendElemUInt(myConn, EBML::EID_TRACKUID, idx + 1);
    EBML::sendElemStr(myConn, EBML::EID_CODECID, trackCodecID(idx));
    EBML::sendElemStr(myConn, EBML::EID_LANGUAGE, M.getLang(idx).size() ? M.getLang(idx) : "und");
    EBML::sendElemUInt(myConn, EBML::EID_FLAGLACING, 0);
    if (codec == "ALAW" || codec == "ULAW"){
      std::string init =
          RIFF::fmt::generate(((codec == "ALAW") ? 6 : 7), M.getChannels(idx), M.getRate(idx),
                              M.getBps(idx), M.getChannels(idx) * (M.getSize(idx) << 3), M.getSize(idx));
      EBML::sendElemStr(myConn, EBML::EID_CODECPRIVATE, init.substr(8));
    }else{
      if (codec != "subtitle" && M.getInit(idx).size()) {
        EBML::sendElemStr(myConn, EBML::EID_CODECPRIVATE, M.getInit(idx));
      }
    }
    sentCodecDelays[idx] = codecDelay;
    if (codecDelay) { EBML::sendElemUInt(myConn, EBML::EID_CODECDELAY, codecDelay); }
    if (codec == "opus" && M.getInit(idx).size() > 11){
      EBML::sendElemUInt(myConn, EBML::EID_SEEKPREROLL, 80000000);
    }
    if (type == "video"){
      EBML::sendElemUInt(myConn, EBML::EID_TRACKTYPE, 1);
      EBML::sendElemHead(myConn, EBML::EID_VIDEO, subLen);
      EBML::sendVideoProjection(myConn, M.getRotation(idx), M.getMirror(idx));
      EBML::sendElemUInt(myConn, EBML::EID_PIXELWIDTH, M.getWidth(idx));
      EBML::sendElemUInt(myConn, EBML::EID_PIXELHEIGHT, M.getHeight(idx));
      EBML::sendElemUInt(myConn, EBML::EID_DISPLAYWIDTH, M.getWidth(idx));
      EBML::sendElemUInt(myConn, EBML::EID_DISPLAYHEIGHT, M.getHeight(idx));
      if (isRawVideoCodec(codec)) { EBML::sendElemStr(myConn, EBML::EID_UNCOMPRESSEDFOURCC, codec); }
    }
    if (type == "audio"){
      EBML::sendElemUInt(myConn, EBML::EID_TRACKTYPE, 2);
      EBML::sendElemHead(myConn, EBML::EID_AUDIO, subLen);
      EBML::sendElemUInt(myConn, EBML::EID_CHANNELS, M.getChannels(idx));
      EBML::sendElemDbl(myConn, EBML::EID_SAMPLINGFREQUENCY, M.getRate(idx));
      EBML::sendElemUInt(myConn, EBML::EID_BITDEPTH, M.getSize(idx));
    }
    if (type == "meta") { EBML::sendElemUInt(myConn, EBML::EID_TRACKTYPE, codec == "subtitle" ? 17 : 3); }
  }

  size_t OutEBML::sizeElemTrackEntry(size_t idx){
    // Calculate the sizes of the TrackEntry and Audio/Video elements.
    size_t sendLen = 0;
    size_t subLen = 0;
    sendLen += EBML::sizeElemUInt(EBML::EID_TRACKNUMBER, idx + 1);
    sendLen += EBML::sizeElemUInt(EBML::EID_TRACKUID, idx + 1);
    sendLen += EBML::sizeElemStr(EBML::EID_CODECID, trackCodecID(idx));
    sendLen += EBML::sizeElemStr(EBML::EID_LANGUAGE, M.getLang(idx).size() ? M.getLang(idx) : "und");
    sendLen += EBML::sizeElemUInt(EBML::EID_FLAGLACING, 0);
    std::string codec = M.getCodec(idx);
    if (codec == "ALAW" || codec == "ULAW"){
      sendLen += EBML::sizeElemStr(EBML::EID_CODECPRIVATE, std::string((size_t)18, '\000'));
    }else{
      if (codec != "subtitle" && M.getInit(idx).size()) {
        sendLen += EBML::sizeElemStr(EBML::EID_CODECPRIVATE, M.getInit(idx));
      }
    }
    std::string type = M.getType(idx);
    const uint64_t codecDelay = trackCodecDelay(idx);
    if (codecDelay) { sendLen += EBML::sizeElemUInt(EBML::EID_CODECDELAY, codecDelay); }
    if (codec == "opus" && M.getInit(idx).size() > 11){
      sendLen += EBML::sizeElemUInt(EBML::EID_SEEKPREROLL, 80000000);
    }
    if (type == "video"){
      sendLen += EBML::sizeElemUInt(EBML::EID_TRACKTYPE, 1);
      subLen += EBML::sizeVideoProjection(M.getRotation(idx), M.getMirror(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_PIXELWIDTH, M.getWidth(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_PIXELHEIGHT, M.getHeight(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_DISPLAYWIDTH, M.getWidth(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_DISPLAYHEIGHT, M.getHeight(idx));
      if (isRawVideoCodec(codec)) { subLen += EBML::sizeElemStr(EBML::EID_UNCOMPRESSEDFOURCC, codec); }
      sendLen += EBML::sizeElemHead(EBML::EID_VIDEO, subLen);
    }
    if (type == "audio"){
      sendLen += EBML::sizeElemUInt(EBML::EID_TRACKTYPE, 2);
      subLen += EBML::sizeElemUInt(EBML::EID_CHANNELS, M.getChannels(idx));
      subLen += EBML::sizeElemDbl(EBML::EID_SAMPLINGFREQUENCY, M.getRate(idx));
      subLen += EBML::sizeElemUInt(EBML::EID_BITDEPTH, M.getSize(idx));
      sendLen += EBML::sizeElemHead(EBML::EID_AUDIO, subLen);
    }
    if (type == "meta") { sendLen += EBML::sizeElemUInt(EBML::EID_TRACKTYPE, codec == "subtitle" ? 17 : 3); }
    sendLen += subLen;
    return EBML::sizeElemHead(EBML::EID_TRACKENTRY, sendLen) + sendLen;
  }

  void OutEBML::sendHeader(){
    double duration = 0;
    size_t idx = getMainSelectedTrack();
    bool liveMode = liveEBMLMode();
    if (isRecording() && isFileTarget()) {
      std::string timestamps = "zero";
      if (targetParams.count("ts")) { timestamps = targetParams["ts"]; }
      if (timestamps == "zero") {
        // A VoD layout's first cluster starts at the first media of any track, which a track's
        // first packet may follow.
        subtractTime = liveMode ? currentTime() : startTime();
      } else if (timestamps == "keep") {
        subtractTime = 0;
      } else if (M) {
        int64_t utcTime = M.packetTimeToUnixMs(currentTime());
        if (utcTime) { subtractTime = currentTime() - utcTime; }
      }
      if (!liveMode) { calcVodSizes(); }
    }
    if (!liveMode) {
      duration = endTime() - startTime();
    } else {
      needsLookAhead = 250;
    }
    // EBML header and Segment
    bool orientation = false;
    for (const auto & track : userSelect) {
      if (M.getType(track.first) == "video" && (M.getRotation(track.first) || M.getMirror(track.first))) {
        orientation = true;
      }
    }
    EBML::sendElemEBML(myConn, doctype, orientation);
    EBML::sendElemHead(myConn, EBML::EID_SEGMENT, liveMode ? 0xFFFFFFFFFFFFFFFFull : segmentSize);
    if (!liveMode) {
      // SeekHead
      EBML::sendElemHead(myConn, EBML::EID_SEEKHEAD, seekSize);
      EBML::sendElemSeek(myConn, EBML::EID_INFO, seekheadSize);
      EBML::sendElemSeek(myConn, EBML::EID_TRACKS, seekheadSize + infoSize);
      EBML::sendElemSeek(myConn, EBML::EID_CUES, seekheadSize + infoSize + tracksSize);
    }
    // Info
    int64_t utcTime = M.packetTimeToUnixMs(currentTime());
    EBML::sendElemInfo(myConn, APPIDENT, duration, utcTime);
    std::set<size_t> headerTracks;
    for (const auto & track : userSelect) { headerTracks.insert(track.first); }
    const auto subtitleSelector = targetParams.find("subtitle");
    if (liveMode && isRecording() && isFileTarget() && doctype != "webm" && subtitleSelector != targetParams.end()) {
      const std::set<size_t> subtitles = Util::pickTracks(M, M.getValidTracks(), "subtitle", subtitleSelector->second);
      headerTracks.insert(subtitles.begin(), subtitles.end());
    }
    size_t trackSizes = 0;
    for (const size_t track : headerTracks) {
      trackSizes += sizeElemTrackEntry(track);
      if (M.hasEmbeddedFrames(track) && liveMode) { needsLookAhead = 0; }
    }
    EBML::sendElemHead(myConn, EBML::EID_TRACKS, trackSizes);
    declaredTracks.clear();
    for (const size_t track : headerTracks) {
      sendElemTrackEntry(track);
      declaredTracks.insert(track);
    }
    if (!liveMode) {
      EBML::sendElemHead(myConn, EBML::EID_CUES, cuesSize);
      uint64_t tmpsegSize = infoSize + tracksSize + seekheadSize + cuesSize +
                            EBML::sizeElemHead(EBML::EID_CUES, cuesSize);
      for (std::map<size_t, size_t>::iterator it = clusterSizes.begin(); it != clusterSizes.end(); ++it){
        EBML::sendElemCuePoint(myConn, it->first - subtractTime, idx + 1, tmpsegSize, 0);
        tmpsegSize += it->second;
      }
    }
    sentHeader = true;
  }

  /// Seeks to the given byte position by doing a regular seek and remembering the byte offset from
  /// that point
  void OutEBML::byteSeek(size_t startPos){
    INFO_MSG("Seeking to %zu bytes", startPos);
    sentHeader = false;
    newClusterTime = 0;
    if (startPos == 0){
      seek(0);
      return;
    }
    size_t headerSize = EBML::sizeElemEBML(doctype) +
                        EBML::sizeElemHead(EBML::EID_SEGMENT, segmentSize) + seekheadSize + infoSize +
                        tracksSize + EBML::sizeElemHead(EBML::EID_CUES, cuesSize) + cuesSize;
    if (startPos < headerSize){
      HIGH_MSG("Seek went into or before header");
      seek(0);
      myConn.skipBytes(startPos);
      return;
    }
    startPos -= headerSize;
    sentHeader = true; // skip the header
    for (std::map<size_t, size_t>::iterator it = clusterSizes.begin(); it != clusterSizes.end(); ++it){
      VERYHIGH_MSG("Cluster %zu (%zu bytes) -> %zu to go", it->first, it->second, startPos);
      if (startPos < it->second){
        HIGH_MSG("Seek to fragment at %zu ms", it->first);
        myConn.skipBytes(startPos);
        seek(it->first);
        newClusterTime = it->first;
        return;
      }
      startPos -= it->second;
    }
    // End of file. This probably won't work right, but who cares, it's the end of the file.
  }

  void OutEBML::respondHTTP(const HTTP::Parser & req, bool headersOnly) {
    myConn.setSendLimit(UINT64_MAX);
    // Set global defaults, first
    HTTPOutput::respondHTTP(req, headersOnly);
    if (pushing && (req.method == "PUT" || req.method == "POST")) {
      parser.finish();
      bufferParsedPackets();
      H.SetBody("");
      H.SendResponse("200", "OK", myConn);
      myConn.close();
      return;
    }

    // The byte layout of a VoD file covers all of its media. A time range of it is a different
    // file whose cluster sizes are only known once they are muxed, so it is streamed like live.
    boundedCut = false;
    for (const char *limit : {"start", "stop", "startunix", "stopunix", "duration"}) {
      if (targetParams.count(limit)) { boundedCut = true; }
    }

    // If non-live, we accept range requests
    if (!liveEBMLMode()) { H.SetHeader("Accept-Ranges", "bytes, parsec"); }

    // We change the header's document type based on file extension
    if (req.url.find(".webm") != std::string::npos) {
      doctype = "webm";
    } else {
      doctype = "matroska";
      H.SetHeader("Content-Type", "video/x-matroska");
    }

    if (doctype == "webm") { selectDefaultTracks(); }

    // Use the output clock while sizing cluster timecodes and seeking offsets.
    std::string timestamps = req.GetVar("ts").size() ? req.GetVar("ts") : "zero";
    if (timestamps == "zero") {
      subtractTime = startTime();
    } else if (timestamps == "keep") {
      subtractTime = 0;
    } else {
      const int64_t utcTime = M.packetTimeToUnixMs(startTime());
      if (utcTime) { subtractTime = startTime() - utcTime; }
    }

    // Calculate the sizes of various parts, if we're VoD.
    size_t totalSize = 0;
    if (!liveEBMLMode()) {
      calcVodSizes();
      // We now know the full size of the segment, thus can calculate the total size
      totalSize = EBML::sizeElemEBML(doctype) + EBML::sizeElemHead(EBML::EID_SEGMENT, segmentSize) + segmentSize;
    }

    uint64_t byteEnd = totalSize - 1;
    uint64_t byteStart = 0;
    if (!liveEBMLMode() && req.GetHeader("Range") != "") {
      //Range request
      const bool validRange = parseRange(req.GetHeader("Range"), byteStart, byteEnd) && byteStart <= byteEnd && byteEnd < totalSize;
      if (validRange) {
        if (!req.GetVar("buffer").size()){
          size_t idx = getMainSelectedTrack();
          maxSkipAhead = (M.getLastms(idx) - M.getFirstms(idx)) / 20 + 7500;
        }
      }
      //Failed range request
      if (!validRange) {
        H.SetHeader("Content-Range", "bytes */" + JSON::Value((uint64_t)totalSize).asString());
        if (req.GetHeader("Range")[0] == 'p'){
          if (!headersOnly){H.SetBody("Starsystem not in communications range");}
          H.SendResponse("416", "Starsystem not in communications range", myConn);
          return;
        }
        if (!headersOnly){H.SetBody("Requested Range Not Satisfiable");}
        H.SendResponse("416", "Requested Range Not Satisfiable", myConn);
        return;
      }
      //Successful range request
      std::stringstream rangeReply;
      rangeReply << "bytes " << byteStart << "-" << byteEnd << "/" << totalSize;
      H.SetHeader("Content-Length", byteEnd - byteStart + 1);
      H.SetHeader("Content-Range", rangeReply.str());
      /// \todo Switch to chunked?
      H.SendResponse("206", "Partial content", myConn);
      if (!headersOnly){
        myConn.setSendLimit(byteEnd - byteStart + 1);
        byteSeek(byteStart);
      }
    } else {
      //Non-range request
      if (!liveEBMLMode()) { H.SetHeader("Content-Length", byteEnd - byteStart + 1); }
      initialSeek();
      /// \todo Switch to chunked?
      H.SendResponse("200", "OK", myConn);
    }

    if (timestamps == "zero"){
      if (liveEBMLMode()) {
        subtractTime = currentTime();
      } else {
        subtractTime = startTime();
      }
    } else if (timestamps == "keep"){
      subtractTime = 0;
    }else if (M){
      int64_t utcTime = M.packetTimeToUnixMs(currentTime());
      if (utcTime){subtractTime = currentTime() - utcTime;}
    }


    //Start outputting data
    if (!headersOnly){
      parseData = true;
      wantRequest = false;
    }
  }

  void OutEBML::calcVodSizes(){
    if (segmentSize != 0xFFFFFFFFFFFFFFFFull){
      // Already calculated
      return;
    }
    size_t idx = getMainSelectedTrack();
    if (idx == INVALID_TRACK_ID){return;}
    // The file lasts from the first to the last packet of any track, not only of the main one.
    double duration = endTime() - startTime();
    // Calculate the segment size
    // Segment contains SeekHead, Info, Tracks, Cues (in that order)
    // Howeveer, SeekHead is dependent on Info/Tracks sizes, so we calculate those first.
    // Calculating Info size
    infoSize = EBML::sizeElemInfo(APPIDENT, duration, M.packetTimeToUnixMs(startTime()));
    // Calculating Tracks size
    tracksSize = 0;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      tracksSize += sizeElemTrackEntry(it->first);
    }
    tracksSize += EBML::sizeElemHead(EBML::EID_TRACKS, tracksSize);
    // Calculating SeekHead size
    // Positions are relative to the first Segment, byte 0 = first byte of contents of Segment.
    // Tricky starts here: the size of the SeekHead element is dependent on the seek offsets contained inside,
    // which are in turn dependent on the size of the SeekHead element. Fun times! We loop until it stabilizes.
    uint32_t oldseekSize = 0;
    do{
      oldseekSize = seekSize;
      seekSize = EBML::sizeElemSeek(EBML::EID_INFO, seekheadSize) +
                 EBML::sizeElemSeek(EBML::EID_TRACKS, seekheadSize + infoSize) +
                 EBML::sizeElemSeek(EBML::EID_CUES, seekheadSize + infoSize + tracksSize);
      seekheadSize = EBML::sizeElemHead(EBML::EID_SEEKHEAD, seekSize) + seekSize;
    }while (seekSize != oldseekSize);
    // The Cues are tricky: the Cluster offsets are dependent on the size of Cues itself.
    // Which, in turn, is dependent on the Cluster offsets.
    // We make this a bit easier by pre-calculating the sizes of all clusters first
    // A cluster that ends before its fragment does is followed by one that starts at the next
    // packet, so no cluster is empty. sendNext writes the packets into these clusters.
    DTSC::Fragments fragments(M.fragments(idx));
    for (size_t i = fragments.getFirstValid(); i < fragments.getEndValid(); i++){
      uint64_t clusterStart = M.getTimeForFragmentIndex(idx, i);
      uint64_t clusterEnd = clusterStart + fragments.getDuration(i);
      if (i == fragments.getFirstValid()) { clusterStart = std::min(clusterStart, startTime()); }
      // The clusters of the last fragment run on to the end of the longest track, such as audio
      // that goes on after the video stopped.
      const bool lastFragment = i + 1 == fragments.getEndValid();
      for (bool first = true;
           clusterStart != 0xFFFFFFFFFFFFFFFFull && (first || lastFragment || clusterStart < clusterEnd); first = false) {
        // Limit clusters to 30 seconds.
        uint64_t clusterTmpEnd = clusterStart + 30000;
        if (!lastFragment && clusterEnd < clusterTmpEnd) { clusterTmpEnd = clusterEnd; }
        uint64_t cSize = clusterSize(clusterStart, clusterTmpEnd);
        clusterSizes[clusterStart] = cSize + EBML::sizeElemHead(EBML::EID_CLUSTER, cSize);
        if (clusterTmpEnd == clusterEnd) { break; }
        clusterStart = firstPacketFrom(clusterTmpEnd);
      }
    }
    // Calculating Cues size
    // We also calculate Clusters here: Clusters are grouped by fragments of the main track.
    // CueClusterPosition uses the same offsets as SeekPosition.
    // CueRelativePosition is the offset from that Cluster's first content byte.
    // All this uses the same technique as above. More fun times!
    uint32_t oldcuesSize = 0;
    do{
      oldcuesSize = cuesSize;
      segmentSize = infoSize + tracksSize + seekheadSize + cuesSize +
                    EBML::sizeElemHead(EBML::EID_CUES, cuesSize);
      uint32_t cuesInside = 0;
      for (std::map<size_t, size_t>::iterator it = clusterSizes.begin(); it != clusterSizes.end(); ++it){
        cuesInside += EBML::sizeElemCuePoint(it->first - subtractTime, idx + 1, segmentSize, 0);
        segmentSize += it->second;
      }
      cuesSize = cuesInside;
    }while (cuesSize != oldcuesSize);
  }

}// namespace Mist
