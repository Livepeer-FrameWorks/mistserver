#include "output.h"

#include "../process_graph.h"
#include "../processing_lifecycle.h"
#include "dtsc.h"
#include "recording_summary.h"
#include "segment_clock.h"
#include "track_reload.h"

#include <mist/bitfields.h>
#include <mist/defines.h>
#include <mist/downloader.h>
#include <mist/encode.h>
#include <mist/http_parser.h>
#include <mist/jwt.h>
#include <mist/langcodes.h>
#include <mist/procs.h>
#include <mist/stream.h>
#include <mist/timing.h>
#include <mist/triggers.h>
#include <mist/urireader.h>
#include <mist/util.h>

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iterator> //std::distance
#include <netdb.h>
#include <poll.h>
#include <semaphore.h>
#include <sstream>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace Mist{
  std::string sourceOverride;

  /// The session connection of this process's recording or push. A blocking send that waits for
  /// the target to accept data keeps it current: a target that is slow to read leaves the output
  /// waiting on it, not idle, and the target's own errors and timeouts end the output.
  static Comms::Connections *targetWaitStats = 0;

  static void keepTargetWaitStatsCurrent() {
    if (targetWaitStats && *targetWaitStats) { targetWaitStats->setNow(Util::bootSecs()); }
  }

  /// Whether any published (not process-derived) track of a live stream has a producer: one that
  /// claims it, or one the buffer keeps it for (resume, a restarting process). While one has, the
  /// stream goes on with that publisher, and a track another publisher left is removed by the
  /// buffer once a new publisher session replaces it.
  static bool publishedTrackHasProducer(const DTSC::Meta & meta) {
    const uint64_t now = Util::bootMS();
    for (const size_t track : meta.getValidTracks()) {
      if (bufferTrackIsDerived(meta.getSourceTrack(track))) { continue; }
      if (meta.isClaimed(track) || meta.getResumeUntil(track) > now) { return true; }
    }
    return false;
  }

  /// How long a live source may go without new media before a playback range stops waiting for it:
  /// a start past the available media is clamped, and a stop past it ends the range.
  static const uint64_t liveRangeStallMs = 5000;

  uint32_t getDTSCLen(char *mapped, uint64_t offset){return Bit::btohl(mapped + offset + 4);}

  uint64_t getDTSCTime(char *mapped, uint64_t offset){return Bit::btohll(mapped + offset + 12);}

  void Output::init(Util::Config *cfg, JSON::Value & capa) {
    capa["optional"]["debug"]["name"] = "debug";
    capa["optional"]["debug"]["help"] = "The debug level at which messages need to be printed.";
    capa["optional"]["debug"]["option"] = "--debug";
    capa["optional"]["debug"]["type"] = "debug";

    JSON::Value option;
    option["long"] = "noinput";
    option["short"] = "N";
    option["help"] = "Do not start input if not already started";
    option["value"].append(0);
    cfg->addOption("noinput", option);
    option.null();

    option["long"] = "connection_handler";
    option["short"] = "Z";
    option["arg"] = "string";
    option["help"] = "Set if this is a connection handler instead of a listener";
    option["value"].append("");
    cfg->addOption("connection_handler", option);
    option.null();

    capa["optional"]["default_track_sorting"]["name"] = "Default track sorting";
    capa["optional"]["default_track_sorting"]["help"] = "What tracks are selected first when no specific track selector is used for playback.";
    capa["optional"]["default_track_sorting"]["default"] = "";
    capa["optional"]["default_track_sorting"]["type"] = "select";
    capa["optional"]["default_track_sorting"]["option"] = "--default_track_sorting";
    capa["optional"]["default_track_sorting"]["short"] = "S";
    option.append("");
    option.append("Default (optimal encoding)");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    option.null();
    option.append("optimal");
    option.append("Optimal encoding");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    option.null();
    option.append("bps_lth");
    option.append("Bit rate, low to high");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    option.null();
    option.append("bps_htl");
    option.append("Bit rate, high to low");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    option.null();
    option.append("id_lth");
    option.append("Track ID, low to high");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    option.null();
    option.append("id_htl");
    option.append("Track ID, high to low");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    option.null();
    option.append("res_lth");
    option.append("Resolution, low to high");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    option.null();
    option.append("res_htl");
    option.append("Resolution, high to low");
    capa["optional"]["default_track_sorting"]["select"].append(option);
    capa["optional"]["default_track_sorting"]["display"] = "advanced";
  }

  Output::Output(Socket::Connection & conn, Util::Config & cfg, JSON::Value & _capa)
    : capa(_capa), config(&cfg), myConn(conn) {
    liveSeekDisabled = false;
    dataWaitTimeout = 25000;
    procSourceEndedSinceMs = 0;
    timingBootMs = thisBootMs = Util::bootMS();
    timingMdiaMs = 0;
    lastPacketBootMs = thisBootMs;
    for (size_t i = 0; i < 10; ++i){interPacketTimes[i] = 50;}
    avgBetweenPackets = 50;
    pushing = false;
    recursingSync = false;
    thisTime = 0;
    firstPacketTime = 0xFFFFFFFFFFFFFFFFull;
    lastPacketTime = 0;
    tkn = "";
    parseData = false;
    wantRequest = true;
    sought = false;
    isInitialized = false;
    isBlocking = false;
    needsLookAhead = 0;
    lastStats = 0xFFFFFFFFFFFFFFFFull;
    maxSkipAhead = 7500;
    uaDelay = 10;
    realTime = 1000;
    lastReceive = 0;
    seekCount = 2;
    firstData = true;
    newUA = true;
    lastPushUpdate = 0;
    Util::Config::claimBinaryType(Util::OUTPUT);

    lastRecv = Util::bootSecs();
    outputStartMs = thisBootMs;
    totalPlaytime = 0;
    lastSeekPos = 0;
    recordingSourceWasLive = false;
    if (myConn){
      setBlocking(true);
      //Make sure that if the socket is a non-stdio socket, we close it when forking
      if (myConn.getSocket() > 2) { Util::Procs::socketList.insert(myConn.getSocket()); }
    }
    sentHeader = false;
    isRecordingToFile = false;
    selectedTrackReplaced = false;
    nextReplacementCheckMs = 0;
    outputFailed = false;

    // If we have a streamname option, set internal streamname to that option
    if (!streamName.size() && config->hasOption("streamname")){
      streamName = config->getString("streamname");
      Util::setStreamName(streamName);
    }

    /*LTS-START*/
    // Controller-supplied push parameters leave the destination URI's query intact.
    bool hasPushParams = config->hasOption("pushparams") && config->getString("pushparams").size();
    if (hasPushParams) {
      JSON::Value pushParams(PARSEJSON, config->getString("pushparams"));
      if (!pushParams.isObject()) {
        FAIL_MSG("Invalid RTMP push parameters");
        config->is_active = false;
        return;
      }
      jsonForEachConst (pushParams, param) {
        if (param->isArray()) {
          std::string values;
          jsonForEachConst (*param, item) {
            if (values.size()) { values += ","; }
            values += item->asStringRef();
          }
          targetParams[param.key()] = values;
        } else {
          targetParams[param.key()] = param->asString();
        }
      }
      INFO_MSG("Using controller push video mode %s", targetParams["video"].c_str());
    }
    // Legacy target options are parsed from the URI query.
    if (config->hasOption("target")){
      std::string tgt = config->getString("target");
      if (!hasPushParams && tgt.rfind('?') != std::string::npos) {
        INFO_MSG("Stripping the options from the target");
        HTTP::parseVars(tgt.substr(tgt.rfind('?') + 1), targetParams);
        config->getOption("target", true).append(tgt.substr(0, tgt.rfind('?')));
      }
    }
    // A push connects to the destinations its stream's configuration allows.
    if (config->hasOption("target") && config->getString("target").size() && streamName.size()) {
      HTTP::restrictPushTargets(Util::getStreamConfig(streamName));
    }
    if (targetParams.count("rate")){
      double multiplier = JSON::Value(targetParams["rate"]).asDouble();
      if (multiplier){
        realTime = (1000.0 / multiplier);
      }else{
        realTime = 0;
      }
    }
    if (isRecording() && DTSC::trackValidMask == TRACK_VALID_EXT_HUMAN){
      DTSC::trackValidMask = outputPushTrackMask(targetParams.count("video") ? targetParams["video"] : "");
      if (targetParams.count("unmask")){DTSC::trackValidMask = TRACK_VALID_ALL;}
    }
    /*LTS-END*/
    // A send blocked on a viewer that stopped reading ends with a stop, as does one blocked on a
    // recording or push target; only a viewer is dropped after accepting nothing for a while, as a
    // target's own errors and timeouts end the output.
    Socket::setBlockedSendLimits(true, isRecording() ? 0 : Socket::sendStallTimeout);
  }

  bool Output::isFileTarget(){
    VERYHIGH_MSG("Default file target handler (false)");
    return false;
  }

  void Output::listener(Util::Config & conf, std::function<void(Socket::Connection &, Socket::Server &)> callback) {
    conf.serveCallbackSocket(callback);
  }

  void Output::setBlocking(bool blocking){
    isBlocking = blocking;
    myConn.setBlocking(isBlocking);
  }

  bool Output::isRecording(){
    return config->hasOption("target") && config->getString("target").size() && !pushing;
  }

  /// Cleanly ends a connection when the stream is intentionally offline.
  /// Differs from onFail() in that this is not an error: the stream exists
  /// and may become available later. Connectors that can give the client a
  /// protocol-level "retry later" hint (e.g. HLS) may override this; the
  /// default just closes the connection so the player's own retry logic kicks
  /// in.
  void Output::serveOfflineResponse() {
    INFO_MSG("Stream %s offline; ending connection cleanly", streamName.c_str());
    Util::logExitReason(ER_CLEAN_EOF, "Stream offline");
    isInitialized = false;
    wantRequest = false;
    parseData = false;
    myConn.close();
  }

  /// Called when stream initialization has failed.
  /// The standard implementation will set isInitialized to false and close the client connection,
  /// thus causing the process to exit cleanly.
  void Output::onFail(const std::string &msg, bool critical){
    if (critical){
      FAIL_MSG("%s", msg.c_str());
    }else{
      MEDIUM_MSG("%s", msg.c_str());
    }
    Util::logExitReason(ER_UNKNOWN, msg.c_str());
    // A clean reason may already have been recorded before onFail() is used to close the
    // connection (for example, an intentional session stop). Only propagate actual failures to
    // direct file-output callers.
    if (strncmp(Util::mRExitReason, "CLEAN", 5) != 0) { outputFailed = true; }
    isInitialized = false;
    wantRequest = false;
    parseData = false;
    if (myConn && myConn.isChunkedMode()) {
      myConn.SendNow(0, 0);
      HTTP::Parser response;
      bool gotResponse = false;
      Event::Loop ev;
      auto attemptFinish = [&]() {
        if (response.Read(myConn)) {
          INFO_MSG("Server response to upload: %s %s", response.url.c_str(), response.method.c_str());
          // If the response is a 2XX code, return 0, otherwise return the default response (2).
          if (response.url.size() && response.url[0] == '2') {
            // Success
          } else {
            // Failure
          }
          gotResponse = true;
        }
      };
      myConn.setBlocking(false);
      ev.addSocket(myConn.getSocket(), [&](void *) {
        while (myConn.spool()) { attemptFinish(); }
      }, 0);
      uint64_t maxWait = Util::bootMS() + 5000;
      attemptFinish();
      while (!gotResponse && Util::bootMS() < maxWait) { ev.await(1000); }
      if (!gotResponse) { WARN_MSG("No reply from remote server to PUT request"); }
    }
    myConn.close();
  }

  void Output::initialize(){
    MEDIUM_MSG("initialize");
    if (isInitialized || inputBootWaitFailed) { return; }
    if (!isPushing() && DTSC::trackValidMask == TRACK_VALID_EXT_HUMAN) {
      const PlayRewriteOutcome outcome = applyPlayRewrite("playback");
      if (outcome == PLAY_REWRITE_DENIED || outcome == PLAY_REWRITE_UNAVAILABLE) {
        const bool unavailable = outcome == PLAY_REWRITE_UNAVAILABLE;
        Util::logExitReason(ER_TRIGGER, unavailable ? "playback decision temporarily unavailable" : "playback rejected by PLAY_REWRITE trigger");
        // HTTP outputs distinguish an unavailable decision from an authoritative refusal.
        onFail(unavailable ? "Playback temporarily unavailable" : "Playback rejected by PLAY_REWRITE trigger", true);
        return;
      }
    }
    if (streamName.size() < 1){
      return; // abort - no stream to initialize...
    }
    reconnect();
    // reconnect closes myConn on any internal termination; avoid double-failing.
    if (!myConn) { return; }
    // if the connection failed, fail
    if (!meta || streamName.size() < 1){
      onFail("Could not connect to stream", true);
      return;
    }
    sought = false;
    if (Triggers::shouldTrigger("CONN_PLAY", streamName)){
      std::string payload = Triggers::payload({streamName, getConnectedHost(), capa["name"].asStringRef(), reqUrl});
      if (!Triggers::doTrigger("CONN_PLAY", payload, streamName)){
        onFail("Not allowed to play (CONN_PLAY)");
      }
    }
  }

  PlayRewriteOutcome Output::applyPlayRewrite(const char *requestType) {
    if (playRewriteGate.unavailable()) { return PLAY_REWRITE_UNAVAILABLE; }
    if (!playRewriteGate.begin(Triggers::shouldTrigger("PLAY_REWRITE", streamName))) { return PLAY_REWRITE_UNCHANGED; }
    const std::string oldStreamName = streamName;
    playRewriteSource = oldStreamName;
    const std::string payload = Comms::playRewritePayload(oldStreamName, getConnectedHost(), capa["name"].asStringRef(),
                                                          reqUrl, viewerOrigin, viewerReferer, tkn, UA);
    Triggers::Result triggerResult;
    triggerResult.response = oldStreamName;
    Triggers::doTrigger("PLAY_REWRITE", payload, oldStreamName, false, triggerResult);
    if (triggerResult.handlerFailed && triggerResult.action == Triggers::ACT_DENY) {
      const std::string admitted =
        Comms::admittedViewerStream(oldStreamName, getConnectedBinHost(), tkn, getStatsName(), viewerOrigin, viewerReferer);
      if (!admitted.empty()) {
        streamName = admitted;
        Util::setStreamName(streamName);
        return streamName == oldStreamName ? PLAY_REWRITE_UNCHANGED : PLAY_REWRITE_CHANGED;
      }
      playRewriteGate.markUnavailable();
      return PLAY_REWRITE_UNAVAILABLE;
    }
    streamName = playRewriteTarget(oldStreamName, triggerResult);
    Util::sanitizeName(streamName);
    Util::setStreamName(streamName);
    if (!streamName.size()) { return PLAY_REWRITE_DENIED; }
    if (streamName == oldStreamName) { return PLAY_REWRITE_UNCHANGED; }
    INFO_MSG("Rewriting %s request from '%s' to '%s'", requestType, oldStreamName.c_str(), streamName.c_str());
    return PLAY_REWRITE_CHANGED;
  }

  std::string Output::getConnectedHost(){return myConn.getHost();}

  std::string Output::getConnectedBinHost(){
    if (!prevHost.size()){
      MEDIUM_MSG("Setting prevHost to %s", getConnectedHost().c_str());
      prevHost = myConn.getBinHost();
      if (!prevHost.size()){prevHost.assign("\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000", 16);}
    }
    return prevHost;
  }

  bool Output::isReadyForPlay(){
    // If a protocol does not support any codecs, we assume you know what you're doing
    if (!capa.isMember("codecs") || !capa["codecs"].size() || !capa["codecs"].isArray() || !capa["codecs"][0u].size()){return true;}

    // Defaults for the below values are configured here, and may be overridden with query parameters:
    size_t minTracks = 2; // Supported tracks to attempt to wait for
    size_t minMs = 500; // Minimum time that must be buffered for a track to count as available
    size_t minKeys = 2; // Minimum keyframes that must be buffered for a track to count as available
    size_t maxWait = 5000; // Maximum time to wait for tracks
    size_t maxMs = 20000; // If this much time is buffered in any track, don't wait on anything else anymore

    if (targetParams.count("waittrackcount")){
      minTracks = JSON::Value(targetParams["waittrackcount"]).asInt();
      // Non-default wait times get a 2 minute default timeout instead of the usually 5 seconds default.
      // (May still be overridden)
      maxWait = 120000;
    }
    if (targetParams.count("mintrackms")){
      minMs = JSON::Value(targetParams["mintrackms"]).asInt();
    }
    if (targetParams.count("maxtrackms")){
      maxMs = JSON::Value(targetParams["maxtrackms"]).asInt();
    }
    if (targetParams.count("mintrackkeys")){
      minKeys = JSON::Value(targetParams["mintrackkeys"]).asInt();
    }
    if (targetParams.count("maxwaittrackms")){
      maxWait = JSON::Value(targetParams["maxwaittrackms"]).asInt();
    }

    if (outputStartMs + maxWait < Util::bootMS()){
      HIGH_MSG("isReadyForPlay timed out waiting for tracks (%" PRId64 " > %zu); continuing with what we have", Util::bootMS()-outputStartMs, maxWait);
      return true;
    }

    //This logic is copied from selectDefaultTracks, and should be kept in sync with it
    if (!isInitialized){initialize();}
    meta.reloadReplacedPagesIfNeeded();
    bool autoSeek = buffer.size();
    uint64_t seekTarget = buffer.getSyncMode()?currentTime():0;
    std::set<size_t> trks = Util::wouldSelect(M, targetParams, capa, UA, autoSeek ? seekTarget : 0);
    // A reader that can only ever take fewer tracks waits for those, not for tracks it never selects.
    if (trks.size() && trks.size() < minTracks) { minTracks = trks.size(); }

    size_t trkCount = 0;
    for (std::set<size_t>::iterator it = trks.begin(); it != trks.end(); ++it){
      // getKeys() transparently exposes both ordinary key tables and the
      // frame-backed key view used by embedded raw tracks.
      DTSC::Keys keys(M.getKeys(*it));
      if (keys.getValidCount() >= minKeys || M.getLastms(*it) - M.getFirstms(*it) > minMs){
        ++trkCount;
        if (trkCount >= minTracks){return true;}
      }
      if (M.getLastms(*it) - M.getFirstms(*it) > maxMs){
        HIGH_MSG("isReadyForPlay skipping wait because track %zu has %" PRId64 "ms buffered", *it, M.getLastms(*it) - M.getFirstms(*it));
        return true;
      }
    }

    HIGH_MSG("isReadyForPlay waiting for tracks: %zu/%zu/%zu tracks, maxWait %zu, minMs %zu, minKeys %zu", trkCount, trks.size(), minTracks, maxWait, minMs, minKeys);
    return false;
  }

  /// Disconnects from all stat/user/metadata-related shared structures.
  /// With leaving set, the connection carries on with a request of another session, such as one a
  /// pooling proxy sends for another viewer: the final stats are still written, but an end of the
  /// session left behind does not fail the output, because it is no answer to that request.
  void Output::disconnect(bool leaving) {
    MEDIUM_MSG("disconnect");
    if (statComm){
      leavingSession = leaving;
      stats(true);
      leavingSession = false;
      statComm.unload();
      myConn.resetCounter();
    }
    userSelect.clear();
    trackSelectionChanged();
    isInitialized = false;
    vodInputLease.reset();
    meta.clear();
  }

  /// Waits until the input that closed its registration to readers is gone: the stream has no input,
  /// or another input took it over. That input committed to stopping, so the wait ends with it,
  /// within the bound of a booting input; it also ends when the viewer left or this process stops.
  void Output::waitForClosingInput() {
    const pid_t closing = Util::streamInputPid(streamName);
    const uint64_t start = Util::bootMS();
    while (Util::streamAlive(streamName) && Util::bootMS() - start < OUTPUT_BUFFER_BOOT_WAIT_MS) {
      const pid_t current = Util::streamInputPid(streamName);
      if (current && current != closing) { return; }
      if (!keepGoing() || viewerLeft()) { return; }
      Util::wait(50);
    }
  }

  /// Waits until the input this output starts or joins is ready. Returns false, with the output
  /// failed or closed, if the viewer left, this process must stop, or the input stopped making progress.
  bool Output::waitForInputBoot() {
    inputBootStalled = false;
    uint16_t progress = Util::getStreamBootProgress(streamName);
    uint64_t progressAt = Util::bootMS();
    while (true) {
      const bool alive = Util::streamAlive(streamName);
      const uint8_t status = Util::getStreamStatus(streamName);
      const uint16_t current = Util::getStreamBootProgress(streamName);
      const uint64_t now = Util::bootMS();
      if (current != progress) {
        progress = current;
        progressAt = now;
      }
      if (!outputWaitsForInputBoot(alive, status, now - progressAt)) {
        if (outputWaitsForInputBoot(alive, status, 0)) {
          inputBootStalled = true;
          onFail("Input made no progress while starting", true);
          return false;
        }
        return true;
      }
      if (!keepGoing()) { return false; }
      if (viewerLeft()) {
        INFO_MSG("Viewer left while the input was starting");
        return false;
      }
      Util::wait(100);
    }
  }

  bool Output::reattachMeta() {
    if (M) { meta.reloadReplacedPagesIfNeeded(); }
    if (!M && streamName.size() && Util::streamAlive(streamName)) {
      // The selected tracks are readers of the ended buffer's pages.
      userSelect.clear();
      vodInputLease.reset();
      trackSelectionChanged();
      meta.reInit(streamName, false, false);
    }
    return M;
  }

  /// Connects or reconnects to the stream.
  /// Assumes streamName class member has been set already.
  /// Will start input if not currently active, calls onFail() if this does not succeed.
  void Output::reconnect(){
    vodDrainedTracks.clear();
    liveEndedTracks.clear();
    lastSentMs.clear();
    Comms::sessionConfigCache();
    thisPacket.null();

    // Streamname may be a JWT, replace it with the subject field and set tkn to the JWT
    if (JWT::isJWS(streamName)) {
      JWT::JWS jws(streamName, true);
      if (jws && !jws.hasWildcard()) {
        tkn = streamName;
        streamName = jws.getPayload()["sub"].asStringRef();
      }
    }

    // Sanitize the streamname (also if it was contained in a JWT)
    Util::sanitizeName(streamName);
    Util::setStreamName(streamName);

    // Readers of a process-controlled buffer read it as it is, also after its finite feeder ended
    // and while it drains. Waiting for READY there would block the very producers the buffer
    // keeps its input data for, and a recorder would wait until the buffer exits and a new input
    // replaces the processed result.
    const bool attachProcessingBuffer = processingReaderAttachesBuffer(
      processingControlledRealtime(), Util::getStreamStatus(streamName), Util::streamAlive(streamName));
    const bool processReader = DTSC::trackValidMask == TRACK_VALID_INT_PROCESS;
    // startInput waits blindly for an input that is already starting, so wait for it here first.
    const bool waitsForInput = !isPushing() && !attachProcessingBuffer && !processReader;
    if (waitsForInput && !waitForInputBoot()) {
      inputBootWaitFailed = true;
      meta.clear();
      return;
    }
    if (attachProcessingBuffer || targetParams.count("noinput") || (config->hasOption("noinput") && config->getBool("noinput"))) {
      if (!Util::streamAlive(streamName)){
        onFail("Stream not active already, aborting");
        return;
      }
    } else {
      bool wasOffline = false;
      joinedRunningInput = Util::streamAlive(streamName);
      if (!Util::startInput(streamName, sourceOverride, true, isPushing(), {}, NULL, &wasOffline)) {
        if (wasOffline) {
          serveOfflineResponse();
          return;
        }
        // If stream is configured, use fallback stream setting, if set.
        JSON::Value strCnf = Util::getStreamConfig(streamName);
        if (strCnf && strCnf["fallback_stream"].asStringRef().size()){
          std::string defStrm = strCnf["fallback_stream"].asStringRef();
          std::string newStrm = defStrm;
          Util::streamVariables(newStrm, streamName, "");
          INFO_MSG("Switching to configured fallback stream '%s' -> '%s'", defStrm.c_str(), newStrm.c_str());
          streamName = newStrm;
          Util::setStreamName(streamName);
          reconnect();
          return;
        }

        // Not configured or no fallback stream? Use the default stream handler instead
        // Note: Since fallback stream is handled recursively, the defaultStream handler
        // may still be triggered for the fallback stream! This is intentional.
        JSON::Value defStrmJson = Util::getGlobalConfig("defaultStream");
        std::string defStrm = defStrmJson.asString();
        if (Triggers::shouldTrigger("DEFAULT_STREAM", streamName)){
          std::string payload = Triggers::payload({defStrm, streamName, getConnectedHost(), capa["name"].asStringRef(), reqUrl});
          // The return value is ignored, because the response (defStrm in this case) tells us what to do next, if anything.
          Triggers::doTrigger("DEFAULT_STREAM", payload, streamName, false, defStrm);
        }
        if (!defStrm.size()){
          onFail("Stream open failed", true);
          return;
        }
        std::string newStrm = defStrm;
        Util::streamVariables(newStrm, streamName, "");
        if (streamName == newStrm){
          onFail("Stream open failed; nothing to fall back to (" + defStrm + " == " + newStrm + ")", true);
          return;
        }
        INFO_MSG("Stream open failed; falling back to default stream '%s' -> '%s'", defStrm.c_str(),
                 newStrm.c_str());
        std::string origStream = streamName;
        streamName = newStrm;
        Util::setStreamName(streamName);
        bool fallbackWasOffline = false;
        if (!Util::startInput(streamName, sourceOverride, true, isPushing(), {}, NULL, &fallbackWasOffline)) {
          if (fallbackWasOffline) {
            serveOfflineResponse();
            return;
          }
          onFail("Stream open failed (fallback stream for '" + origStream + "')", true);
          return;
        }
      }
    }

    if (waitsForInput && !waitForInputBoot()) {
      inputBootWaitFailed = true;
      meta.clear();
      return;
    }

    //Wipe currently selected tracks; metadata unload coming up
    userSelect.clear();
    vodInputLease.reset();
    trackSelectionChanged();

    //Connect to stream metadata
    meta.setTrackInvalidateCallback([this](size_t trkIdx) { invalidateTrackPage(trkIdx); });
    meta.reInit(streamName, false);
    uint64_t metaWaitStart = Util::bootMS();
    while (config->is_active &&
           outputWaitsForMetaPage(!!meta, Util::streamAlive(streamName), Util::getStreamStatus(streamName),
                                  Util::bootMS() - metaWaitStart)) {
      Util::wait(100);
      meta.reInit(streamName, false);
    }
    if (!meta) {
      // The running input this output joined stopped before its metadata could be read, which
      // an input that stops for inactivity does while a reader arrives. The next input serves it.
      if (outputRejoinsStoppedInput(joinedRunningInput, Util::streamAlive(streamName), retryingIdleInput)) {
        INFO_MSG("The input of %s stopped while this output joined it; starting the next one", streamName.c_str());
        retryingIdleInput = true;
        reconnect();
        retryingIdleInput = false;
      }
      return;
    }

    if (!isPushing() && Comms::inputServesOwnPages(M.getLive(), M.getVod()) && !processingControlledRealtime()) {
      // A retiring DVR or VoD removes track pages before it marks the metadata
      // exited. Claim the lease even in that window so the users page decides
      // whether we joined this input or must wait for the next one.
      if (M.getVod() || !M.getValidTracks(true).empty()) {
        vodInputLease.reset(new Comms::Users());
        vodInputLease->reload(streamName, (size_t)INVALID_TRACK_ID);
        if (!*vodInputLease || !meta) {
          const bool closed = vodInputLease->registrationClosed() || !meta;
          vodInputLease.reset();
          meta.clear();
          if (closed && !retryingIdleInput) {
            // The input closed registration because it stops for inactivity. Asking for the stream
            // before it is gone joins it once more, and the one retry is spent on it.
            waitForClosingInput();
            retryingIdleInput = true;
            reconnect();
            retryingIdleInput = false;
            return;
          }
          onFail("Could not register reader with input", true);
          return;
        }
      }
    }

    isInitialized = true;

    //Connect to stats reporting, if not connected already
    stats(true);
    //Abort if the stats code shut us down just now
    if (!isInitialized){return;}

    //push inputs do not need to wait for stream to be ready for playback
    if (isPushing()){return;}

    const auto restreamMode = targetParams.find("video");
    if (isRecording() && restreamMode != targetParams.end() && restreamMode->second.find("restream_") == 0) {
      selectDefaultTracks();
      return;
    }

    auto bufferStillBooting = [&]() {
      return outputWaitsForBootingBuffer(Util::getStreamStatus(streamName), M ? M.getValidTracks().size() : 0,
                                         processReader && attachProcessingBuffer);
    };

    //live streams that are no push outputs (recordings), wait for stream to be ready
    if ((M && M.getLive() && !isReadyForPlay()) || bufferStillBooting()) {
      uint64_t waitUntil = Util::bootSecs() + 45;
      // Until it selects tracks a waiting viewer is no user of the stream, so a cold buffer (a
      // replica pulled for this viewer) would reach its input timeout underneath it. Register as
      // a connection-lifetime reader, which requests no media page, while waiting.
      Comms::Users waitingViewer;
      while ((M && M.getLive() && !isReadyForPlay()) || bufferStillBooting()) {
        if (!waitingViewer) { waitingViewer.reload(streamName, (size_t)INVALID_TRACK_ID); }
        if (Util::bootSecs() > waitUntil){
          INFO_MSG("Giving up waiting for playable tracks. IP: %s", getConnectedHost().c_str());
          break;
        }
        Util::wait(500);
        meta.reloadReplacedPagesIfNeeded();
        if (!meta){
          isInitialized = true;
          return;
        }
        stats();
      }
    }
    if (!M){return;}
    //Finally, select the default tracks
    selectDefaultTracks();
  }

  std::set<size_t> Output::getSupportedTracks(const std::string &type) const{
    std::set<size_t> supported = Util::getSupportedTracks(M, capa, type);
    for (auto track = supported.begin(); track != supported.end();) {
      if (!trackReadyForOutput(*track)) {
        supported.erase(track++);
      } else {
        ++track;
      }
    }
    return supported;
  }

  /// Automatically selects the tracks that are possible and/or wanted.
  /// Returns true if the track selection changed in any way.
  bool Output::selectDefaultTracks(){
    if (!isInitialized){
      initialize();
      if (!isInitialized){return false;}
    }

    meta.reloadReplacedPagesIfNeeded();
    if (!M){
      userSelect.clear();
      trackSelectionChanged();
      buffer.clear();
      return true;
    }

    bool autoSeek = buffer.size();
    uint64_t seekTarget = buffer.getSyncMode()?thisTime:0;
    std::map<std::string, std::string> selectionParams = targetParams;
    const auto videoMode = targetParams.find("video");
    if (videoMode != targetParams.end() && videoMode->second.find("restream_") == 0) {
      const std::set<size_t> validTracks = M.getValidTracks(true);
      for (const auto & selected : userSelect) {
        if (validTracks.count(selected.first) && M.getType(selected.first) == "video") {
          selectionParams["restream_prefer_index"] = std::to_string(selected.first);
          break;
        }
      }
    }
    std::set<size_t> newSelects = Util::wouldSelect(M, selectionParams, capa, UA, autoSeek ? seekTarget : 0);
    // Metadata refresh must not seek a consumed VOD track back to its final packet while
    // another track still plays. An explicit playback seek starts a new consumption pass.
    if (!M.getLive()) {
      for (const size_t track : vodDrainedTracks) { newSelects.erase(track); }
    }
    // A live track played out after its source ended stays out of the selection until a producer
    // writes to the stream again: seeking it once more would play its last packet a second time.
    if (M.getLive() && !liveEndedTracks.empty()) {
      if (publishedTrackHasProducer(M)) {
        liveEndedTracks.clear();
      } else {
        for (const size_t track : liveEndedTracks) { newSelects.erase(track); }
      }
    }
    for (auto track = newSelects.begin(); track != newSelects.end();) {
      if (!trackReadyForOutput(*track)) {
        newSelects.erase(track++);
      } else {
        ++track;
      }
    }
    const bool processControlledRecording = isRecordingToFile && processingControlledRealtime();
    if (processControlledRecording) {
      refreshProcessStreamState();
      for (std::set<size_t>::const_iterator it = processingDrainedTracks.begin(); it != processingDrainedTracks.end(); ++it) {
        newSelects.erase(*it);
      }
    }

    if (autoSeek){
      std::set<size_t> toRemove;
      for (std::set<size_t>::iterator it = newSelects.begin(); it != newSelects.end(); it++){
        // autoSeeking and target not in bounds? Drop it too.
        if (M.getNowms(*it) < std::max(seekTarget, (uint64_t)6000lu) - 6000){
          toRemove.insert(*it);
        }
      }
      // remove those from selectedtracks
      for (std::set<size_t>::iterator it = toRemove.begin(); it != toRemove.end(); it++){
        newSelects.erase(*it);
      }
    }

    std::set<size_t> oldSelects;
    buffer.getTrackList(oldSelects);
    std::map<size_t, uint64_t> seekTargets;
    buffer.getTrackList(seekTargets);

    // Also insert the selected tracks without current seek point, for e.g. HLS playlists
    for (const auto & it : userSelect) { oldSelects.insert(it.first); }

    // A selected track whose metadata page is not loaded in this process is
    // missing from the selection view until a reload maps it, but it is still
    // part of the stream and stays selected.
    for (const size_t trk : oldSelects) {
      if (newSelects.count(trk) || (processControlledRecording && processingDrainedTracks.count(trk))) { continue; }
      if (trackAwaitingReload(M, trk)) { newSelects.insert(trk); }
    }

    //No changes? Abort and return false;
    if (oldSelects == newSelects){return false;}

    //Temp set holding the differences between old and new track selections
    std::set<size_t> diffs;

    //Find elements in old selection but not in new selection
    std::set_difference(oldSelects.begin(), oldSelects.end(), newSelects.begin(), newSelects.end(), std::inserter(diffs, diffs.end()));
    if (diffs.size()){MEDIUM_MSG("Dropping %zu tracks", diffs.size());}
    for (std::set<size_t>::iterator it = diffs.begin(); it != diffs.end(); it++){
      HIGH_MSG("Dropping track %zu", *it);
      // A reselection (metadata reload) can deselect a track a recording
      // already wrote — the source track once transcoded outputs appear —
      // so it must stay in the RECORDING_END summary like any dropped track.
      if (isRecordingToFile || isRecording()) { rememberRecordedTrack(*it); }
      noteSelectedTrackLost(*it);
      userSelect.erase(*it);
      trackSelectionChanged();
    }

    //Find elements in new selection but not in old selection
    diffs.clear();
    std::set_difference(newSelects.begin(), newSelects.end(), oldSelects.begin(), oldSelects.end(), std::inserter(diffs, diffs.end()));
    if (diffs.size()){MEDIUM_MSG("Adding %zu tracks", diffs.size());}
    for (std::set<size_t>::iterator it = diffs.begin(); it != diffs.end(); it++){
      if (replacesLostSelectedTrack(*it)) {
        if (!selectedTrackReplaced) {
          INFO_MSG("Not adding %s track %zu: it replaces a selected track that left the stream; ending the recording",
                   M.getType(*it).c_str(), *it);
        }
        selectedTrackReplaced = true;
        newSelects.erase(*it);
        continue;
      }
      if (!recordingHeaderContainsTrack(*it) &&
          processingRecordingSkipsLateOriginal(isRecordingToFile, processControlledRecording, sentHeader,
                                               M.getSourceTrack(*it) != INVALID_TRACK_ID, M.getType(*it))) {
        if (skippedLateOriginalTracks.insert(*it).second) {
          INFO_MSG("Not adding %s track %zu: it got data after the recording header, which does not declare it",
                   M.getType(*it).c_str(), *it);
        }
        newSelects.erase(*it);
        continue;
      }
      trackSelectionChanged();
      HIGH_MSG("Adding track %zu", *it);
      userSelect[*it].reload(streamName, *it);
      if (!userSelect[*it]){
        WARN_MSG("Could not select track %zu, dropping track", *it);
        newSelects.erase(*it);
        userSelect.erase(*it);
        continue;
      }
      markBufferHold(*it);
    }

    newSelects.clear();
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it){
      newSelects.insert(it->first);
    }

    // A recorder can lose its last seek point when a process masks the source, before the first
    // derived track arrives. Seek those late tracks from the requested recording head too.
    const bool restartRecordingSeek = processControlledRecording && !sentHeader && !buffer.size() && !newSelects.empty();
    if (oldSelects == newSelects && !restartRecordingSeek) { return false; }

    if (autoSeek || restartRecordingSeek) {
      buffer.clear();
      INFO_MSG("Automatically seeking to resume playback");
      if (!seekTargets.size()){
        initialSeek();
      }else{
        for (std::set<size_t>::iterator it = newSelects.begin(); it != newSelects.end(); it++){
          if (seekTargets.count(*it)){
            uint64_t target = seekTargets[*it];
            bool afterSent = false;
            // A track that waits at its end stands at the time of the last packet it sent; it resumes
            // after the packets it sent, also when its producer has written nothing new yet.
            const auto sent = lastSentMs.find(*it);
            if (sent != lastSentMs.end()) {
              if (target <= sent->second && target >= M.getLastms(*it)) { target = sent->second + 1; }
              afterSent = true;
            }
            seek(*it, target, false, afterSent);
          }else{
            if (buffer.getSyncMode()){
              uint64_t start = recordingTrackStart(*it, seekTargets.begin()->second);
              bool afterSent = false;
              // A video track that joins after the header starts at the keyframe of its GOP: the
              // frames before the next keyframe do not decode without it.
              if (sentHeader && addsLiveTracksMidStream() && M.getType(*it) == "video") {
                start = gopStart(*it, start);
              }
              // A track that comes back resumes after the last packet it sent, also when that was
              // its last packet.
              const auto sent = lastSentMs.find(*it);
              if (sent != lastSentMs.end() && start <= sent->second) {
                start = sent->second + 1;
                afterSent = true;
              }
              seek(*it, start, false, afterSent);
            }else{
              seek(*it, 0, false);
            }
          }
        }
      }
    }
    return true;
  }

  /// Clears the buffer, sets parseData to false, and generally makes not very much happen at all.
  void Output::stop(){
    buffer.clear();
    parseData = false;
  }

  ///Returns the timestamp of the next upcoming keyframe after thisPacket, or 0 if that cannot be determined (yet).
  uint64_t Output::nextKeyTime(){
    size_t trk = thisPacket.getTrackId();
    //If this is a video packet, we assume this is the main track and we don't look anything up
    if (M.getType(trk) != "video"){
      //For non-video packets, we get the main selected track
      trk = getMainSelectedTrack();
      //Unless that gives us an invalid track ID, then we fall back to the current track
      if (trk == INVALID_TRACK_ID){trk = thisPacket.getTrackId();}
    }
    //Abort if the track is not loaded
    if (!M.trackLoaded(trk)){return 0;}
    const DTSC::Keys &keys = M.getKeys(trk);
    //Abort if there are no keys
    if (!keys.getValidCount()){return 0;}
    //Get the key for the current time
    size_t keyNum = M.getKeyNumForTime(trk, thisTime);
    if (keyNum == INVALID_KEY_NUM){return 0;}
    if (keys.getEndValid() <= keyNum+1){return 0;}
    //Return the next key
    return keys.getTime(keyNum+1);
  }
  
  // A reload of the metadata can take a track away: an input that died is started again without its
  // tracks. The page lookups below answer for a missing track that it has no pages.

  uint64_t Output::pageNumForKey(size_t trackId, size_t keyNum){
    if (!M.trackLoaded(trackId)) { return INVALID_KEY_NUM; }
    const Util::RelAccX &tPages = M.pages(trackId);
    for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
      uint64_t pageNum = tPages.getInt("firstkey", i);
      if (pageNum > keyNum) continue;
      uint64_t pageKeys = tPages.getInt("keycount", i);
      if (keyNum > pageNum + pageKeys - 1) continue;
      uint64_t pageAvail = tPages.getInt("avail", i);
      return pageAvail == 0 ? INVALID_KEY_NUM : pageNum;
    }
    return INVALID_KEY_NUM;
  }

  /// Gets the highest page number available for the given trackId.
  uint64_t Output::pageNumMax(size_t trackId){
    if (!M.trackLoaded(trackId)) { return 0; }
    const Util::RelAccX &tPages = M.pages(trackId);
    uint64_t highest = 0;
    for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
      uint64_t pageNum = tPages.getInt("firstkey", i);
      if (pageNum > highest){highest = pageNum;}
    }
    return highest;
  }

  /// The page of a file stream that holds the given time, and the page after it (0 if none), whether
  /// they are loaded or not. Every page of a file exists from the start and its input loads them on
  /// demand, so the page after the open one is the next to read even while it is not loaded: the
  /// reader waits for it instead of reading on at a later page that happens to be loaded.
  void Output::filePagesForTime(size_t trackId, uint64_t time, size_t & currPage, size_t & nextPage) {
    currPage = 0;
    nextPage = 0;
    if (!M.trackLoaded(trackId)) { return; }
    const Util::RelAccX & tPages = M.pages(trackId);
    bool found = false;
    for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++) {
      if (!tPages.getInt("keycount", i)) { continue; }
      if (found && tPages.getInt("firsttime", i) > time) {
        nextPage = tPages.getInt("firstkey", i);
        return;
      }
      currPage = tPages.getInt("firstkey", i);
      found = true;
    }
  }

  /// The page of a file stream that holds the given key, whether it is loaded or not.
  size_t Output::filePageForKey(size_t trackId, size_t keyNum) {
    if (!M.trackLoaded(trackId)) { return INVALID_KEY_NUM; }
    const Util::RelAccX & tPages = M.pages(trackId);
    for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++) {
      const uint64_t firstKey = tPages.getInt("firstkey", i);
      if (firstKey <= keyNum && keyNum < firstKey + tPages.getInt("keycount", i)) { return firstKey; }
    }
    return INVALID_KEY_NUM;
  }

  /// How long a reader waits at the end of what was written of a page whose keys hold more parts.
  static const uint64_t PAGE_FILL_WAIT_MS = 5000;

  /// Whether the open page of a track has parts after its first readEnd bytes that are not on it
  /// yet: an input that loads a page on demand writes it packet by packet, so the end of what was
  /// written is no end of the page while its keys hold more parts than were written. A page this
  /// cannot be told about counts as complete.
  bool Output::pageHoldsMoreParts(size_t trackId, uint64_t readEnd) {
    std::map<size_t, IPC::sharedPage>::iterator cPage = curPage.find(trackId);
    if (cPage == curPage.end() || !cPage->second.mapped) { return false; }
    if (!M.trackLoaded(trackId)) { return false; }
    const Util::RelAccX & tPages = M.pages(trackId);
    uint64_t keyCount = 0;
    for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++) {
      if (tPages.getInt("firstkey", i) == currentPage[trackId]) {
        keyCount = tPages.getInt("keycount", i);
        break;
      }
    }
    if (!keyCount) { return false; }
    // Note: specifically does not apply limiter because these are page-related operations
    DTSC::Keys keys(M.getKeys(trackId, false));
    const size_t firstKey = currentPage[trackId];
    const size_t lastKey = firstKey + keyCount - 1;
    if (firstKey < keys.getFirstValid() || lastKey >= keys.getEndValid()) { return false; }
    const size_t pageParts = keys.getFirstPart(lastKey) + keys.getParts(lastKey) - keys.getFirstPart(firstKey);
    size_t written = 0;
    uint64_t offset = 0;
    while (offset < readEnd && offset + 8 <= cPage->second.len) {
      DTSC::Packet pkt(cPage->second.mapped + offset, 0, true);
      if (!pkt) { break; }
      offset += pkt.getDataLen();
      ++written;
    }
    return written < pageParts;
  }

  /// \brief Removes entries in the playlist based on age or a maximum number of segments allowed
  /// \param playlistBuffer: the contents of the playlist file. Will be edited to contain fewer entries if applicable
  /// \param targetAge: maximum age of a segment in seconds. If 0, will not remove segments based on age
  /// \param maxEntries: maximum amount of segments that are allowed to appear in the playlist
  ///                    If 0, will not remove segments based on the segment count
  /// \param segmentCount: current counter of segments that have been segmented as part of this stream
  /// \param segmentsRemoved: counter of segments that have been removed previously from the playlist
  /// \param curTime: the current local timestamp in milliseconds 
  /// \param targetDuration: value to fill in for the EXT-X-TARGETDURATION entry in the playlist
  /// \param playlistLocation: the location of the playlist, used to find the path to segments when removing them
  void Output::reinitPlaylist(std::string &playlistBuffer, uint64_t &targetAge, uint64_t &maxEntries,
                              uint64_t &segmentCount, uint64_t &segmentsRemoved, uint64_t &curTime,
                              std::string targetDuration, HTTP::URL &playlistLocation){
    std::string newBuffer;
    std::istringstream stream(playlistBuffer);
    std::string line;
    std::string curDateString;
    std::string curDurationString;
    // Quits early if we have no more segments we need to remove
    bool done = false;
    bool hasSegment = false;
    while (std::getline(stream, line)){
      if (!line.size()){continue;}
      // Copy the rest of the file as is
      if (done){
        newBuffer += line + "\n";
        continue;
      }
      // Ignore init fields
      if (strncmp(line.c_str(), "#EXTM3U", 7) == 0){continue;}
      if (strncmp(line.c_str(), "#EXT-X-VERSION", 14) == 0){continue;}
      if (strncmp(line.c_str(), "#EXT-X-PLAYLIST-TYPE", 20) == 0){continue;}
      if (strncmp(line.c_str(), "#EXT-X-TARGETDURATION", 21) == 0){continue;}
      if (strncmp(line.c_str(), "#EXT-X-MEDIA-SEQUENCE", 21) == 0){continue;}
      if (!hasSegment && strncmp(line.c_str(), "#EXT-X-DISCONTINUITY", 20) == 0){continue;}
      // Save current segment info
      if (strncmp(line.c_str(), "#EXTINF", 7) == 0){
        curDurationString = line;
        continue;
      }
      if (strncmp(line.c_str(), "#EXT-X-PROGRAM-DATE-TIME", 21) == 0){
        curDateString = line;
        continue;
      }
      // Pass along any other lines starting with a # character as is
      if (line[0] == '#'){
        newBuffer += line + "\n";
        continue;
      }
      // The current line should be a segment path at this point
      // If we are above the max segment count or age, ignore this segment and reset info fields
      if (maxEntries && (segmentCount - segmentsRemoved >= maxEntries)){
        HIGH_MSG("Dropping segment #%" PRIu64 " from the playlist due to the playlist reaching it's max size of %" PRIu64 " segments", segmentsRemoved, maxEntries);
        curDateString = "";
        curDurationString = "";
        segmentsRemoved++;
        if (!targetParams.count("nounlink")) {
          std::string segPath = playlistLocation.link(line).getFilePath();
          if (unlink(segPath.c_str())) {
            FAIL_MSG("Failed to remove segment at '%s'. Error: '%s'", segPath.c_str(), strerror(errno));
          } else {
            INFO_MSG("Removed segment at '%s'", segPath.c_str());
          }
        }
        continue;
      }
      if (targetAge && curTime && curDateString.size() > 25){
        uint64_t segmentDiff = Util::getUTCTimeDiff(curDateString.substr(25), curTime);
        if (segmentDiff > targetAge){
          HIGH_MSG("Dropping segment #%" PRIu64 " from the playlist due to old age (%" PRIu64 " s)", segmentsRemoved, segmentDiff);
          // If the segment is too old, ignore and reset fields
          curDurationString = "";
          curDateString = "";
          segmentsRemoved++;
          if (!targetParams.count("nounlink")) {
            std::string segPath = playlistLocation.link(line).getFilePath();
            if (unlink(segPath.c_str())) {
              FAIL_MSG("Failed to remove segment at '%s'. Error: '%s'", segPath.c_str(), strerror(errno));
            } else {
              INFO_MSG("Removed segment at '%s'", segPath.c_str());
            }
          }
          continue;
        }
      }
      hasSegment = true;
      // Write segment info to the new buffer
      if (curDateString.size()){
        newBuffer += curDateString + "\n";
        curDateString = "";
      }
      if (curDurationString.size()){
        newBuffer += curDurationString + "\n";
        curDurationString = "";
      }
      newBuffer += line + "\n";
      // If we reach this point, the conditions of max age and entries have been met
      done = true;
    }
    // Write out new init data to the playlist buffer
    playlistBuffer = "#EXTM3U\n#EXT-X-VERSION:3\n";
    // Set the playlist as immutable when segmenting a non-live input
    if (!M.getLive()){
      playlistBuffer += "#EXT-X-PLAYLIST-TYPE:VOD\n";
    // Set the playlist as append only when segmenting a live input without removing older entries
    } else if (!maxEntries && !targetAge){
      playlistBuffer += "#EXT-X-PLAYLIST-TYPE:EVENT\n";
    }
    // Else don't add a playlist type at all, as the playlist will not be append only or immutable
    playlistBuffer += "#EXT-X-TARGETDURATION:" + targetDuration + "\n#EXT-X-MEDIA-SEQUENCE:" + JSON::Value(segmentsRemoved).asString() + "\n";
    // Finally append the rest of the playlist
    playlistBuffer += newBuffer;
  }

  /// Returns whether the metadata page of the given track is loaded, reloading
  /// replaced pages first. A track that is valid but not loaded is having its
  /// page replaced by the writer; this waits up to 5 seconds for the replacement.
  bool Output::waitForTrackLoaded(size_t trackId) {
    if (M.trackLoaded(trackId)) { return true; }
    meta.reloadReplacedPagesIfNeeded();
    for (size_t tries = 0; tries < 100 && keepGoing() && trackAwaitingReload(M, trackId); ++tries) {
      Util::wait(50);
      meta.reloadReplacedPagesIfNeeded();
    }
    return M.trackLoaded(trackId);
  }

  /// Loads the page for the given trackId and keyNum into memory.
  /// Overwrites any existing page for the same trackId.
  /// Automatically calls thisPacket.null() if necessary.
  void Output::loadPageForKey(size_t trackId, size_t keyNum){
    if (!M.trackValid(trackId)){
      WARN_MSG("Load for track %zu key %zu aborted - track does not exist", trackId, keyNum);
      return;
    }
    if (!waitForTrackLoaded(trackId)) {
      WARN_MSG("Load for track %zu key %zu aborted - track metadata is not loaded", trackId, keyNum);
      return;
    }
    // Note: specifically does not apply the limiter because pages must not be limited-based
    DTSC::Keys keys = M.getKeys(trackId, false);
    if (!keys.getValidCount()){
      WARN_MSG("Load for track %zu key %zu aborted - track is empty", trackId, keyNum);
      return;
    }
    if (!meta.getLive() && keyNum >= keys.getEndValid()) {
      INFO_MSG("Load for track %zu key %zu aborted, is >= %zu", trackId, keyNum, keys.getEndValid());
      invalidateDataPage(trackId);
      curPage.erase(trackId);
      currentPage.erase(trackId);
      return;
    }
    uint64_t micros = Util::getMicros();
    VERYHIGH_MSG("Loading track %zu, containing key %zu", trackId, keyNum);
    uint32_t timeout = 0;
    uint32_t pageNum = pageNumForKey(trackId, keyNum);
    while (keepGoing() && pageNum == INVALID_KEY_NUM){
      if (!timeout){HIGH_MSG("Requesting page with key %zu:%zu", trackId, keyNum);}
      ++timeout;
      //Time out after 15 seconds
      if (timeout > 300){
        FAIL_MSG("Timeout while waiting for requested key %zu for track %zu. Aborting.", keyNum, trackId);
        invalidateDataPage(trackId);
        curPage.erase(trackId);
        currentPage.erase(trackId);
        return;
      }
      if (!userSelect.count(trackId) || !userSelect[trackId]){
        WARN_MSG("Loading page for non-selected track %zu", trackId);
      }else{
        userSelect[trackId].setKeyNum(keyNum);
      }

      stats(true);
      // Nothing reads the connection while waiting, so a viewer who left is only seen by asking.
      if (!isRecording() && viewerLeft()) {
        INFO_MSG("Viewer left while waiting for key %zu of track %zu", keyNum, trackId);
        return;
      }
      playbackSleep(50);
      meta.reloadReplacedPagesIfNeeded();
      if (!waitForTrackLoaded(trackId)) {
        WARN_MSG("Load for track %zu key %zu aborted - track is gone", trackId, keyNum);
        invalidateDataPage(trackId);
        curPage.erase(trackId);
        currentPage.erase(trackId);
        return;
      }
      pageNum = pageNumForKey(trackId, keyNum);
    }

    if (!keepGoing()){
      INFO_MSG("Aborting page load due to shutdown");
      return;
    }

    if (!userSelect.count(trackId) || !userSelect[trackId]){
      WARN_MSG("Loading page for non-selected track %zu", trackId);
    }else{
      userSelect[trackId].setKeyNum(keyNum);
    }

    stats(true);

    if (currentPage.count(trackId) && currentPage[trackId] == pageNum && curPage.count(trackId) && curPage[trackId].mapped) {
      return;
    }
    invalidateDataPage(trackId);
    char id[NAME_BUFFER_SIZE];
    snprintf(id, NAME_BUFFER_SIZE, SHM_TRACK_DATA, streamName.c_str(), trackId, pageNum);
    curPage[trackId].init(id, DEFAULT_DATA_PAGE_SIZE);
    if (!(curPage[trackId].mapped)){
      FAIL_MSG("Initializing page %s failed", curPage[trackId].name.c_str());
      curPage.erase(trackId);
      currentPage.erase(trackId);
      return;
    }
    currentPage[trackId] = pageNum;
    micros = Util::getMicros(micros);
    if (micros > 2000000){
      INFO_MSG("Page %s loaded for %s in %.2fms", id, streamName.c_str(), micros/1000.0);
    }else{
      VERYHIGH_MSG("Page %s loaded for %s in %.2fms", id, streamName.c_str(), micros/1000.0);
    }
  }

  /// Return the current time of the media buffer, or 0 if no buffer available.
  uint64_t Output::currentTime(){
    if (!buffer.size()){return 0;}
    return buffer.begin()->time;
  }

  /// Return the intended target current time of the media buffer (as opposed to actual)
  /// This takes into account the current playback speed as well as the maxSkipAhead setting.
  uint64_t Output::targetTime(){
    if (!realTime){return currentTime();}
    return ((thisBootMs - timingBootMs) * 1000) / realTime + timingMdiaMs + maxSkipAhead;
  }

  /// Return the start time of the selected tracks.
  /// Returns the start time of earliest track if nothing is selected.
  /// Returns zero if no tracks exist.
  uint64_t Output::startTime(){
    std::set<size_t> validTracks = M.getValidTracks();
    if (!validTracks.size()){return 0;}
    uint64_t start = 0xFFFFFFFFFFFFFFFFull;
    uint64_t nonMetaStart = 0xFFFFFFFFFFFFFFFFull;
    if (userSelect.size()){
      for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
        // A selected track whose metadata page is not loaded has no bounds to read yet.
        if (!M.trackLoaded(it->first)) { continue; }
        if (start > M.getFirstms(it->first)) { start = M.getFirstms(it->first); }
        if (M.getType(it->first) != "meta" && nonMetaStart > M.getFirstms(it->first)) {
          nonMetaStart = M.getFirstms(it->first);
        }
      }
    }else{
      for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
        if (start > M.getFirstms(*it)){start = M.getFirstms(*it);}
      }
    }
    return nonMetaStart != 0xFFFFFFFFFFFFFFFFull ? nonMetaStart: start;
  }

  /// Return the end time of the selected tracks, or 0 if unknown or live.
  /// Returns the end time of latest track if nothing is selected.
  /// Returns zero if no tracks exist.
  uint64_t Output::endTime() {
    uint64_t end = 0;
    if (userSelect.size()) {
      for (const auto & it : userSelect) {
        if (M.trackLoaded(it.first) && end < M.getLastms(it.first)) { end = meta.getLastms(it.first); }
      }
    } else {
      for (const auto & T : M.getValidTracks()) {
        if (end < meta.getLastms(T)) { end = meta.getLastms(T); }
      }
    }
    return end;
  }

  /// Prepares all tracks from selectedTracks for seeking to the specified ms position.
  void Output::seekKeyframesIn(unsigned long long pos, unsigned long long maxDelta){
    sought = true;
    lastSentMs.clear();
    if (!isInitialized){initialize();}
    buffer.clear();
    thisPacket.null();
    MEDIUM_MSG("Seeking keyframes near %llums, max delta of %llu", pos, maxDelta);
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      if (!M.getValidTracks().count(it->first)){continue;}
      uint64_t time = M.getTimeForKeyIndex(it->first, M.getKeyIndexForTime(it->first, pos));
      uint64_t timeDelta = M.getTimeForKeyIndex(it->first, M.getKeyIndexForTime(it->first, pos + maxDelta));
      if (time >= (pos - maxDelta)){
        pos = time;
      }else if (timeDelta >= (pos - maxDelta)){
        pos = timeDelta;
      }
      seek(it->first, pos, false);
    }
  }

  /// Sets timingBootMs and timingMdiaMs so that currTime would play at the current time
  void Output::resetTiming(uint64_t currTime) {
    timingBootMs = thisBootMs;
    timingMdiaMs = currTime;
  }

  /// Prepares all tracks from selectedTracks for seeking to the specified ms position.
  /// If toKey is true, clips the seek to the nearest keyframe if the main track is a video track.
  bool Output::seek(uint64_t pos, bool toKey){
    const bool restoreDrainedTracks = !vodDrainedTracks.empty();
    vodDrainedTracks.clear();
    liveEndedTracks.clear();
    lastSentMs.clear();
    if (sought) { totalPlaytime += lastPacketTime - lastSeekPos; }
    if (!isInitialized){initialize();}
    buffer.clear();
    thisPacket.null();
    if (!M){return false;}
    // A user seek can return to a video whose tail ended before the audio. Reselect with
    // no buffered seek target so the restored tracks start at this requested position.
    if (restoreDrainedTracks && !M.getLive()) { selectDefaultTracks(); }
    if (toKey){
      size_t mainTrack = getMainSelectedTrack();
      if (mainTrack == INVALID_TRACK_ID){
        WARN_MSG("Sync-seeking impossible (main track invalid); performing regular seek instead");
        return seek(pos);
      }
      if (M.getType(mainTrack) == "video"){
        DTSC::Keys keys(M.getKeys(mainTrack));
        if (!keys.getValidCount()){
          FAIL_MSG("Attempted seek on empty track %zu", mainTrack);
          return false;
        }
        // Snap to the keyframe's exact starting time
        pos = keys.getTime(keys.getIndexForTime(pos));
      }
    }
    MEDIUM_MSG("Seeking to %" PRIu64 "ms (%s)", pos, toKey ? "sync" : "direct");
    lastSeekPos = pos;
    sought = true;
    std::set<size_t> seekTracks;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      if (M.trackLoaded(it->first)) {
        seekTracks.insert(it->first);
        INFO_MSG("Track %zu seekable", it->first);
      } else {
        INFO_MSG("Track %zu not loaded", it->first);
      }
    }
    //Seek all seek positions, first
    for (std::set<size_t>::iterator it = seekTracks.begin(); it != seekTracks.end(); it++){
      if (userSelect[*it]){
        userSelect[*it].setKeyNum(M.getKeyNumForTime(*it, pos));
      }
    }
    bool ret = seekTracks.size();
    for (const size_t T : seekTracks) { ret &= seek(T, recordingTrackStart(T, pos), false); }

    resetTiming(currentTime());

    return ret;
  }

  /// Limits playback or a recording to [start, stop). A requested start snaps to a video keyframe's
  /// decode time and presents by that keyframe's composition offset later; every other track then
  /// covers the same presentation interval, ending at its own limited end.
  void Output::applyRangeLimiter(uint64_t start, uint64_t stop, bool requestedStart) {
    meta.applyLimiter(start, stop);
    const size_t mainTrack = getMainSelectedTrack();
    if (!requestedStart || mainTrack == INVALID_TRACK_ID || M.getType(mainTrack) != "video") { return; }
    DTSC::Keys keys(M.getKeys(mainTrack, false));
    const uint32_t key = M.getKeyNumForTime(mainTrack, start);
    const int64_t offset = key == INVALID_KEY_NUM ? 0 : DTSC::Parts(M, mainTrack).getOffset(keys.getFirstPart(key));
    for (const auto & track : userSelect) {
      if (M.getType(track.first) != "video") { meta.setLimiterShift(track.first, offset > 0 ? uint64_t(offset) : 0); }
    }
  }

  /// True when a playback range of a live source still waits for media up to its stop, but the
  /// source has not advanced for liveRangeStallMs: a DVR that publishes long segments, or a
  /// replica pulling one, has nothing more until its next segment, long after the viewer's reply.
  bool Output::rangeSourceStalled() {
    if (isRecording() || !targetParams.count("stop") || !M.getLive()) { return false; }
    const size_t mainTrack = getMainSelectedTrack();
    if (mainTrack == INVALID_TRACK_ID) { return false; }
    const uint64_t nowMs = M.getNowms(mainTrack);
    if (!rangeProgressBootMs || nowMs != rangeNowMs) {
      rangeNowMs = nowMs;
      rangeProgressBootMs = Util::bootMS();
      return false;
    }
    return Util::bootMS() - rangeProgressBootMs >= liveRangeStallMs;
  }

  /// How far the latest-ending selected track's range runs past the limiter's stop.
  uint64_t Output::rangeShift() const {
    uint64_t shift = 0;
    for (const auto & track : userSelect) { shift = std::max(shift, M.getLimiterShift(track.first)); }
    return shift;
  }

  /// Whether what this output writes of a track starts at the first packet the track ever had, so
  /// it has the priming its codec delay covers. A live track starts where its last seek did. Output
  /// of a file is sized before any seek, so there it is the whole track unless a range limits it.
  bool Output::includesFirstPacket(size_t tid) const {
    if (M.getLive()) { return startsAtFirstPacket(tid); }
    const DTSC::Keys limited(M.getKeys(tid));
    const DTSC::Keys all(M.keys(tid));
    return limited.getValidCount() && !all.getFirstValid() &&
      limited.getTime(limited.getFirstValid()) == all.getTime(all.getFirstValid());
  }

  /// Where a seek to pos starts a track. A non-video track of a range starts where the range's
  /// keyframe presents (see applyRangeLimiter). A recording that has not written its header yet
  /// starts a video track at its keyframe at or before pos, so one whose keyframes are not aligned
  /// with the track pos came from (a transcoded rendition next to its source) starts with a
  /// keyframe instead of mid-GOP. Such a recording that starts at the buffer head starts a
  /// non-video track one packet before pos. Any other track starts at pos.
  uint64_t Output::recordingTrackStart(size_t tid, uint64_t pos) {
    if (!M.trackLoaded(tid)) { return pos; }
    if (M.getType(tid) != "video") {
      const uint64_t shift = M.getLimiterShift(tid);
      if (shift || !isRecordingToFile || sentHeader || M.hasEmbeddedFrames(tid)) { return pos + shift; }
      // A file recording that starts at the buffer head also keeps the last packet before the
      // video starts. AAC decodes each frame together with the one before it, and an MP4 source
      // puts the AAC priming packet there, just before its first keyframe.
      const size_t mainTrack = getMainSelectedTrack();
      if (!pos || mainTrack == INVALID_TRACK_ID || mainTrack == tid || M.getType(mainTrack) != "video") { return pos; }
      DTSC::Keys mainKeys(M.getKeys(mainTrack));
      if (!mainKeys.getValidCount() || mainKeys.getTime(mainKeys.getFirstValid()) != pos) { return pos; }
      const uint32_t keyNum = M.getKeyNumForTime(tid, pos - 1);
      if (keyNum == INVALID_KEY_NUM) { return pos; }
      DTSC::Keys keys(M.getKeys(tid));
      uint64_t start = keys.getTime(keyNum);
      if (start >= pos) { return pos; }
      // A live seek to 0 without sync mode means "the middle of the buffer".
      if (!start && M.getLive() && !buffer.getSyncMode()) { return pos; }
      DTSC::Parts parts(M, tid);
      const size_t endPart = keys.getFirstPart(keyNum) + keys.getParts(keyNum);
      for (size_t part = keys.getFirstPart(keyNum); part + 1 < endPart; ++part) {
        const uint64_t next = start + parts.getDuration(part);
        if (next >= pos) { break; }
        start = next;
      }
      return start;
    }
    if (!isRecordingToFile || sentHeader) { return pos; }
    const uint32_t keyNum = M.getKeyNumForTime(tid, pos);
    if (keyNum == INVALID_KEY_NUM) { return pos; }
    const uint64_t keyTime = DTSC::Keys(M.getKeys(tid)).getTime(keyNum);
    return keyTime < pos ? keyTime : pos;
  }

  /// The time of the keyframe that starts the GOP of video track tid that pos falls in, or pos
  /// itself when the track has no frame at pos: its video starts later or, in a VoD source, ended
  /// before. A recording that starts there keeps the media of its other tracks from pos on. The
  /// last key of a live track still grows, so it covers every later pos.
  uint64_t Output::gopStart(size_t tid, uint64_t pos) const {
    DTSC::Keys keys(M.getKeys(tid));
    if (!keys.getValidCount()) { return pos; }
    const uint32_t key = M.getKeyIndexForTime(tid, pos);
    const uint64_t keyTime = keys.getTime(key);
    if (keyTime >= pos) { return pos; }
    const bool lastKey = key + 1 >= keys.getEndValid();
    if (pos < keyTime + keys.getDuration(key) || (lastKey && (M.getLive() || pos <= M.getLastms(tid)))) {
      return keyTime;
    }
    return pos;
  }

  bool Output::seek(size_t tid, uint64_t pos, bool getNextKey, bool resumeAfterSent) {
    if (!M.trackValid(tid)){
      MEDIUM_MSG("Aborting seek to %" PRIu64 "ms in track %zu: Invalid track id.", pos, tid);
      userSelect.erase(tid);
      trackSelectionChanged();
      return false;
    }
    if (!waitForTrackLoaded(tid)) {
      WARN_MSG("Aborting seek to %" PRIu64 "ms in track %zu: track metadata is not loaded", pos, tid);
      userSelect.erase(tid);
      trackSelectionChanged();
      return false;
    }
    if (!userSelect.count(tid) || !userSelect[tid]){
      WARN_MSG("Aborting seek to %" PRIu64 "ms in track %zu: user select failure (%s)", pos, tid, userSelect.count(tid)?"not connected":"not selected");
      userSelect.erase(tid);
      trackSelectionChanged();
      return false;
    }

    HIGH_MSG("Seeking for pos %" PRIu64, pos);
    // A live track resumed after the packets it sent waits for its next packet as a ghost entry at the
    // end of its data, so it does not block the other tracks here while its producer writes no data yet.
    const bool waitPastEnd = resumeAfterSent && meta.getLive();
    const uint64_t wantedPos = pos;
    if (!waitPastEnd &&
        seekWaitsForTrack(meta.getLive(), M.isClaimed(tid), M.getResumeUntil(tid) > Util::bootMS(), meta.getNowms(tid), pos)) {
      unsigned int maxTime = 0;
      while (meta.getNowms(tid) < pos && myConn && ++maxTime <= 20 && keepGoing()){
        Util::wait(500);
        stats();
      }
    }

    // Snap to end of track if past end
    if (meta.getNowms(tid) < pos) { pos = meta.getNowms(tid); }

    DTSC::Keys keys(M.getKeys(tid));
    if (M.getLive() && !pos && !buffer.getSyncMode()){
      uint64_t tmpTime = (M.getFirstms(tid) + M.getLastms(tid))/2;
      uint32_t tmpKey = M.getKeyNumForTime(tid, tmpTime);
      pos = keys.getTime(tmpKey);
    }
    uint32_t keyNum = M.getKeyNumForTime(tid, pos);
    if (keyNum == INVALID_KEY_NUM){
      FAIL_MSG("Attempted seek on empty track %zu", tid);
      return false;
    }
    uint64_t actualKeyTime = keys.getTime(keyNum);
    HIGH_MSG("Seeking to track %zu key %" PRIu32 " => time %" PRIu64, tid, keyNum, pos);
    lastReceive = thisBootMs;
    if (actualKeyTime > pos){
      pos = actualKeyTime;
      userSelect[tid].setKeyNum(keyNum);
    }
    if (M.hasEmbeddedFrames(tid)){
      Util::sortedPageInfo tmp;
      tmp.tid = tid;
      tmp.offset = 0;
      tmp.partIndex = keyNum;
      tmp.time = actualKeyTime;
      tmp.ghostPacket = false;
      buffer.insert(tmp);
      INFO_MSG("Sought to #%zu, T %" PRIu64, tmp.partIndex, tmp.time);
      return true;
    }
    loadPageForKey(tid, keyNum + (getNextKey ? 1 : 0));
    if (!curPage.count(tid) || !curPage[tid].mapped){
      //Sometimes the page load fails because of a connection loss to the user. This is fine.
      if (keepGoing()){
        WARN_MSG("Aborting seek to %" PRIu64 "ms in track %zu: not available.", pos, tid);
        userSelect.erase(tid);
        trackSelectionChanged();
      }
      return false;
    }
    Util::sortedPageInfo tmp;
    tmp.tid = tid;
    tmp.offset = 0;
    tmp.partIndex = 0;
    DTSC::Packet tmpPack;
    tmpPack.reInit(curPage[tid].mapped + tmp.offset, 0, true);
    tmp.time = tmpPack.getTime();
    char *mpd = curPage[tid].mapped;
    uint64_t nowMs = M.getNowms(tid);
    // The snapped position finds the page; a resumed track reads on to its wanted position, past
    // its last packet when the track ends before it.
    const uint64_t scanPos = waitPastEnd ? std::max(pos, wantedPos) : pos;
    while (tmp.time < scanPos && tmpPack) {
      tmp.offset += tmpPack.getDataLen();
      tmpPack.reInit(mpd + tmp.offset, 0, true);
      if (!tmpPack){
        nowMs = M.getNowms(tid);
        if (M.getLastms(tid) <= tmp.time && (nowMs > tmp.time || waitPastEnd)) {
          // Okay, we're awaiting more data, let's insert a ghost packet instead.
          break;
        }
        uint64_t timeOut = Util::bootMS() + 10000;
        while (Util::bootMS() < timeOut && !tmpPack){
          Util::sleep(50);
          tmpPack.reInit(mpd + tmp.offset, 0, true);
        }
        if (!tmpPack){
          WARN_MSG("Aborting seek to %" PRIu64 "ms in track %zu: timeout", pos, tid);
          userSelect.erase(tid);
          trackSelectionChanged();
          return false;
        }
      }
      tmp.time = tmpPack.getTime();
    }
    if (tmpPack){
      tmp.ghostPacket = false;
      HIGH_MSG("Sought to time %" PRIu64 " in %s", tmp.time, curPage[tid].name.c_str());
      tmp.partIndex = M.getPartIndex(tmpPack.getTime(), tmp.tid);
      buffer.insert(tmp);
      // Whether this starts at the very first packet the track ever had (see startsAtFirstPacket).
      const DTSC::Keys allKeys(M.keys(tid));
      if (!allKeys.getFirstValid() && allKeys.getValidCount() && tmp.time == allKeys.getTime(0)) {
        fromFirstPacket.insert(tid);
      } else {
        fromFirstPacket.erase(tid);
      }
      return true;
    }
    fromFirstPacket.erase(tid);
    tmp.partIndex = M.getPartIndex(nowMs, tmp.tid);
    tmp.ghostPacket = true;
    tmp.unavailable = true;
    tmp.time = nowMs;
    buffer.insert(tmp);
    return true;
  }

  uint64_t Output::getInitialSeekPosition() {
    uint64_t seekPos = 0;
    if (meta.getLive()) {
      bool sync = getSyncMode();
      size_t mainTrack = getMainSelectedTrack();
      if (mainTrack == INVALID_TRACK_ID && (mainTrack = meta.mainTrack()) == INVALID_TRACK_ID) {
        WARN_MSG("No valid main track, seeking to position zero");
        return 0;
      }
      if (!M.trackLoaded(mainTrack)) {
        WARN_MSG("Main track %zu not loaded, seeking to position zero", mainTrack);
        return 0;
      }
      DTSC::Keys keys(M.getKeys(mainTrack));
      if (!keys.getValidCount()) {
        WARN_MSG("Main track has no keyframes, seeking to position zero");
        return 0;
      }
      // Every consumer of a process-controlled stream (the recording AND the
      // transcode processes feeding it) needs the job's whole timeline: start
      // at the oldest keyframe instead of the live point. A consumer that
      // attaches after stream boot would otherwise silently skip the head —
      // for a transcode process that means the renditions never cover the
      // start of the source and the artifact stops being video-leading. An
      // explicit recstart/recstartunix still overrides this in initialSeek's
      // recording branch.
      if (processingControlledRealtime()) {
        uint64_t headPos = keys.getTime(keys.getFirstValid());
        INFO_MSG("Process-controlled stream consumer: starting at buffer head " PRETTY_PRINT_MSTIME, PRETTY_ARG_MSTIME(headPos));
        return headPos;
      }
      // seek to the newest keyframe, unless that is <5s, then seek to the oldest keyframe
      uint32_t firstKey = keys.getFirstValid();
      uint32_t lastKey = keys.getEndValid() - 1;
      uint64_t mKa = M.getMinKeepAway(mainTrack);
      bool waitForKey = targetParams.count("waitkey");
      if (waitForKey){
        maxSkipAhead = 1;
        while (keys.getTime(lastKey) + needsLookAhead + mKa + 100 < meta.getNowms(mainTrack) && keepGoing()){
          Util::wait(25);
          firstKey = keys.getFirstValid();
          lastKey = keys.getEndValid() - 1;
        }
      }
      // Seek to approx middle if desync mode, seek to approx end for sync mode
      for (int64_t i = sync ? lastKey : (lastKey - (lastKey - firstKey) / 2); i >= firstKey; i--) {
        seekPos = keys.getTime(i);
        // if we're near the start, go further back if possible
        if (!waitForKey && seekPos < 5000){continue;}
        // If this keyframe is too close to the live point, go further back if possible
        if (meta.getNowms(mainTrack) < seekPos + needsLookAhead + mKa){
          if (!waitForKey){continue;}
          // Sleep until needsLookAhead and mKa are satisfied.
          int64_t sleepTime = 0;
          do {
            Util::wait(sleepTime);
            sleepTime = (seekPos + needsLookAhead + mKa) - meta.getNowms(mainTrack);
          } while(sleepTime > 0 && keepGoing());
          firstKey = keys.getFirstValid();
        }
        bool good = true;
        // check if all tracks have data for this point in time
        for (std::map<size_t, Comms::Users>::iterator ti = userSelect.begin(); ti != userSelect.end(); ++ti){
          if (mainTrack == ti->first){continue;}// skip self
          if (!M.trackLoaded(ti->first)) {
            HIGH_MSG("Skipping track %zu, not in tracks", ti->first);
            continue;
          } // ignore missing tracks
          if (meta.getNowms(ti->first) == M.getFirstms(ti->first)){
            HIGH_MSG("Skipping track %zu, last equals first", ti->first);
            continue;
          }// ignore point-tracks
          if (M.getNowms(ti->first) < seekPos + needsLookAhead + M.getMinKeepAway(ti->first)){
            if (!waitForKey){
              good = false;
              break;
            }
            // Sleep until needsLookAhead and mKa are satisfied.
            int64_t sleepTime = 0;
            do {
              Util::wait(sleepTime);
              sleepTime = (seekPos + needsLookAhead + mKa) - meta.getNowms(mainTrack);
            } while(sleepTime > 0 && keepGoing());
            firstKey = keys.getFirstValid();
          }
          HIGH_MSG("Track %zu is good", ti->first);
        }
        // if yes, seek here
        if (good){break;}
      }
    }
    return seekPos;
  }

  /// This function decides where in the stream initial playback starts.
  /// The default implementation calls seek(0) for VoD.
  /// For live, it seeks to the last sync'ed keyframe of the main track, no closer than
  /// needsLookAhead+minKeepAway ms from the end. Unless lastms < 5000, then it seeks to the first
  /// keyframe of the main track. Aborts if there is no main track or it has no keyframes.
  void Output::initialSeek(bool dryRun) {
    if (!meta) { return; }
    meta.removeLimiter();
    rangeProgressBootMs = 0;
    if (isRecordingToFile && M) { recordingSourceWasLive = M.getLive(); }
    uint64_t seekPos = getInitialSeekPosition();
    /*LTS-START*/
    if (isRecordingToFile){
      if (M.getLive()){
        MEDIUM_MSG("Stream currently contains data from " PRETTY_PRINT_MSTIME " to " PRETTY_PRINT_MSTIME, PRETTY_ARG_MSTIME(startTime()), PRETTY_ARG_MSTIME(endTime()));
      }
      // Overwrite recstart/recstop with recstartunix/recstopunix if set
      if (M.getLive() && (
          targetParams.count("recstartunix") || targetParams.count("recstopunix") ||
          targetParams.count("startunix") || targetParams.count("stopunix") ||
          targetParams.count("unixstart") || targetParams.count("unixstop")
      )){
        uint64_t zUTC = M.getUTCOffset();
        if (!zUTC){
          if (!M.getLive()){
            WARN_MSG("Attempting to set unix-based start/stop time for a VoD asset without known UTC timestamp! This will likely not work as you expect, since we have nothing to base the timestamps on");
          }else{
            zUTC = M.getBootMsOffset() + Util::getGlobalConfig("systemBoot").asInt();
          }
        }
        if (targetParams.count("recstartunix")){
          int64_t startUnix = atoll(targetParams["recstartunix"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (startUnix <= 36000000){startUnix += Util::unixMS();}
          targetParams["recstart"] = JSON::Value(startUnix - zUTC).asString();
        }
        if (targetParams.count("recstopunix")){
          int64_t stopUnix = atoll(targetParams["recstopunix"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (stopUnix <= 36000000){stopUnix += Util::unixMS();}
          targetParams["recstop"] = JSON::Value(stopUnix - zUTC).asString();
        }
        if (targetParams.count("unixstart")){
          int64_t startUnix = atoll(targetParams["unixstart"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (startUnix <= 36000000){startUnix += Util::unixMS();}
          targetParams["recstart"] = JSON::Value(startUnix - zUTC).asString();
        }
        if (targetParams.count("unixstop")){
          int64_t stopUnix = atoll(targetParams["unixstop"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (stopUnix <= 36000000){stopUnix += Util::unixMS();}
          targetParams["recstop"] = JSON::Value(stopUnix - zUTC).asString();
        }
        if (targetParams.count("startunix")){
          int64_t startUnix = atoll(targetParams["startunix"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (startUnix <= 36000000){startUnix += Util::unixMS();}
          targetParams["recstart"] = JSON::Value(startUnix - zUTC).asString();
        }
        if (targetParams.count("stopunix")){
          int64_t stopUnix = atoll(targetParams["stopunix"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (stopUnix <= 36000000){stopUnix += Util::unixMS();}
          targetParams["recstop"] = JSON::Value(stopUnix - zUTC).asString();
        }
      }
      //Autoconvert start/stop to recstart/recstop to improve usability
      if (targetParams.count("start") && !targetParams.count("recstart")){targetParams["recstart"] = targetParams["start"];}
      if (targetParams.count("stop") && !targetParams.count("recstop")){targetParams["recstop"] = targetParams["stop"];}
      // Check recstart/recstop for correctness
      if (targetParams.count("recstop")){
        uint64_t endRec = atoll(targetParams["recstop"].c_str());
        if (endRec < startTime()){
          onFail("Entire recording range is in the past", true);
          return;
        }
      }
      if (targetParams.count("recstart") && atoll(targetParams["recstart"].c_str()) != 0){
        int64_t startRec = atoll(targetParams["recstart"].c_str());
        if (startRec < 0){startRec = 0;}
        if (startRec > endTime()){
          if (!M.getLive()){
            onFail("Recording start past end of non-live source", true);
            return;
          }
        }
        if (startRec < startTime()){
          startRec = startTime();
          WARN_MSG("Record begin at %lld ms not available, starting at %" PRIu64
                   " ms instead", atoll(targetParams["recstart"].c_str()), startRec);
          targetParams["recstart"] = JSON::Value(startRec).asString();
        }
        size_t mainTrack = getMainSelectedTrack();
        if (mainTrack != INVALID_TRACK_ID && M.getType(mainTrack) == "video"){
          seekPos = gopStart(mainTrack, startRec);
          if (seekPos != startRec){
            INFO_MSG("Shifting recording start from %" PRIu64 " to %" PRIu64 " so that it starts with a keyframe", startRec, seekPos);
          }
        }else{
          seekPos = startRec;
        }
      }
      
      // Wait for the stream to catch up to the starttime
      uint64_t streamAvail = endTime();
      uint64_t lastUpdated = Util::getMS();
      if (seekPos > streamAvail){
        INFO_MSG("Waiting for stream to reach recording starting point. Recording will start in " PRETTY_PRINT_TIME, PRETTY_ARG_TIME((seekPos - streamAvail) / 1000));
        while (Util::getMS() - lastUpdated < 10000 && seekPos > streamAvail && keepGoing()){
          Util::sleep(250);
          meta.reloadReplacedPagesIfNeeded();
          if (endTime() > streamAvail){
            stats();
            streamAvail = endTime();
            lastUpdated = Util::getMS();
          }
        }
      }
      {
        // A recording starts at the first media of its tracks at the earliest, also when the
        // video of a source starts after that.
        if (seekPos < startTime()) { seekPos = startTime(); }
        size_t mainTrack = getMainSelectedTrack();
        if (mainTrack != INVALID_TRACK_ID && M.getType(mainTrack) == "video"){
          uint64_t preSeekPos = seekPos;
          seekPos = gopStart(mainTrack, seekPos);
          if (seekPos != preSeekPos){
            INFO_MSG("Shifting recording start from %" PRIu64 " to %" PRIu64 " so that it starts with a keyframe", preSeekPos, seekPos);
          }
        }
      }
      if (targetParams.count("split")){
        long long endRec = atoll(targetParams["split"].c_str()) * 1000;
        INFO_MSG("Will split recording every %lld seconds", atoll(targetParams["split"].c_str()));
        targetParams["nxt-split"] = JSON::Value((int64_t)(seekPos + endRec)).asString();
      }
      // Duration to record in seconds. Overrides recstop.
      if (targetParams.count("duration")){
        int64_t endRec;
        endRec = seekPos + atoll(targetParams["duration"].c_str()) * 1000;
        targetParams["recstop"] = JSON::Value(endRec).asString();
        if (endRec < 0 || endRec < startTime()){
          onFail("Entire recording range is in the past", true);
          return;
        }
      }
      // Print calculated start and stop time
      INFO_MSG("Recording will start at timestamp " PRETTY_PRINT_MSTIME, PRETTY_ARG_MSTIME(seekPos)); 
      if (targetParams.count("recstop")){
        INFO_MSG("Recording will stop at timestamp " PRETTY_PRINT_MSTIME, PRETTY_ARG_MSTIME(atoll(targetParams["recstop"].c_str())));
      }
      // If we have a stop position and it's within available range,
      // apply a limiter to the stream to make it appear like a VoD asset
      if (targetParams.count("recstop") || !M.getLive()){
        size_t mainTrack = getMainSelectedTrack();
        if (mainTrack != INVALID_TRACK_ID){
          // An unbounded file recording includes the final sample and longer audio tracks.
          // Lastms is the main track's last timestamp, not the source's exclusive end.
          uint64_t stopPos = 0xFFFFFFFFFFFFFFFFull;
          if (targetParams.count("recstop")){stopPos = atoll(targetParams["recstop"].c_str());}
          if (!M.getLive() || stopPos <= M.getLastms(mainTrack)) {
            applyRangeLimiter(seekPos, stopPos, targetParams.count("recstart"));
          }
        }
      }
    }else{
      if (M.getLive() && targetParams.count("pushdelay")){
        INFO_MSG("Converting pushdelay syntax into corresponding recstart+realtime options");

        uint64_t delayTime = JSON::Value(targetParams["pushdelay"]).asInt()*1000; 
        if (endTime() - startTime() < delayTime){
          uint64_t waitTime = delayTime - (endTime() - startTime());
          uint64_t waitTarget = Util::bootMS() + waitTime;
          INFO_MSG("Waiting for buffer to fill up: waiting %" PRIu64 "ms", waitTime);
          while (Util::bootMS() < waitTarget && keepGoing()){
            Util::sleep(250);
            thisBootMs = Util::bootMS();
            meta.reloadReplacedPagesIfNeeded();
            stats();
          }
          if (endTime() - startTime() < delayTime){
            WARN_MSG("Waited for %" PRIu64 "ms, but buffer still too small for a push delay of %" PRIu64 "ms. Doing the best we can.", waitTime, delayTime);
          }
        }
        if (endTime() < delayTime){
          INFO_MSG("Waiting for stream to reach playback starting point. Current last ms is '%" PRIu64 "'", endTime());
          while (endTime() < delayTime && keepGoing()){Util::wait(250);}
        }
        targetParams["start"] = JSON::Value(endTime() - delayTime).asString();
        targetParams["realtime"] = "1"; //force real-time speed
        maxSkipAhead = 1;
      }
      if (targetParams.count("startunix") || targetParams.count("stopunix")){
        uint64_t zUTC = M.getUTCOffset();
        if (!zUTC){
          if (!M.getLive()){
            WARN_MSG("Attempting to set unix-based start/stop time for a VoD asset without known UTC timestamp! This will likely not work as you expect, since we have nothing to base the timestamps on");
          }else{
            zUTC = M.getBootMsOffset() + Util::getGlobalConfig("systemBoot").asInt();
          }
        }
        if (targetParams.count("startunix")){
          int64_t startUnix = atoll(targetParams["startunix"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (startUnix <= 36000000){startUnix += Util::unixMS();}
          targetParams["start"] = JSON::Value(startUnix - zUTC).asString();
        }
        if (targetParams.count("stopunix")){
          int64_t stopUnix = atoll(targetParams["stopunix"].c_str()) * 1000;
          // If the time is before the first 10 hours of unix epoch, assume relative time
          if (stopUnix <= 36000000){stopUnix += Util::unixMS();}
          targetParams["stop"] = JSON::Value(stopUnix - zUTC).asString();
        }
      }
      if (targetParams.count("start") && atoll(targetParams["start"].c_str()) != 0){
        size_t mainTrack = getMainSelectedTrack();
        if (mainTrack != INVALID_TRACK_ID){
          int64_t startRec = atoll(targetParams["start"].c_str());
          if (startRec > (int64_t)M.getNowms(mainTrack)) {
            if (!M.getLive()){
              onFail("Playback start past end of non-live source", true);
              return;
            }
            int64_t streamAvail = M.getNowms(mainTrack);
            int64_t lastUpdated = Util::getMS();
            INFO_MSG("Waiting for stream to reach playback starting point (%" PRIu64 " -> %" PRIu64 "). Time left: " PRETTY_PRINT_MSTIME, startRec, streamAvail, PRETTY_ARG_MSTIME(startRec - streamAvail));
            while (Util::getMS() - lastUpdated < liveRangeStallMs && startRec > streamAvail && keepGoing()) {
              Util::sleep(500);
              thisBootMs = Util::bootMS();
              meta.reloadReplacedPagesIfNeeded();
              if (M.getNowms(mainTrack) > streamAvail){
                HIGH_MSG("Waiting for stream to reach playback starting point (%" PRIu64 " -> %" PRIu64 "). Time left: " PRETTY_PRINT_MSTIME, startRec, streamAvail, PRETTY_ARG_MSTIME(startRec - streamAvail));
                stats();
                streamAvail = M.getNowms(mainTrack);
                lastUpdated = Util::getMS();
              }
            }
            // The source stopped advancing short of the requested start, as a DVR that publishes
            // long segments does between them. Serve its newest media instead: the latest keyframe
            // from which the requested duration is available, or the newest keyframe without one.
            if (startRec > (int64_t)M.getNowms(mainTrack)) {
              const uint64_t lastMs = M.getLastms(mainTrack);
              uint64_t latest = lastMs;
              if (targetParams.count("duration")) {
                const uint64_t durationMs = atoll(targetParams["duration"].c_str()) * 1000;
                latest = lastMs > durationMs ? lastMs - durationMs : 0;
              }
              if (M.getType(mainTrack) == "video") {
                latest = M.getTimeForKeyIndex(mainTrack, M.getKeyIndexForTime(mainTrack, latest));
              }
              WARN_MSG("Playback begin at %" PRId64 " ms is past the available media (up to %" PRIu64
                       " ms), starting at %" PRIu64 " ms instead",
                       startRec, lastMs, latest);
              startRec = latest;
              targetParams["start"] = JSON::Value(startRec).asString();
            }
          }
          if (startRec < 0 || startRec < startTime()){
            WARN_MSG("Playback begin at %" PRId64 " ms not available, starting at %" PRIu64
                     " ms instead",
                     startRec, startTime());
            startRec = startTime();
          }
          if (M.getType(mainTrack) == "video"){
            seekPos = M.getTimeForKeyIndex(mainTrack, M.getKeyIndexForTime(mainTrack, startRec));
            if (seekPos != startRec){
              INFO_MSG("Shifting recording start from %" PRIu64 " to %" PRIu64 " so that it starts with a keyframe", startRec, seekPos);
            }
          }else{
            seekPos = startRec;
          }
          INFO_MSG("Playback will start at %" PRIu64, seekPos);
        }
      }
      // Duration to record in seconds. Overrides stop.
      if (targetParams.count("duration")){
        int64_t endRec;
        if (targetParams.count("start")){
          endRec = atoll(targetParams["start"].c_str()) + atoll(targetParams["duration"].c_str()) * 1000;
        }else{
          endRec = seekPos + atoll(targetParams["duration"].c_str()) * 1000;
        }
        targetParams["stop"] = JSON::Value(endRec).asString();
      }
      if (targetParams.count("stop")){
        int64_t endRec = atoll(targetParams["stop"].c_str());
        if (endRec < 0 || endRec < startTime()){
          onFail("Entire range is in the past", true);
          return;
        }
        INFO_MSG("Playback will stop at %" PRIu64, endRec);
      }
      // If we have a stop position and it's within available range,
      // apply a limiter to the stream to make it appear like a VoD asset
      if (targetParams.count("stop")) {
        size_t mainTrack = getMainSelectedTrack();
        if (mainTrack != INVALID_TRACK_ID){
          const uint64_t stopPos = atoll(targetParams["stop"].c_str());
          if (!M.getLive() || stopPos <= M.getLastms(mainTrack)){
            applyRangeLimiter(seekPos, stopPos, targetParams.count("start"));
          }else{
            // End point past end of track? Don't limit the end point.
            applyRangeLimiter(seekPos, 0xFFFFFFFFFFFFFFFFull, targetParams.count("start"));
          }
        }
      } else {
        // No stop point, only apply limiter if a start point is set, and never limit the end point.
        if (targetParams.count("start")) { applyRangeLimiter(seekPos, 0xFFFFFFFFFFFFFFFFull, true); }
      }
    }
    if (dryRun){return;}

    if (targetParams.count("start")){liveSeekDisabled = true;} //disable seeking forward if start is given
    if (targetParams.count("recstart")){liveSeekDisabled = true;} //disable seeking forward for pushes with start time

    if (!keepGoing()){
      ERROR_MSG("Aborting seek to %" PRIu64 " since the output is shutting down", seekPos);
      return;
    }
    if (endTime() >= seekPos) {
      MEDIUM_MSG("Initial seek to " PRETTY_PRINT_MSTIME " / " PRETTY_PRINT_MSTIME, PRETTY_ARG_MSTIME(seekPos), PRETTY_ARG_MSTIME(endTime()));
      seek(seekPos);
    }else{
      ERROR_MSG("Aborting seek to " PRETTY_PRINT_MSTIME " since stream only has available from " PRETTY_PRINT_MSTIME " to " PRETTY_PRINT_MSTIME, PRETTY_ARG_MSTIME(seekPos), PRETTY_ARG_MSTIME(startTime()), PRETTY_ARG_MSTIME(endTime()));
    }
  }

  /// Returns the highest getMinKeepAway of all selected tracks
  uint64_t Output::getMinKeepAway(){
    uint64_t r = 0;
    for (std::map<size_t, Comms::Users>::iterator ti = userSelect.begin(); ti != userSelect.end(); ++ti){
      if (ti->first == INVALID_TRACK_ID){continue;}
      if (M.getMinKeepAway(ti->first) > r){r = M.getMinKeepAway(ti->first);}
    }
    //Limit the value to the maxKeepAway setting
    uint64_t maxKeepAway = M.getMaxKeepAway();
    if (maxKeepAway){
      if (r > maxKeepAway){r = maxKeepAway;}
    }
    return r;
  }

  /// This function attempts to forward playback in live streams to a more live point.
  /// It seeks to the last sync'ed keyframe of the main track, no closer than needsLookAhead+minKeepAway ms from the end.
  /// Aborts if not live, there is no main track or it has no keyframes.
  bool Output::liveSeek(bool rateOnly){
    INSANE_MSG("Timing: realTime=%" PRIu64 ", maxSkipAhead=%" PRIu64 ", %s %s", realTime, maxSkipAhead, targetParams.count("start")?"start":"", targetParams.count("recstart")?"recstart":"");
    if (!realTime || liveSeekDisabled){return false;}//Makes no sense when playing in turbo mode or with specific start/end times
    if (maxSkipAhead == 1){return false;}//A skipAhead of 1 signifies disabling the skipping/rate control system entirely.
    if (!meta.getLive()){return false;}
    uint64_t seekPos = 0;
    size_t mainTrack = getMainSelectedTrack();
    if (mainTrack == INVALID_TRACK_ID){return false;}
    uint64_t lMs = meta.getLastms(mainTrack);
    uint64_t cTime = thisPacket.getTime();
    uint64_t mKa = getMinKeepAway();
    INSANE_MSG("Timing: " PRETTY_PRINT_MSTIME "/" PRETTY_PRINT_MSTIME " (~%" PRIu64 "ms, -%" PRIu64 "ms LA)", PRETTY_ARG_MSTIME(cTime), PRETTY_ARG_MSTIME(lMs), mKa, needsLookAhead);
    if (!maxSkipAhead){
      bool noReturn = false;
      uint64_t newSpeed = 1000;
      if (lMs - mKa - needsLookAhead > cTime + 50){
        // We need to speed up!
        uint64_t diff = (lMs - mKa - needsLookAhead) - cTime;
        if (!rateOnly && diff > 2000) {
          noReturn = true;
          newSpeed = 1000;
        } else if (diff > 1000) {
          newSpeed = 400;
        } else if (diff > 500) {
          newSpeed = 600;
        } else {
          newSpeed = 800;
        }
      }
      if (realTime != newSpeed){
        VERYHIGH_MSG("Changing playback speed from %" PRIu64 " to %" PRIu64 "(%" PRIu64 " ms LA, %" PRIu64
                     " ms mKA) - " PRETTY_PRINT_MSTIME " / " PRETTY_PRINT_MSTIME " -" PRETTY_PRINT_MSTIME
                     " from live point",
                     realTime, newSpeed, needsLookAhead, mKa, PRETTY_ARG_MSTIME(cTime), PRETTY_ARG_MSTIME(lMs),
                     PRETTY_ARG_MSTIME(lMs - cTime));
        resetTiming(cTime);
        realTime = newSpeed;
      }
      if (!noReturn){return false;}
    }
    // cancel if there are no keys in the main track
    if (mainTrack == INVALID_TRACK_ID){return false;}
    DTSC::Keys mainKeys(meta.getKeys(mainTrack));
    if (!mainKeys.getValidCount()){return false;}

    for (uint32_t keyNum = mainKeys.getEndValid() - 1; keyNum >= mainKeys.getFirstValid(); keyNum--){
      seekPos = mainKeys.getTime(keyNum);
      // Only skip forward if we can win a decent amount (100ms)
      if (seekPos <= cTime + 100 * seekCount){break;}
      bool good = true;
      // check if all tracks have data for this point in time
      for (std::map<size_t, Comms::Users>::iterator ti = userSelect.begin(); ti != userSelect.end(); ++ti){
        if (ti->first == INVALID_TRACK_ID || !M.trackLoaded(ti->first)){
          HIGH_MSG("Skipping track %zu, not in tracks", ti->first);
          continue;
        }// ignore missing tracks
        if (meta.getLastms(ti->first) < seekPos + needsLookAhead + mKa){
          good = false;
          break;
        }
        if (mainTrack == ti->first){continue;}// skip self
        if (meta.getLastms(ti->first) == meta.getFirstms(ti->first)){
          HIGH_MSG("Skipping track %zu, last equals first", ti->first);
          continue;
        }// ignore point-tracks
        HIGH_MSG("Track %zu is good", ti->first);
      }
      // if yes, seek here
      if (good){
        HIGH_MSG("Skipping forward %" PRIu64 "ms (%" PRIu64 " ms LA, %" PRIu64
                 " ms mKA, > %" PRIu32 "ms, mSa %" PRIu64 " ms)",
                 seekPos - cTime, needsLookAhead, mKa, seekCount * 100, maxSkipAhead);
        if (seekCount < 20){++seekCount;}
        seek(seekPos);
        return true;
      }
    }
    return false;
  }

  void Output::requestHandler(bool readable){
    VERYHIGH_MSG("onRequest");
    if ((firstData && myConn.Received().size()) || (readable && myConn.spool())){
      firstData = false;
      onRequest();
      lastRecv = Util::bootSecs();
    }else{
      if (!isBlocking && !parseData){
        if (Util::bootSecs() - lastRecv > 300){
          WARN_MSG("Disconnecting 5 minute idle connection");
          onFail("Connection idle for 5 minutes");
          return;
        }
      }
    }
  }

  /// Waits for the given amount of millis, increasing the realtime playback
  /// related times as needed to keep smooth playback intact.
  void Output::playbackSleep(uint64_t millis){
    if (realTime && M.getLive() && buffer.getSyncMode()){
      timingBootMs += millis;
      if (timingBootMs > thisBootMs) { timingBootMs = thisBootMs; }
    }
    Util::wait(millis);
  }

  /// Called right before sendNext(). Should return true if this is a stopping point.
  bool Output::reachedPlannedStop(){
    // Outputs reselect tracks on their own schedule, so while a
    // selected track is lost the replacement is also checked here, keeping the
    // stop close to the point where the old track ended.
    if (!selectedTrackReplaced && lostSelectedTypes.size() && Util::bootMS() >= nextReplacementCheckMs) {
      nextReplacementCheckMs = Util::bootMS() + 500;
      std::set<size_t> wanted = Util::wouldSelect(M, targetParams, capa, UA, 0);
      for (std::set<size_t>::const_iterator it = wanted.begin(); it != wanted.end(); ++it) {
        if (userSelect.count(*it) || !replacesLostSelectedTrack(*it)) { continue; }
        INFO_MSG("New %s track %zu replaces a selected track that left the stream; ending the recording",
                 M.getType(*it).c_str(), *it);
        selectedTrackReplaced = true;
        break;
      }
    }
    if (selectedTrackReplaced) { return true; }
    // If we're recording to file and reached the target position, stop
    if (isRecordingToFile && targetParams.count("recstop") && atoll(targetParams["recstop"].c_str()) + rangeShift() <= thisTime) {
      INFO_MSG("End of planned recording reached");
      return true;
    }
    // Regardless of playback method, if we've reached the wanted stop point, stop
    if (targetParams.count("stop") && atoll(targetParams["stop"].c_str()) + rangeShift() <= thisTime) {
      INFO_MSG("End of planned playback reached");
      return true;
    }
    // check if we need to split here
    if (isRecordingToFile && inlineRestartCapable() && targetParams.count("split")) {
      // Make sure that inlineRestartCapable outputs with splitting enabled only stop right before
      // keyframes This works because this function is executed right BEFORE sendNext(), causing
      // thisPacket to be the next packet in the newly splitted file.
      if (thisIdx != getMainSelectedTrack() || (!thisPacket.getFlag("keyframe") && M.getType(thisIdx) == "video")){
        return false;
      }
      // If splitting would result in a tiny segment at the end, do not split
      if (!M.getLive() && (endTime() - lastPacketTime) < (atoll(targetParams["split"].c_str()) * 500)){
        return false;
      }
      // is this a split point?
      if (targetParams.count("nxt-split") && atoll(targetParams["nxt-split"].c_str()) <= thisTime){
        INFO_MSG("Split point reached");
        return true;
      }
    }
    // Otherwise, we're not stopping
    return false;
  }

  /// Closes myConn and also removes it from the event loop
  void Output::closeMyConn(){
    if (!myConn){return;}
    int sock = myConn.getSocket();
    evLp.remove(sock);
    if (sock == 1){evLp.remove(0);}
    myConn.close();
  }

  /// \triggers
  /// The `"CONN_OPEN"` trigger is stream-specific, and is ran when a connection is made or passed to a new handler. Its payload is:
  /// ~~~~~~~~~~~~~~~
  /// streamname
  /// connected client host
  /// output handler name
  /// request URL (if any)
  /// ~~~~~~~~~~~~~~~
  /// The `"CONN_CLOSE"` trigger is stream-specific, and is ran when a connection closes. Its payload is:
  /// ~~~~~~~~~~~~~~~
  /// streamname
  /// connected client host
  /// output handler name
  /// request URL (if any)
  /// ~~~~~~~~~~~~~~~
  int Output::run(){
    // Variables used for segmenting the output
    uint64_t segmentCount = 0;
    uint64_t segmentsRemoved = 0;
    HTTP::URL playlistLocation;
    std::string playlistLocationString;
    std::string playlistBuffer;
    uint64_t currentStartTime = 0;
    SegmentClock segmentClock;
    uint64_t maxEntries = 0;
    uint64_t targetAge = 0;
    std::string targetDuration;
    bool reInitPlaylist = false;
    bool autoAdjustSplit = false;
    Socket::Connection plsConn;
    uint64_t systemBoot;
    bool addEndlist = true;

    std::string origTarget; 
    const char* origTargetPtr = getenv("MST_ORIG_TARGET");
    if (origTargetPtr){
      origTarget = origTargetPtr;
      if (origTarget.rfind('?') != std::string::npos) {
        std::map<std::string, std::string> tmpParams;
        HTTP::parseVars(origTarget.substr(origTarget.rfind('?') + 1), tmpParams);
        origTarget.erase(origTarget.rfind('?'));
        if (tmpParams.count("m3u8")) { targetParams["m3u8"] = tmpParams["m3u8"]; }
        if (tmpParams.count("segment")) { targetParams["segment"] = tmpParams["segment"]; }
      }
    }else if (config->hasOption("target")){
      origTarget = config->getString("target");
    }
    // A playlist and its segments are files that only a recording writes. Any other output can have
    // these parameters from its viewer, so there they name nothing.
    const bool fileTarget = isFileTarget();
    if (!fileTarget) {
      for (const char *param : {"m3u8", "segment", "split", "append"}) { targetParams.erase(param); }
    }
    const bool segmenting = targetParams.count("m3u8");
    // Check if the target segment contains any of the required variables
    if (segmenting) {
      std::string tmpTarget;
      if (targetParams.count("segment")){
        tmpTarget = targetParams["segment"];
      }else{
        tmpTarget = origTarget;
      }
      if (tmpTarget.find("$currentMediaTime") == std::string::npos && tmpTarget.find("$segmentCounter") == std::string::npos){
        FAIL_MSG("Target segmented output does not contain a currentMediaTime or segmentCounter: %s",
                 HTTP::logTarget(tmpTarget).c_str());
        Util::logExitReason("Target segmented output does not contain a currentMediaTime or segmentCounter: %s",
                            HTTP::logTarget(tmpTarget).c_str());
        return 1;
      }
    }
    if (targetParams.count("maxEntries")){
      maxEntries = atoll(targetParams["maxEntries"].c_str());
    }
    if (targetParams.count("targetAge")){
      targetAge = atoll(targetParams["targetAge"].c_str());
    }
    if (targetParams.count("adjustSplit")){
      autoAdjustSplit = true;
    }
    if (targetParams.count("noendlist")){
      addEndlist = false;
    }
    // When segmenting to a playlist, handle any existing files and init some data
    if (segmenting) {
      // Load system boot time from the global config
      systemBoot = Util::getGlobalConfig("systemBoot").asInt();
      // fall back to local calculation if loading from global config fails
      if (!systemBoot){systemBoot = (Util::unixMS() - Util::bootMS());}
      // Create a new or connect to an existing playlist file
      if (!plsConn){
        std::string plsRel = targetParams["m3u8"];
        Util::streamVariables(plsRel, streamName);
        playlistLocation = HTTP::localURIResolver().link(config->getString("target")).link(plsRel);
        if (playlistLocation.isLocalPath()){
          playlistLocationString = playlistLocation.getFilePath();
          INFO_MSG("Segmenting to local playlist '%s'", HTTP::logTarget(playlistLocationString).c_str());
          // Check if we already have a playlist at the target location
          std::ifstream inFile(playlistLocationString.c_str());
          if (inFile.good()){
            std::string line;
            // If appending, remove endlist and count segments
            if (targetParams.count("append")){
              while (std::getline(inFile, line)) {
                if (strncmp("#EXTINF", line.c_str(), 7) == 0){
                  segmentCount++;
                }else if (strcmp("#EXT-X-ENDLIST", line.c_str()) == 0){
                  INFO_MSG("Stripping line `#EXT-X-ENDLIST`");
                  continue;
                }
                playlistBuffer += line + '\n';
              }
              playlistBuffer += "#EXT-X-DISCONTINUITY\n";
              INFO_MSG("Appending to existing local playlist file '%s'", HTTP::logTarget(playlistLocationString).c_str());
              INFO_MSG("Found %" PRIu64 " prior segments", segmentCount);
            }else{
              // Remove all segments referenced in the playlist
              while (std::getline(inFile, line)) {
                if (line[0] == '#'){
                  continue;
                }else{
                  std::string segPath = playlistLocation.link(line).getFilePath();
                  if(unlink(segPath.c_str())){
                    FAIL_MSG("Failed to remove segment at '%s'. Error: '%s'", segPath.c_str(), strerror(errno));
                  }else{
                    INFO_MSG("Removed segment at '%s'", segPath.c_str());
                  }
                }
              }
              INFO_MSG("Overwriting existing local playlist file '%s'", HTTP::logTarget(playlistLocationString).c_str());
              reInitPlaylist = true;
            }
          }else{
            INFO_MSG("Creating new local playlist file '%s'", HTTP::logTarget(playlistLocationString).c_str());
            reInitPlaylist = true;
          }
          config->getOption("target", true).append(playlistLocationString);
        }else{
          playlistLocationString = playlistLocation.getUrl();
          // Check if there is an existing playlist at the target location, if we're appending
          if (targetParams.count("append")) {
            HTTP::URIReader currPls(playlistLocationString);
            if (currPls) {
              char *dataPtr;
              size_t dataLen;
              currPls.readAll(dataPtr, dataLen);
              std::string existingBuffer(dataPtr, dataLen);
              std::istringstream inFile(existingBuffer);
              std::string line;
              while (std::getline(inFile, line)) {
                if (strncmp("#EXTINF", line.c_str(), 7) == 0){
                  segmentCount++;
                }else if (strcmp("#EXT-X-ENDLIST", line.c_str()) == 0){
                  INFO_MSG("Stripping line `#EXT-X-ENDLIST`");
                  continue;
                }
                playlistBuffer += line + '\n';
              }
              playlistBuffer += "#EXT-X-DISCONTINUITY\n";
              INFO_MSG("Found %" PRIu64 " prior segments", segmentCount);
              INFO_MSG("Appending to existing remote playlist file '%s'", HTTP::logTarget(playlistLocationString).c_str());
            } else {
              WARN_MSG("Overwriting existing remote playlist file '%s'", HTTP::logTarget(playlistLocationString).c_str());
              reInitPlaylist = true;
            }
          } else {
            INFO_MSG("Creating new remote playlist file '%s'", HTTP::logTarget(playlistLocationString).c_str());
            reInitPlaylist = true;
          }
        }
      }
      // By default split into a new segment after 60 seconds
      if (!targetParams.count("split")){
        targetParams["split"] = "60";
      }
      targetDuration = targetParams["split"];
    }
    Comms::sessionConfigCache();
    /*LTS-START*/
    // Connect to file target, if needed
    if (fileTarget) {
      isRecordingToFile = true;
      if (!streamName.size()){
        WARN_MSG("Recording unconnected %s output to file! Cancelled.", capa["name"].asString().c_str());
        onFail("Unconnected recording output", true);
        recEndTrigger();
        return 2;
      }
      initialize();
      if (!M.getValidTracks().size() || !userSelect.size() || !keepGoing()){
        INFO_MSG("Stream not available - aborting");
        onFail("Stream not available for recording", true);
        recEndTrigger();
        return 3;
      }
      initialSeek();
      // Initialises the playlist if we are segmenting the output with a playlist
      if (segmenting) {
        if (reInitPlaylist){
          uint64_t unixMs = M.packetTimeToUnixMs(currentStartTime, systemBoot);
          reinitPlaylist(playlistBuffer, targetAge, maxEntries, segmentCount, segmentsRemoved, unixMs, targetDuration, playlistLocation);
        }
        // Do not open the playlist just yet if this is a non-live source
        if (M.getLive()){
          Util::externalWriter(playlistLocationString, plsConn);
          // Write initial contents to the playlist file
          if (!plsConn){
            FAIL_MSG("Failed to open a connection to playlist file `%s` for segmenting",
                     HTTP::logTarget(playlistLocationString).c_str());
            Util::logExitReason("Failed to open a connection to playlist file `%s`  for segmenting",
                                HTTP::logTarget(playlistLocationString).c_str());
            return 1;
          }else if (playlistBuffer.size()){
            // Do not write to the playlist intermediately if we are outputting a VOD playlist
            plsConn.SendNow(playlistBuffer);
            // Clear the buffer if we will only be appending lines instead of overwriting the entire playlist file
            if (!maxEntries && !targetAge) {playlistBuffer = "";}
          }
        }
      }
      currentStartTime = currentTime();
      std::string newTarget;
      if (targetParams.count("segment")) {
        HTTP::URL targetUrl = HTTP::URL(config->getString("target")).link(targetParams["segment"]);
        if (targetUrl.isLocalPath()) {
          newTarget = targetUrl.getFilePath();
        } else {
          newTarget = targetUrl.getUrl();
        }
      } else {
        newTarget = origTarget;
      }
      Util::replace(newTarget, "$currentMediaTime", JSON::Value(currentStartTime).asString());
      Util::replace(newTarget, "$segmentCounter", JSON::Value(segmentCount).asString());
      Util::streamVariables(newTarget, streamName);
      currentTarget = newTarget;
      if (newTarget == "-"){
        INFO_MSG("Outputting %s to stdout with %s format", streamName.c_str(),
                 capa["name"].asString().c_str());
      }else{
        if (!Util::externalWriter(newTarget, myConn, targetParams.count("append"))) {
          onFail("Could not connect to the target for recording", true);
          recEndTrigger();
          return 3;
        }
        INFO_MSG("Recording %s to %s with %s format", streamName.c_str(),
                 HTTP::logTarget(newTarget).c_str(),
                 capa["name"].asString().c_str());
      }
      parseData = true;
      wantRequest = false;
      if (!segmenting) { config->getOption("target", true).append(currentTarget); }
      if (!targetParams.count("realtime")){
        realTime = 0;
      }
    }
    // Handle CONN_OPEN trigger, if needed
    if (Triggers::shouldTrigger("CONN_OPEN", streamName)){
      std::string payload = Triggers::payload({streamName, getConnectedHost(), capa["name"].asStringRef(), reqUrl});
      if (!Triggers::doTrigger("CONN_OPEN", payload, streamName)){return 1;}
    }
    /*LTS-END*/
    DONTEVEN_MSG("MistOut client handler started");
    evLp.setup();
    int mainSock = -1;
    int addiSock = -1;
    if (!isRecordingToFile && myConn){
      mainSock = myConn.getSocket();
      evLp.addSocket(1, mainSock);
      if (mainSock == 1 && !Socket::checkTrueSocket(mainSock)) {
        addiSock = 0;
        evLp.addSocket(1, addiSock);
      }
    }
    maxWait = 2000;
    size_t suggestedWait = 0;
    if (keepGoing() && wantRequest && myConn.Received().size()) {
      requestHandler(false);
      if (mainSock != -1 && !myConn) {
        if (mainSock != -1) {
          evLp.remove(mainSock);
          mainSock = -1;
        }
        if (addiSock != -1) {
          evLp.remove(addiSock);
          addiSock = -1;
        }
      }
    }

    size_t prepFalse = 0;
    size_t loops = 0;
    size_t lastLoops = 0;
    size_t lastPrepFalse = 0;
    uint64_t lastPrint = Util::bootMS();

    while (keepGoing() && (wantRequest || parseData)){
      thisBootMs = Util::bootMS();
      ++loops;
      if (Util::printDebugLevel >= DLVL_VERYHIGH && lastPrint + 5000 < thisBootMs){
        uint64_t totTime = thisBootMs - lastPrint;
        VERYHIGH_MSG("%zu loops (%zu wasted) in " PRETTY_PRINT_MSTIME, (loops - lastLoops), (prepFalse - lastPrepFalse), PRETTY_ARG_MSTIME(totTime));

        lastPrint = thisBootMs;
        lastLoops = loops;
        lastPrepFalse = prepFalse;
      }

      if (!parseData){Comms::sessionConfigCache(thisBootMs);}

      uint64_t nTime = 0;
      if (suggestedWait){
        maxWait = suggestedWait;
        // If the suggested wait is 2000ms, we don't know when one could arrive.
        // Use the average time between packets as a heuristic
        if (maxWait == 2000 && parseData) { maxWait = avgBetweenPackets * 0.9; }
      }else{
        maxWait = avgBetweenPackets * 0.9;
        // slow down processing, if real time speed is wanted
        if (parseData){
          nTime = buffer.nonGhost();
          if (realTime){
            if (nTime){
              uint64_t tTime = targetTime();
              if (tTime < nTime){
                // We're ahead! Slow down so that we're not.
                maxWait = nTime - tTime;
              }else{
                // We're behind! Need to catch up, no waiting!
                maxWait = 0;
              }
            }
          }else if (nTime){
            // Max speed playback: no waiting at all if we have non-ghost packets
            maxWait = 0;
          }
        } else if (wantRequest) {
          // Fall back to 2s sleeps if we're waiting for new requests
          maxWait = 2000;
        }
      }

      // Always loop at least every 2s, no matter what
      if (maxWait > 2000) { maxWait = 2000; }

      bool processControlledRealtimeEnded = processingControlledRealtimeSelectionEnded(processingBuffer());
      if (processControlledRealtimeEnded && maxWait > 50) { maxWait = 50; }

      // A push held by the feed pause leaves its connection unread, so its sender waits on flow
      // control. The pause is a flag on the stream state page that nothing signals, so it is
      // polled at the interval the realtime file input polls it at.
      if (pushHeldByFeedPause()) {
        pushCatchingUp = true;
        lastRecv = Util::bootSecs();
        Util::wait(10);
        thisBootMs = Util::bootMS();
        stats();
        continue;
      }
      // What a push left in its receive buffer at the feed limit comes before anything it reads.
      if (pushInputPending) {
        pushInputPending = false;
        if (myConn.Received().size()) {
          onRequest();
          lastRecv = Util::bootSecs();
          continue;
        }
      }

      size_t task = evLp.await(maxWait);
      thisBootMs = Util::bootMS();
      stats();
      requestHandler((task == 1));
      if (mainSock != -1 && !myConn) {
        if (mainSock != -1) {
          evLp.remove(mainSock);
          mainSock = -1;
        }
        if (addiSock != -1) {
          evLp.remove(addiSock);
          addiSock = -1;
        }
      }
      //if (task == std::string::npos){} // Continue signal received; no special handling needed
      const ProcessingBufferState bufferState = processingBuffer();
      processControlledRealtimeEnded = processingControlledRealtimeSelectionEnded(bufferState);
      if (parseData && (processControlledRealtimeEnded || !realTime || !nTime || nTime <= targetTime())) {
        if (!isInitialized){
          initialize();
          if (!isInitialized){
            onFail("Stream initialization failed");
            break;
          }
        }
        // Hold the initial seek as well as the header: seeking before the
        // process output tracks exist would pin the recording start (and its
        // keyframe alignment) to a track set that is still incomplete.
        if (waitForProcessingRecordingHeader(sentHeader, keepGoing(), processingRecordingTracksReady())) {
          // The tracks this recording waits for never come from a buffer that is gone.
          if (bufferState == PROCESSING_BUFFER_GONE) {
            Util::logExitReason(ER_SHM_LOST, "stream buffer stopped while this recording waited for its header");
            onFail("Stream buffer stopped while this recording waited for its header", true);
            break;
          }
          if (failForRefusedFrame()) { break; }
          suggestedWait = 100;
          ++prepFalse;
          continue;
        }
        if (!keepGoing()) { break; }
        const auto restreamMode = targetParams.find("video");
        if (restreamMode != targetParams.end() && restreamMode->second.find("restream_") == 0) {
          if (!M || M.getValidTracks(true).empty()) {
            restreamSelectionStartedMs = 0;
          } else if (!restreamSelectionStartedMs) {
            restreamSelectionStartedMs = thisBootMs;
          }
          if (thisBootMs >= restreamSelectionCheckedMs + 250) {
            if (selectDefaultTracks()) { sentHeader = false; }
            restreamSelectionCheckedMs = thisBootMs;
          }
          bool hasVideo = false, hasAudio = false;
          for (const auto & selected : userSelect) {
            if (M.getType(selected.first) == "video") { hasVideo = true; }
            if (M.getType(selected.first) == "audio") { hasAudio = true; }
          }
          const bool needsVideo = restreamMode->second != "restream_auto";
          if ((!hasVideo && needsVideo) || (!hasVideo && !hasAudio)) {
            if (restreamSelectionStartedMs && thisBootMs >= restreamSelectionStartedMs + 30000) {
              JSON::Value failure;
              failure["push_status_update"]["id"] = getpid();
              failure["push_status_update"]["stream"] = streamName;
              failure["push_status_update"]["status"]["reason_code"] = "media_selection_failed";
              if (config->hasOption("target")) {
                failure["push_status_update"]["target"] = config->getString("target");
              }
              if (getenv("MST_ORIG_TARGET")) {
                failure["push_status_update"]["orig_target"] = getenv("MST_ORIG_TARGET");
              }
              Util::sendUDPApi(failure);
              onFail("No compatible tracks for restream", true);
              break;
            }
            suggestedWait = 100;
            continue;
          }
          restreamSelectionStartedMs = thisBootMs;
          if (!sentHeader && hasVideo != hasAudio) {
            if (!restreamSingleTrackStartedMs) { restreamSingleTrackStartedMs = thisBootMs; }
            if (thisBootMs < restreamSingleTrackStartedMs + 1000) {
              suggestedWait = 100;
              continue;
            }
          } else {
            restreamSingleTrackStartedMs = 0;
          }
        }
        if (!sought){initialSeek();}
        if (!sentHeader && keepGoing()) {
          DONTEVEN_MSG("sendHeader");
          sendHeader();
        }
        // Between two packets the buffer holds the next packet of every track, so a reselection
        // loses none of them.
        if (sentHeader && M.getLive() && addsLiveTracksMidStream() && thisBootMs >= liveTracksCheckedMs + 250) {
          liveTracksCheckedMs = thisBootMs;
          if (selectDefaultTracks()) {
            INFO_MSG("Track selection changed - sending a header for the new selection");
            sendHeader();
          }
        }

        suggestedWait = prepareNext();
        if (suggestedWait){
          // No packet prepared
          if (failForRefusedFrame()) { break; }
          ++prepFalse;
          if (realTime) {
            ++timingBootMs;
            if (timingBootMs > thisBootMs) { timingBootMs = thisBootMs; }
          }
          if (lastReadAttemptWasAtLivePoint) { atLivePoint(); }
          if (rangeSourceStalled()) {
            INFO_MSG("Source stopped short of the planned stop, ending playback with the media it has");
            parseData = false;
            if (!onFinish()) {
              Util::logExitReason(ER_CLEAN_INTENDED_STOP, "source stopped short of the planned stopping point");
              reachedEnd = true;
              break;
            }
            continue;
          }
        }else{
          // Packet prepared
          // End point reached?
          if (!thisPacket){
            parseData = false;
            // Run CONN_STOP
            if (Triggers::shouldTrigger("CONN_STOP", streamName)){
              std::string payload = Triggers::payload({streamName, getConnectedHost(), capa["name"].asStringRef(), ""});
              Triggers::doTrigger("CONN_STOP", payload, streamName);
            }
            // Potentially allow intercepting with onFinish
            if (!onFinish()){
              // Not intercepted; stop playback
              Util::logExitReason(ER_CLEAN_EOF, "end of stream");
              reachedEnd = true;
              break;
            }
            // Intercepted! Continue as if nothing happened.
            continue;
          }

          rangeProgressBootMs = 0;
          // Store new timestamp
          lastPacketTime = thisTime;
          if (firstPacketTime == 0xFFFFFFFFFFFFFFFFull){
            firstPacketTime = lastPacketTime;
          }
          interPacketTimes[packetCounter%10] = thisBootMs - lastPacketBootMs;
          avgBetweenPackets = 0;
          for (size_t i = 0; i < 10; ++i) { avgBetweenPackets += interPacketTimes[i]; }
          avgBetweenPackets /= 10;
          lastPacketBootMs = thisBootMs;

          if (reachedPlannedStop()){
            // Remove nxt-split so that reachedPlannedStop only returns true if this is the final stop
            targetParams.erase("nxt-split");
            // Incapable of restarts or this is the final stop? Just stop.
            if (!inlineRestartCapable() || reachedPlannedStop()){
              parseData = false;
              if (!onFinish()){
                if (selectedTrackReplaced) {
                  INFO_MSG("Shutting down because a selected track was replaced");
                  Util::logExitReason(ER_CLEAN_INTENDED_STOP, "selected track replaced");
                } else {
                  INFO_MSG("Shutting down because planned stopping point reached");
                  Util::logExitReason(ER_CLEAN_INTENDED_STOP, "planned stopping point reached");
                }
                reachedEnd = true;
                break;
              }
              // Intercepted, e.g. an HTTP reply that ended at its range and awaits the next request.
              continue;
            }

            // Otherwise, do an inline restart (e.g. new segment)

            // Write the segment to the playlist if applicable
            if (segmenting) {
              // We require an active connection to the playlist
              // except for VOD, where we connect and write at the end of segmenting
              if (!plsConn && M.getLive()){
                FAIL_MSG("Lost connection to playlist file `%s` during segmenting",
                         HTTP::logTarget(playlistLocationString).c_str());
                Util::logExitReason("Lost connection to playlist file `%s` during segmenting",
                                    HTTP::logTarget(playlistLocationString).c_str());
                break;
              }
              std::string segment = HTTP::localURIResolver().link(currentTarget).getLinkFrom(playlistLocation);
              {
                uint64_t unixMs =
                  segmentClock.stamp(M.packetTimeToUnixMs(currentStartTime, systemBoot), lastPacketTime - currentStartTime);
                if (unixMs){
                  INFO_MSG("Adding segment #%" PRIu64 " @ %" PRIu64 " => %s", segmentCount, currentStartTime, Util::getUTCStringMillis(unixMs).c_str());
                  playlistBuffer += "#EXT-X-PROGRAM-DATE-TIME:" + Util::getUTCStringMillis(unixMs) + "\n";
                }
              }
              INFO_MSG("Adding new segment `%s` of %" PRIu64 "ms to playlist '%s'", HTTP::logTarget(segment).c_str(),
                       lastPacketTime - currentStartTime, HTTP::logTarget(playlistLocationString).c_str());
              // Append duration & TS filename to playlist file
              std::stringstream tmp;
              double segmentDuration = (lastPacketTime - currentStartTime) / 1000.0;
              tmp << "#EXTINF:" << std::fixed << std::setprecision(3) << segmentDuration <<  ",\n"+ segment + "\n";
              playlistBuffer += tmp.str();
              // Adjust split time up to half a segment duration
              if (autoAdjustSplit && (segmentDuration / 2) > atoll(targetParams["split"].c_str())){
                targetParams["split"] = JSON::Value(segmentDuration / 2).asString();
              }
              // Always adjust the targetDuration in the playlist upwards
              if (segmentDuration > JSON::Value(targetDuration).asDouble()){
                // Set the new targetDuration to the ceil of the segment duration
                WARN_MSG("Segment #%" PRIu64 " is longer than the target duration. Adjusting the targetDuration from %s to %f s", segmentCount, targetDuration.c_str(), segmentDuration);
                targetDuration = JSON::Value((uint64_t)segmentDuration + 1).asString();
                // Modify the buffer to contain the new targetDuration
                if (!M.getLive()){
                  uint64_t unixMs = M.packetTimeToUnixMs(currentStartTime, systemBoot);
                  reinitPlaylist(playlistBuffer, targetAge, maxEntries, segmentCount, segmentsRemoved, unixMs, targetDuration, playlistLocation);
                }else if (!maxEntries && !targetAge && playlistLocation.isLocalPath()){
                  // If we are appending to an existing playlist, we need to recover the playlistBuffer and reopen the playlist
                  HTTP::URIReader inFile(playlistLocationString);
                  char *newBuffer;
                  size_t bytesRead;
                  inFile.readAll(newBuffer, bytesRead);
                  playlistBuffer = std::string(newBuffer, bytesRead) + playlistBuffer;
                  // Reinit the playlist with the new targetDuration
                  uint64_t unixMs = M.packetTimeToUnixMs(currentStartTime, systemBoot);
                  reinitPlaylist(playlistBuffer, targetAge, maxEntries, segmentCount, segmentsRemoved, unixMs, targetDuration, playlistLocation);
                  Util::externalWriter(playlistLocationString, plsConn);
                }
                // Else we are in a sliding window playlist, so it will automatically get overwritten
              }
              // Remove older entries in the playlist
              if (maxEntries || targetAge){
                uint64_t unixMs = M.packetTimeToUnixMs(currentStartTime, systemBoot);
                reinitPlaylist(playlistBuffer, targetAge, maxEntries, segmentCount, segmentsRemoved, unixMs, targetDuration, playlistLocation);
              }
              // Do not write to the playlist intermediately if we are outputting a VOD playlist
              if (M.getLive()){
                // Clear the buffer if we will only be appending lines instead of overwriting the entire playlist file
                if (!maxEntries && !targetAge) {
                  plsConn.SendNow(playlistBuffer);
                  playlistBuffer = "";
                // Else re-open the file to force an overwrite
                } else if (Util::externalWriter(playlistLocationString, plsConn)) {
                  plsConn.SendNow(playlistBuffer);
                }
              }
            }

            if (isRecordingToFile && Triggers::shouldTrigger("RECORDING_SEGMENT", streamName)) {
              std::string payload = Triggers::payload({streamName, currentTarget, std::to_string(lastPacketTime - currentStartTime),
                                                       std::to_string(currentStartTime), std::to_string(lastPacketTime)});
              Triggers::doTrigger("RECORDING_SEGMENT", payload, streamName);
            }

            // Keep track of filenames written, so that they can be added to the playlist file
            std::string newTarget;
            if (targetParams.count("segment")){
              HTTP::URL targetUrl = HTTP::URL(config->getString("target")).link(targetParams["segment"]);
              if (targetUrl.isLocalPath()){
                newTarget = targetUrl.getFilePath();
              }else{
                newTarget = targetUrl.getUrl();
              }
            }else{
              newTarget = origTarget;
            }
            currentStartTime = lastPacketTime;
            segmentCount++;
            Util::replace(newTarget, "$currentMediaTime", JSON::Value(currentStartTime).asString());
            Util::replace(newTarget, "$segmentCounter", JSON::Value(segmentCount).asString());
            Util::streamVariables(newTarget, streamName);
            currentTarget = newTarget;
            INFO_MSG("Switching to next push target filename: %s", HTTP::logTarget(newTarget).c_str());
            if (!Util::externalWriter(newTarget, myConn)) {
              FAIL_MSG("Failed to open file, aborting: %s", HTTP::logTarget(newTarget).c_str());
              Util::logExitReason(ER_WRITE_FAILURE, "failed to open file, aborting: %s", HTTP::logTarget(newTarget).c_str());
              onFinish();
              break;
            }
            uint64_t endRec = thisTime + atoll(targetParams["split"].c_str()) * 1000;
            targetParams["nxt-split"] = JSON::Value(endRec).asString();
            sentHeader = false;
            sendHeader();
          } // reachedPlannedStop

          if (isRecordingToFile && thisPacket) {
            std::map<size_t, std::pair<uint64_t, uint64_t>>::iterator span = writtenSpans.find(thisIdx);
            if (span == writtenSpans.end()) {
              writtenSpans[thisIdx] = std::make_pair(thisTime, thisTime);
              const size_t src = M.getSourceTrack(thisIdx);
              if (src != INVALID_TRACK_ID) { writtenSourceTracks[thisIdx] = src; }
              if (src != INVALID_TRACK_ID && M.trackLoaded(src)) {
                writtenSources[thisIdx] = M.getTrackIdentifier(src);
              }
            } else {
              if (thisTime < span->second.first) { span->second.first = thisTime; }
              if (thisTime > span->second.second) { span->second.second = thisTime; }
            }
            if (thisPacket.getFlag("keyframe")) {
              std::map<size_t, std::pair<uint64_t, uint64_t>>::iterator key = writtenKeyIntervals.find(thisIdx);
              if (key == writtenKeyIntervals.end()) {
                writtenKeyIntervals[thisIdx] = std::make_pair(thisTime, 0);
              } else if (thisTime > key->second.first) {
                if (thisTime - key->second.first > key->second.second) {
                  key->second.second = thisTime - key->second.first;
                }
                key->second.first = thisTime;
              }
            }
            if (thisBootMs >= writtenSourceEndsCheckedMs + 500) {
              writtenSourceEndsCheckedMs = thisBootMs;
              noteWrittenSourceEnds();
            }
          }
          sendNext();
        }
        if (!meta){
          Util::logExitReason(ER_SHM_LOST, "lost internal connection to stream data");
          break;
        }
      }
    }
    determineExitReason(); // Allow an output to override the below two checks.
    if (isRecordingToFile) {
      const bool cleanReason = !Util::exitReason[0] || !strncmp(Util::mRExitReason, "CLEAN", 5);
      const bool processing = processingControlledRealtime();
      const bool bufferEnded = processing && bufferEndedOutput();
      if (processingRecordingCutShort(processing, reachedEnd, bufferEnded || sessionEndedOutput(), cleanReason)) {
        // A recording the node ended early is a failure that a retry can recover.
        Util::exitReason[0] = 0;
        outputFailed = true;
        Util::logExitReason(ER_SHM_LOST, "%s ended %s before it played out its tracks",
                            bufferEnded ? "stream buffer" : "the session of this recording", bufferEnded ? "the recording" : "it");
      } else if (!failForRefusedFrame() && processing && reachedEnd && cleanReason) {
        failForTrackCutShort();
      }
      collectRecordingGaps();
      if (firstPacketTime != 0xFFFFFFFFFFFFFFFFull) {
        const RecordingGaps::Totals gaps = recordingGaps.within(firstPacketTime, lastPacketTime);
        if (gaps.frames) {
          WARN_MSG("The stream lost %" PRIu64 " frames in %zu runs spanning %" PRIu64 " ms within this recording",
                   gaps.frames, gaps.ranges.size(), gaps.missingMs);
        }
      }
    }
    if (!Util::Config::is_active) { Util::logExitReason(ER_UNKNOWN, "set inactive"); }
    if (!myConn){Util::logExitReason(ER_CLEAN_REMOTE_CLOSE, "connection closed");}
    if (strncmp(Util::exitReason, "connection closed", 17) == 0){
      MEDIUM_MSG("Client handler shutting down, exit reason: %s", Util::exitReason);
    }else{
      INFO_MSG("Client handler shutting down, exit reason: %s", Util::exitReason);
    }
    onFinish();
    // Write last segment
    if (segmenting && (firstPacketTime != 0xFFFFFFFFFFFFFFFFull) && (lastPacketTime - firstPacketTime > 0)) {
      // If this is a non-live source, we can finally open up the connection to the playlist file
      if (!M.getLive()) { Util::externalWriter(playlistLocationString, plsConn); }
      if (plsConn){

        if (lastPacketTime - currentStartTime > 0){
          std::string segment = HTTP::localURIResolver().link(currentTarget).getLinkFrom(playlistLocation);
          INFO_MSG("Adding final segment `%s` of %" PRIu64 "ms to playlist '%s'", HTTP::logTarget(segment).c_str(),
                   lastPacketTime - currentStartTime, HTTP::logTarget(playlistLocationString).c_str());
          {
            uint64_t unixMs =
              segmentClock.stamp(M.packetTimeToUnixMs(currentStartTime, systemBoot), lastPacketTime - currentStartTime);
            if (unixMs){playlistBuffer += "#EXT-X-PROGRAM-DATE-TIME:" + Util::getUTCStringMillis(unixMs) + "\n";}
          }
          // Append duration & TS filename to playlist file
          std::stringstream tmp;
          tmp << "#EXTINF:" << std::fixed << std::setprecision(3) << (lastPacketTime - currentStartTime) / 1000.0 <<  ",\n"+ segment + "\n";
          playlistBuffer += tmp.str();
        }
        // Omit the ENDLIST tag for sliding window live playlists (or when explicitly requested to omit it)
        if ((!M.getLive() || (!maxEntries && !targetAge)) && addEndlist){playlistBuffer += "#EXT-X-ENDLIST\n";}
        // Remove older entries in the playlist
        if (maxEntries || targetAge){
          uint64_t unixMs = M.packetTimeToUnixMs(currentStartTime, systemBoot);
          reinitPlaylist(playlistBuffer, targetAge, maxEntries, segmentCount, segmentsRemoved, unixMs, targetDuration, playlistLocation);
        }
        // Append the final contents to the playlist
        if (!maxEntries && !targetAge) {
          plsConn.SendNow(playlistBuffer);
        // Else re-open the file to force an overwrite
        } else if (Util::externalWriter(playlistLocationString, plsConn)) {
          plsConn.SendNow(playlistBuffer);
        }
        // Finish the playlist chunk if needed
        if (plsConn.isChunkedMode()) { plsConn.SendNow(0, 0); }
        playlistBuffer.clear();
      }else{
        FAIL_MSG("Lost connection to the playlist file `%s` during segmenting", HTTP::logTarget(playlistLocationString).c_str());
        Util::logExitReason("Lost connection to the playlist file `%s` during segmenting",
                            HTTP::logTarget(playlistLocationString).c_str());
      }
    }
    if (myConn && myConn.isChunkedMode()) { myConn.SendNow(0, 0); }

    if (isRecordingToFile && Triggers::shouldTrigger("RECORDING_SEGMENT", streamName)) {
      std::string payload = Triggers::payload({streamName, currentTarget, std::to_string(lastPacketTime - currentStartTime),
                                               std::to_string(currentStartTime), std::to_string(lastPacketTime)});
      Triggers::doTrigger("RECORDING_SEGMENT", payload, streamName);
    }

    if (isPushing()) {
      // Ensure pushed tracks are unclaimed on (clean) shutdown
      for (const auto & it : userSelect) { meta.abandonTrack(it.first); }

      if (Triggers::shouldTrigger("PUSH_INPUT_CLOSE", streamName)) {
        JSON::Value tracks;
        for (const auto & it : userSelect) {
          JSON::Value & T = tracks.append();
          T["idx"] = it.first;
          if (M) {
            T["id"] = M.getID(it.first);
            T["codec"] = M.getCodec(it.first);
            T["type"] = M.getType(it.first);
          }
        }
        std::string payload =
          Triggers::payload({streamName, getConnectedHost(), capa["name"].asStringRef(), std::to_string(getpid()),
                             Util::mRExitReason, Util::exitReason, tracks.toString()});
        Triggers::doTrigger("PUSH_INPUT_CLOSE", payload, streamName);
      }
    }

    if (Triggers::shouldTrigger("CONN_CLOSE", streamName)){
      std::string payload = Triggers::payload({streamName, getConnectedHost(), capa["name"].asStringRef(), reqUrl});
      Triggers::doTrigger("CONN_CLOSE", payload, streamName);
    }
    if (myConn && myConn.isChunkedMode()) {
      myConn.SendNow(0, 0);
      HTTP::Parser response;
      bool gotResponse = false;
      Event::Loop ev;
      auto attemptFinish = [&]() {
        if (response.Read(myConn)) {
          INFO_MSG("Server response to upload: %s %s", response.url.c_str(), response.method.c_str());
          // If the response is a 2XX code, return 0, otherwise return the default response (2).
          if (response.url.size() && response.url[0] == '2') {
            // Success
          } else {
            // Failure
          }
          gotResponse = true;
        }
      };
      myConn.setBlocking(false);
      ev.addSocket(myConn.getSocket(), [&](void *) {
        while (myConn.spool()) { attemptFinish(); }
      }, 0);
      uint64_t maxWait = Util::bootMS() + 5000;
      attemptFinish();
      while (!gotResponse && Util::bootMS() < maxWait) { ev.await(1000); }
      if (!gotResponse) { WARN_MSG("No reply from remote server to PUT request"); }
    }
    myConn.close();
    discardFailedRecording();
    if (isRecordingToFile) { recEndTrigger(); }
    outputEndTrigger();

    disconnect();
    stats(true);
    userSelect.clear();
    trackSelectionChanged();
    return outputFailed ? 1 : 0;
  }

  void Output::dropTrack(size_t trackId, const std::string &reason, bool probablyBad){
    // A selected track of a recording was written to the file; keep it (and
    // its metadata, still readable here) for the RECORDING_END summary. A
    // push_start to a file target sets `pushing`, so isRecording() alone would
    // miss exactly the process-controlled recordings that need this.
    if ((isRecordingToFile || isRecording()) && userSelect.count(trackId)) { rememberRecordedTrack(trackId); }
    if (userSelect.count(trackId)) { noteSelectedTrackLost(trackId); }
    //We can drop from the buffer without any checks, it's a no-op if no entry exists
    buffer.dropTrack(trackId);
    // depending on whether this is probably bad and the current debug level, print a message
    size_t printLevel = (probablyBad ? DLVL_WARN : DLVL_INFO);
    //The rest of the operations depends on userSelect, so we ignore it if it doesn't exist.
    if (!userSelect.count(trackId)){
      if (!M || !M.getValidTracks().count(trackId)){
        DEBUG_MSG(printLevel, "Dropping invalid track %zu: %s", trackId, reason.c_str());
      }else if (M.hasEmbeddedFrames(trackId)){
        DEBUG_MSG(printLevel, "Dropping %s track %zu (raw): %s", meta.getCodec(trackId).c_str(), trackId, reason.c_str());
      }else{
        DEBUG_MSG(printLevel, "Dropping %s track %zu (lastP=%" PRIu64 "): %s",
                  meta.getCodec(trackId).c_str(), trackId, pageNumMax(trackId), reason.c_str());
      }
      return;
    }
    const Comms::Users &usr = userSelect.at(trackId);
    if (M && M.getValidTracks().count(trackId) && M.hasEmbeddedFrames(trackId)){
      DEBUG_MSG(printLevel, "Dropping %s track %zu (raw): %s", meta.getCodec(trackId).c_str(), trackId, reason.c_str());
    }else{
      if (!usr){
        if (!M || !M.getValidTracks().count(trackId)){
          DEBUG_MSG(printLevel, "Dropping invalid track %zu: %s", trackId, reason.c_str());
        }else{
          DEBUG_MSG(printLevel, "Dropping %s track %zu (lastP=%" PRIu64 "): %s",
                    meta.getCodec(trackId).c_str(), trackId, pageNumMax(trackId), reason.c_str());
        }
      }else{
        if (!M || !M.getValidTracks().count(trackId)){
          DEBUG_MSG(printLevel, "Dropping invalid track %zu: %s", trackId, reason.c_str());
        }else{
          DEBUG_MSG(printLevel, "Dropping %s track %zu@k%zu (nextP=%" PRIu64 ", lastP=%" PRIu64 "): %s",
                    meta.getCodec(trackId).c_str(), trackId, usr.getKeyNum() + 1,
                    pageNumForKey(trackId, usr.getKeyNum() + 1), pageNumMax(trackId), reason.c_str());
        }
      }
    }
    userSelect.erase(trackId);
    trackSelectionChanged();
  }

  /// Assumes at least one video track is selected.
  /// Seeks back in the buffer to the newest keyframe with a timestamp less than the current
  /// timestamp. Sets thisPacket to that frame, and then undoes the seek. The next call to
  /// prepareNext continues as if this function was never called.
  bool Output::getKeyFrame(){
    // store copy of current state
    Util::packetSorter tmp_buffer = buffer;
    std::map<size_t, Comms::Users> tmp_userSelect = userSelect;
    std::map<size_t, uint32_t> tmp_currentPage = currentPage;
    // The seek below starts no new pass: the playback resumes after the packets it already sent.
    const std::map<size_t, uint64_t> tmp_lastSentMs = lastSentMs;

    // reset the current packet to null, assuming failure
    thisPacket.null();

    // find the main track, check if it is video. Abort if not.
    size_t mainTrack = getMainSelectedTrack();
    if (mainTrack == INVALID_TRACK_ID || M.getType(mainTrack) != "video"){return false;}

    // we now know that mainTrack is a video track - let's do some work!
    // first, we remove all selected tracks and the buffer. Then we select only the main track.
    uint64_t currTime = currentTime();
    buffer.clear();
    userSelect.clear();
    userSelect[mainTrack].reload(streamName, mainTrack);
    trackSelectionChanged();
    // now, seek to the exact timestamp of the keyframe
    DTSC::Keys keys(M.getKeys(mainTrack));
    bool ret = false;
    if (!keys.getValidCount()){
      FAIL_MSG("No keyframes available on track %zu", mainTrack);
    }else{
      seek(keys.getTime(keys.getIndexForTime(currTime)));
      // attempt to load the key into thisPacket
      if (prepareNext()){
        WARN_MSG("Failed to load keyframe for %" PRIu64 "ms - continuing without it", currTime);
        ret = false;
      }
    }

    // restore state to before the seek/load
    // most of these can simply be copied back...
    buffer = tmp_buffer;
    lastSentMs = tmp_lastSentMs;
    userSelect.clear();
    // but the currentPage map must also load keys as needed
    for (std::map<size_t, uint32_t>::iterator it = tmp_currentPage.begin(); it != tmp_currentPage.end(); ++it){
      userSelect[it->first].reload(streamName, it->first);
      loadPageForKey(it->first, it->second);
      if (!curPage.count(it->first) || !curPage[it->first].mapped){
        //Sometimes the page load fails, drop it it such cases, only print an error if still trying to play
        if (keepGoing()){
          WARN_MSG("Dropping track due to getKeyFrame re-seek failure in track %zu", it->first);
        }
        userSelect.erase(it->first);
        trackSelectionChanged();
      }
    }
    // now we are back to normal and can return safely
    return ret;
  }

  /// Called whenever the current data page for a track is unloaded
  /// If the current packet is on this page, it's nulled to prevent access during or after the unload.
  void Output::invalidateDataPage(size_t trackId) {
    // If we're loading the track thisPacket is on, null it to prevent accesses.
    if (thisPacket && thisIdx == trackId) {
      thisPacket.null();
      thisData = 0;
      thisDataLen = 0;
    }
  }

  /// Called whenever the track page for a track is unloaded or reloaded
  /// Default implementation does nothing, but may be overridden by child classes to do things.
  void Output::invalidateTrackPage(size_t trackId) {}

  /// Attempts to prepare a new packet for output.
  /// If it returns zero and thisPacket evaluates to false, playback has completed.
  /// Could be called repeatedly in a loop if you really really want a new packet.
  /// \returns 0 if a packet was filled, suggested wait time in milliseconds otherwise
  size_t Output::prepareNext(){
    lastReadAttemptWasAtLivePoint = false;
    if (Util::Config::binaryType.load(std::memory_order_relaxed) == Util::PROCESS) {
      publishProcessSource(currentTime(), waitedForSource);
    }
    waitedForSource = false;
    size_t bufSize = buffer.size();
    if (!bufSize){
      thisPacket.null();
      if (isRecordingToFile && processingControlledRealtime()) {
        refreshProcessStreamState();
        if (processStreamState.sourceEof && !processStreamState.processProducersFinished) { return 50; }
      }
      INFO_MSG("Buffer completely played out");
      return 0;
    }
    // check if we have a next seek point for every track that is selected
    if (bufSize != userSelect.size()){
      INFO_MSG("Buffer/select mismatch: %zu/%zu - correcting", buffer.size(), userSelect.size());
      std::set<size_t> dropTracks;
      if (bufSize < userSelect.size()){
        // prepare to drop any selectedTrack without buffer entry
        for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it){
          if (!buffer.hasEntry(it->first)){dropTracks.insert(it->first);}
        }
      }else{
        // prepare to drop any buffer entry without selectedTrack
        buffer.getTrackList(dropTracks);
        for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it){
          dropTracks.erase(it->first);
        }
      }
      if (!dropTracks.size()) {
        Util::logExitReason(ER_INTERNAL_ERROR, "Could not equalize tracks");
        onFail(
          "Could not equalize tracks! This is very very very bad and I am now going to shut down to prevent worse.", true);
        parseData = false;
        return 0;
      }
      // actually drop what we found.
      // if both of the above cases occur, the next prepareNext iteration will take care of that
      for (std::set<size_t>::iterator it = dropTracks.begin(); it != dropTracks.end(); ++it){
        dropTrack(*it, "seek/select mismatch");
      }
      return 1;
    }

    Util::sortedPageInfo nxt;

    uint64_t nextTime;
    size_t trackTries = 0;
    const bool processControlled = processingControlledRealtime();
    const ProcessingBufferState bufferState = processingBuffer();
    std::map<size_t, IPC::sharedPage>::iterator cPageIt;
    //In case we're not in sync mode, we might have to retry a few times
    for (; trackTries < buffer.size(); ++trackTries){

      nxt = *(buffer.begin());

      if (trackAwaitingReload(M, nxt.tid)) {
        meta.reloadReplacedPagesIfNeeded();
        if (!M.trackLoaded(nxt.tid)) { return 50; }
      }
      if (!M.trackLoaded(nxt.tid)){
        dropTrack(nxt.tid, "disappeared from metadata");
        return 1;
      }

      // Check if we've reached the "dead point" - we're before the earliest buffer point!
      if (nxt.time < M.getFirstms(nxt.tid)) {
        atDeadPoint();
        return 2000;
      }

      bool processControlledRealtimeEnded = processingControlledRealtimeSelectionEnded(bufferState);
      if (bufferState == PROCESSING_BUFFER_GONE) {
        Util::logExitReason(ER_SHM_LOST, "stream buffer exited before this output played out its tracks");
        onFail("Stream buffer exited before this output played out its tracks", true);
        return 1;
      }
      bool processInputTrackEnded =
        processingInputTrackEnded(Util::Config::binaryType.load(std::memory_order_relaxed) == Util::PROCESS,
                                  M.getLive(), processControlled, M.isClaimed(nxt.tid), processStreamState.sourceEof);
      bool processTrackProducerEnded = processingTrackProducerEnded(
        M.getLive(), processingControlledRealtime(), processStreamState.sourceEof,
        processStreamState.processProducersFinished, M.getSourceTrack(nxt.tid) != INVALID_TRACK_ID, M.isClaimed(nxt.tid));
      bool processControlledTrackEnded = processControlledRealtimeEnded || processInputTrackEnded || processTrackProducerEnded;
      // A bounded read (a stop position, or a recording stop set by duration or recstop) of a
      // track without a producer, which the buffer does not keep for a returning one, whose
      // data stops short of that position: no more data in range can arrive.
      uint64_t readStopMs = 0;
      if (targetParams.count("stop")) {
        readStopMs = atoll(targetParams["stop"].c_str()) + M.getLimiterShift(nxt.tid);
      } else if (isRecordingToFile && targetParams.count("recstop")) {
        readStopMs = atoll(targetParams["recstop"].c_str()) + M.getLimiterShift(nxt.tid);
      }
      const bool boundedTrackExhausted =
        boundedReadTrackExhausted(readStopMs, M.getLive(), M.isClaimed(nxt.tid),
                                  M.getResumeUntil(nxt.tid) > Util::bootMS(), M.getNowms(nxt.tid), readStopMs);

      // Ensure we have the lookahead available. Once a process-controlled source has ended, a
      // bounded read's track can get no more data in range, or a track has no producer, no more
      // lookahead can arrive; drain the packets already present instead.
      if (waitForLiveLookAhead(M.getLive(), processControlledTrackEnded || boundedTrackExhausted || !M.isClaimed(nxt.tid),
                               needsLookAhead,
                               M.getNowms(nxt.tid), nxt.time)) {
        // Name the track gating the wait: a process output track that never
        // produces data (e.g. a sick thumbnailer's JPEG track) pins a
        // recording here invisibly otherwise. Log every 5s while stuck.
        uint64_t stallNowMs = Util::bootMS();
        // In a processing stream the buffer's hold goes by this reader's key, which is named once per
        // 5 s of media otherwise. A reader that starts to wait here names the key it stands at: with
        // the key it named up to 5 s ago it looks that far behind, and a feed that paused for it with
        // a buffer window that short never resumes.
        if (processControlled && (!lookaheadWait.active() || lookaheadWait.track() != nxt.tid) &&
            userSelect.count(nxt.tid) && userSelect[nxt.tid]) {
          userSelect[nxt.tid].setKeyNum(M.getKeyNumForTime(nxt.tid, nxt.time));
        }
        if (lookaheadWait.shouldLog(nxt.tid, stallNowMs)) {
          INFO_MSG("Waiting on lookahead for track %zu (%s) for %" PRIu64 "s (track nowms=%" PRIu64 ", lastms=%" PRIu64
                   ", want %" PRIu64 "+%" PRIu64 "ms)",
                   nxt.tid, M.getCodec(nxt.tid).c_str(), lookaheadWait.elapsedMs(stallNowMs) / 1000,
                   M.getNowms(nxt.tid), M.getLastms(nxt.tid), nxt.time, needsLookAhead);
        }
        int64_t waitTime = (nxt.time + needsLookAhead) - M.getNowms(nxt.tid);
        if (meta.reloadReplacedPagesIfNeeded()) { return 1; }
        waitedForSource = true;
        return waitTime > 0 ? waitTime : 1;
      }
      lookaheadWait.clear();

      if (M.hasEmbeddedFrames(nxt.tid)){
        if (nxt.ghostPacket){
          if (M.getEmbeddedTime(nxt.tid, nxt.partIndex, nxt.time)){
            nxt.ghostPacket = false;
          }else{
            // Embedded raw tracks have no data-page EOF path. Once their producer has
            // ended, a missing next frame means the previously emitted frame was the tail.
            if (processControlledTrackEnded || boundedTrackExhausted || !M.getLive()) {
              processingDrainedTracks.insert(nxt.tid);
              dropTrack(nxt.tid, "embedded frame track drained", false);
              return 1;
            }
            nxt.time = M.getNowms(nxt.tid);
            uint64_t newPart = M.getKeyNumForTime(nxt.tid, nxt.time);
            if (newPart >= nxt.partIndex){
              seek(nxt.time);
            }else{
              buffer.replaceFirst(nxt);
              playbackSleep(5);
            }
            lastReadAttemptWasAtLivePoint = true;
            waitedForSource = true;
            return 5;
          }
        }
        thisTime = nxt.time;
        thisIdx = nxt.tid;
        M.getEmbeddedData(nxt.tid, nxt.partIndex, thisData, thisDataLen);
        thisPacket.genericFill(thisTime, 0, thisIdx, 0, 0, 0, true);

        userSelect[nxt.tid].setKeyNum(nxt.partIndex);
        ++nxt.partIndex;

        // exchange the current packet in the buffer for the next one
        if (M.getEmbeddedTime(nxt.tid, nxt.partIndex, nxt.time)){
          nxt.ghostPacket = false;
        }else{
          nxt.time = M.getNowms(nxt.tid);
          uint64_t newPart = M.getKeyNumForTime(nxt.tid, nxt.time);
          if (newPart >= nxt.partIndex){
            seek(nxt.time);
            return 1;
          }else{
            nxt.ghostPacket = true;
          }
        }
        buffer.replaceFirst(nxt);
        lastSentMs[thisIdx] = thisTime;
        return 0;
      }

      // if we're going to read past the end of the data page...
      cPageIt = curPage.find(nxt.tid);
      const bool pageNotOpen = (cPageIt == curPage.end()) || !cPageIt->second.mapped;
      const bool atPageEnd =
        !pageNotOpen && (nxt.offset >= cPageIt->second.len || !*(uint32_t *)(cPageIt->second.mapped + nxt.offset));
      uint64_t nowMs = M.getNowms(nxt.tid);
      uint64_t lastMs = M.getLastms(nxt.tid);
      if (pageNotOpen || atPageEnd) {
        const bool laterPage = !pageNotOpen && currentPage[nxt.tid] < pageNumMax(nxt.tid);
        if (processingTrackDrained(M.getLive(), processingControlledRealtime(), processControlledTrackEnded,
                                   M.getLastms(nxt.tid), nxt.time, laterPage)) {
          processingDrainedTracks.insert(nxt.tid);
          dropTrack(nxt.tid, "process-controlled realtime track drained", false);
          return 1;
        }
        // For non-live, we may have just reached the end of the track. That's normal and fine, drop it.
        // A next packet at exactly the last time is the final packet itself, not yet on its page while
        // the input still loads it: the reader waits for it below, and drops the track once it read it.
        if (!M.getLive() && nxt.time > M.getLastms(nxt.tid)) {
          dropTrack(nxt.tid, "end of VoD track reached", false);
          return 1;
        }
        if (meta.reloadReplacedPagesIfNeeded()) { return 1; }
        // Check if there is a next page for the timestamp we're looking for.
        size_t targetPage = 0;
        size_t nextPage = 0;
        if (M.getLive()) {
          M.getPageNumbersForTime(nxt.tid, nxt.time, targetPage, nextPage);
        } else {
          filePagesForTime(nxt.tid, nxt.time, targetPage, nextPage);
        }

        // The packet we want is on the open page, which its input is still writing: wait for it there
        // instead of taking the next page, which would skip the rest of this one. A page that stops
        // growing for PAGE_FILL_WAIT_MS is taken as it is.
        if (atPageEnd && targetPage == currentPage[nxt.tid] && pageHoldsMoreParts(nxt.tid, nxt.offset)) {
          std::map<size_t, std::pair<uint64_t, uint64_t>>::iterator waited = pageFillWait.find(nxt.tid);
          if (waited == pageFillWait.end() || waited->second.first != nxt.offset) {
            pageFillWait[nxt.tid] = std::make_pair(nxt.offset, thisBootMs);
            buffer.replaceFirst(nxt);
            return 10;
          }
          if (thisBootMs - waited->second.second < PAGE_FILL_WAIT_MS) {
            buffer.replaceFirst(nxt);
            return 10;
          }
          WARN_MSG("Page %" PRIu32 " of track %zu holds parts that were not written within %" PRIu64 " ms; reading on",
                   currentPage[nxt.tid], nxt.tid, PAGE_FILL_WAIT_MS);
        }
        pageFillWait.erase(nxt.tid);
        if (pageNotOpen || lastMs > nxt.time || targetPage != currentPage[nxt.tid]) {
          nxt.offset = 0;
          // (Re)open targetPage, unless we're at the end of that page already and there's a nextPage available
          size_t pageToOpen = targetPage;
          if (atPageEnd && nextPage && targetPage == currentPage[nxt.tid]) { pageToOpen = nextPage; }
          // A file page that still has to be loaded may need the shared memory of the page read
          // so far, which is not freed while it stays mapped here, and nothing more is read from it.
          if (!M.getLive() && !pageNotOpen && pageToOpen != currentPage[nxt.tid] && pageNumForKey(nxt.tid, pageToOpen) == INVALID_KEY_NUM) {
            invalidateDataPage(nxt.tid);
            curPage.erase(nxt.tid);
            currentPage.erase(nxt.tid);
          }
          VERYHIGH_MSG("Switching page of track %zu to %zu", nxt.tid, pageToOpen);
          loadPageForKey(nxt.tid, pageToOpen);

          IPC::sharedPage & cPage = curPage[nxt.tid];
          // Only read the next time if the page load succeeded and there is a packet to read from
          if (cPage.mapped && cPage.mapped[0] == 'D') {
            // Find the next timestamp greater or equal to nxt.time and set the offset to it
            DTSC::Packet pkt(cPage.mapped, 0, true);
            while (pkt) {
              if (pkt.getTime() >= nxt.time) {
                nxt.time = pkt.getTime();
                break;
              }
              nxt.offset += pkt.getDataLen();
              pkt.reInit(cPage.mapped + nxt.offset, 0, true);
            }
            nxt.ghostPacket = false;
            nxt.unavailable = false;
          } else {
            nxt.ghostPacket = true;
            nxt.unavailable = true;
          }
          buffer.replaceFirst(nxt);
          return nxt.ghostPacket ? 10 : 1;
        }
        if (!nxt.ghostPacket && lastMs <= nxt.time) {
          // We're exactly at the end of the track - insert a ghost packet
          nxt.ghostPacket = true;
          DONTEVEN_MSG("Waiting at end of track - inserting ghost packet and waiting for data");
        }
        // We're still on the same page; ghost packets should update their time and retry later
        if (nxt.ghostPacket){
          if (boundedTrackExhausted) {
            processingDrainedTracks.insert(nxt.tid);
            dropTrack(nxt.tid, "no more data in range", false);
            return 1;
          }
          if (nxt.time < nowMs) {
            // Pretend we received data, to prevent timeouts
            lastReceive = thisBootMs;
          }
          // A live track without a producer played out its last packet (see the read loop below).
          // Once no published track of the stream has a producer either, the source ended and
          // the track ends here; a process-controlled stream ends its tracks by its own source and
          // producer state. While another publisher goes on, the buffer removes the track it left
          // when the next publisher session replaces it, and the reader waits for that, for as
          // long as a reader waits for the next packet of any track.
          if (M.getLive() && !M.isClaimed(nxt.tid) && lastMs <= nxt.time) {
            if (!processControlled && !publishedTrackHasProducer(M)) {
              liveEndedTracks.insert(nxt.tid);
              dropTrack(nxt.tid, "played out a live track that no producer writes to any more", false);
              return 1;
            }
            const bool feedPaused = processControlled && processingFeedPaused();
            if (feedPaused || waitedOnFeedPause) { feedPauseWaitMs = thisBootMs; }
            waitedOnFeedPause = feedPaused;
            if (std::max(lastReceive, feedPauseWaitMs) + dataWaitTimeout < thisBootMs) {
              dropTrack(nxt.tid, "EOP: data wait timeout");
              return 1;
            }
          }
          // Only update nxt.time if we don't have any new packets after our current time
          if (lastMs <= nxt.time) { nxt.time = nowMs; }
          buffer.replaceFirst(nxt);

          // If it's a live stream, request to be signalled on packet availability
          if (M.getLive()) { userSelect[nxt.tid].setKeyNum(std::string::npos); }

          // In non-sync mode, retry (replaceFirst already shuffled the packet order for us)
          if (!buffer.getSyncMode()) { continue; }

          waitedForSource = true;
          return 2000;
        }
        if (nxt.offset >= curPage[nxt.tid].len){
          INFO_MSG("Reading past end of page %s: %" PRIu64 " > %" PRIu64 " for time %" PRIu64 " on track %zu", curPage[nxt.tid].name.c_str(), nxt.offset, curPage[nxt.tid].len, nxt.time, nxt.tid);
          dropTrack(nxt.tid, "reading past end of page");
        }else{
          INFO_MSG("Invalid packet: no data @%" PRIu64 " in %s for time %" PRIu64 " on track %zu", nxt.offset, curPage[nxt.tid].name.c_str(), nxt.time, nxt.tid);
          dropTrack(nxt.tid, "zero packet");
        }
        return 1;
      }
      // We know this packet will be valid, pre-load it so we know its length
      DTSC::Packet preLoad(cPageIt->second.mapped + nxt.offset, 0, true);
      nxt.time = preLoad.getTime();

      nextTime = 0;

      // Check if we have a next valid packet
      if (cPageIt->second.len > nxt.offset+preLoad.getDataLen()+20 && memcmp(cPageIt->second.mapped + nxt.offset + preLoad.getDataLen(), "\000\000\000\000", 4)){
        nextTime = getDTSCTime(cPageIt->second.mapped, nxt.offset + preLoad.getDataLen());
        DTSC::Packet nextPacket(cPageIt->second.mapped + nxt.offset + preLoad.getDataLen(), 0, true);
        if (!nextPacket) {
          WARN_MSG("Next packet is available (offset %" PRIu64 " / %" PRIu64 " on %s), but has no time. Please warn the developers if you see this message!", nxt.offset, cPageIt->second.len, cPageIt->second.name.c_str());
          dropTrack(nxt.tid, "EOP: invalid next packet");
          return 1;
        }
        if (nextTime < nxt.time){
          std::stringstream errMsg;
          errMsg << "next packet has timestamp " << nextTime << " but current timestamp is " << nxt.time;
          dropTrack(nxt.tid, errMsg.str().c_str());
          return 1;
        }
        break;//Packet valid!
      }

      //no next packet on the current page
      if (meta.reloadReplacedPagesIfNeeded()){return 1;}

      //Check if this is the last packet of a VoD stream. Return success and drop the track.
      if (!M.getLive() && nxt.time >= M.getLastms(nxt.tid)){
        thisPacket.reInit(cPageIt->second.mapped + nxt.offset, 0, true);
        thisIdx = nxt.tid;
        thisTime = nxt.time;
        thisPacket.getString("data", thisData, thisDataLen);
        vodDrainedTracks.insert(nxt.tid);
        dropTrack(nxt.tid, "end of non-live track reached", false);
        return 0;
      }

      //Check if there exists a different page for the next key
      uint32_t thisKey = M.getKeyNumForTime(nxt.tid, nxt.time);
      uint32_t nextKeyPage = INVALID_KEY_NUM;
      // Make sure we only try to read the page for the next key if it actually should be available
      // Note: specifically does not apply limiter because these are page-related operations
      DTSC::Keys keys(M.getKeys(nxt.tid, false));
      // The next key of a file being on a later page means the next packet is there only once this
      // page holds nothing past this packet: while its input still writes it, the rest comes here.
      if (keys.getEndValid() > thisKey + 1) {
        if (M.getLive()) {
          nextKeyPage = M.getPageNumberForKey(nxt.tid, thisKey + 1);
        } else if (!pageHoldsMoreParts(nxt.tid, nxt.offset + preLoad.getDataLen())) {
          nextKeyPage = filePageForKey(nxt.tid, thisKey + 1);
        }
      }
      if (nextKeyPage != INVALID_KEY_NUM && nextKeyPage != currentPage[nxt.tid]){
        // If so, the next key is our next packet
        nextTime = keys.getTime(thisKey + 1);
        userSelect[nxt.tid].setKeyNum(thisKey + 1);

        //If the next packet should've been before the current packet, something is wrong. Abort, abort!
        if (nextTime < nxt.time){
          //Re-try the read in ~50ms, hoping this is a race condition we missed somewhere.
          Util::sleep(50);
          meta.reloadReplacedPagesIfNeeded();
          if (!M.trackLoaded(nxt.tid)) { return 1; }
          // Note: specifically does not apply limiter because these are page-related operations
          DTSC::Keys keys(M.getKeys(nxt.tid, false));
          nextTime = keys.getTime(thisKey + 1);
          //Still wrong? Abort, abort!
          if (nextTime < nxt.time){
            std::stringstream errMsg;
            errMsg << "next key (" << (thisKey+1) << ") time " << nextTime << " but current time " << nxt.time;
            errMsg << "; currPage=" << currentPage[nxt.tid] << ", nxtPage=" << nextKeyPage;
            errMsg << ", firstKey=" << keys.getFirstValid() << ", endKey=" << keys.getEndValid();
            dropTrack(nxt.tid, errMsg.str().c_str());
            return 1;
          }else{
            WARN_MSG("Recovered from race condition");
          }
        }
        break;
      }

      //Okay, there's no next page yet, and no next packet on this page either.
      //That means we're waiting for data to show up, somewhere.
      
      // If it's a live stream, request to be signalled on packet availability
      if (M.getLive()) {
        userSelect[nxt.tid].setKeyNum(std::string::npos);
        lastReadAttemptWasAtLivePoint = true;
      }

      // If now-ms is higher than current, we know we can safely return this packet at least
      if (M.getNowms(nxt.tid) > nxt.time) { break; }
      // This is the last packet in range of a bounded read's exhausted track: return it, and
      // the track ends at its page end.
      if (boundedTrackExhausted) { break; }
      // A live track without a producer gets no packet after its last one until a returning
      // publisher claims it again, so its last packet is complete: it does not wait for a next one,
      // which a stream whose source ended never writes.
      if (M.getLive() && !M.isClaimed(nxt.tid) && nxt.time >= M.getLastms(nxt.tid)) { break; }

      processControlledRealtimeEnded = processingControlledRealtimeSelectionEnded(bufferState);
      processTrackProducerEnded = processingTrackProducerEnded(
        M.getLive(), processingControlledRealtime(), processStreamState.sourceEof,
        processStreamState.processProducersFinished, M.getSourceTrack(nxt.tid) != INVALID_TRACK_ID, M.isClaimed(nxt.tid));
      if (processControlledRealtimeEnded || processInputTrackEnded || processTrackProducerEnded) { break; }

      // Unclaimed after source EOF: its producer is gone and none will start again.
      if (M.getLive() && processControlled && !M.isClaimed(nxt.tid) && processStreamState.sourceEof) {
        processingDrainedTracks.insert(nxt.tid);
        dropTrack(nxt.tid, "process-controlled realtime track ended", false);
        return 1;
      }

      //In non-sync mode, shuffle the just-tried packet to the end of queue and retry
      if (!buffer.getSyncMode()){
        buffer.moveFirstToEnd();
        continue;
      }

      // Set current packet to unavailable so that we fall back to the heuristic for next packet timing
      if (!nxt.unavailable){
        nxt.unavailable = true;
        buffer.replaceFirst(nxt);
      }

      // A process-controlled buffer that paused its feed for a slower recorder withholds this
      // data on purpose and resumes once that recorder caught up; waiting for it is no stall.
      // The pause uses none of the data wait: it counts from the first wait after the resume.
      const bool feedPaused = M.getLive() && processControlled && processingFeedPaused();
      if (feedPaused || waitedOnFeedPause) { feedPauseWaitMs = thisBootMs; }
      waitedOnFeedPause = feedPaused;
      // in sync mode, after ~25 seconds, give up and drop the track.
      if (std::max(lastReceive, feedPauseWaitMs) + dataWaitTimeout < thisBootMs) {
        //curPage[nxt.tid].mapped + nxt.offset + preLoad.getDataLen()
        WARN_MSG("Waiting at %s byte %" PRIu64, cPageIt->second.name.c_str(), nxt.offset + preLoad.getDataLen());
        dropTrack(nxt.tid, "EOP: data wait timeout");
        return 1;
      }
      //every ~1 second, check if the stream is not offline
      if (lastReceive + 1000 < thisBootMs) {
        uint8_t s = Util::getStreamStatus(streamName);
        if (s == STRMSTAT_OFFLINE) {
          serveOfflineResponse();
          thisPacket.null();
          return 0;
        }
        if (s == STRMSTAT_SHUTDOWN || s == STRMSTAT_OFF) {
          if (M.getLive() && processingControlledRealtime()) { break; }
          if (M.getLive()) {
            Util::logExitReason(ER_CLEAN_EOF, "Live stream source shut down");
            thisPacket.null();
            return 0;
          } else {
            bool restartWasOffline = false;
            if (!Util::startInput(streamName, "", true, false, {}, NULL, &restartWasOffline)) {
              if (restartWasOffline) {
                serveOfflineResponse();
                thisPacket.null();
                return 0;
              }
              Util::logExitReason(ER_UNKNOWN, "VoD stream source shut down and could not be restarted");
              thisPacket.null();
              return 0;
            }
          }
        }
      }

      //Fine! We didn't want a packet, anyway. Let's try again later.
      waitedForSource = true;
      return 2000;
    }

    if (trackTries == buffer.size()){
      //Fine! We didn't want a packet, anyway. Let's try again later.
      waitedForSource = true;
      return 2000;
    }

    // we've handled all special cases - at this point the packet should exist
    // let's load it
    thisPacket.reInit(cPageIt->second.mapped + nxt.offset, 0, true);
    // if it failed, drop the track and continue
    if (!thisPacket){
      dropTrack(nxt.tid, "packet load failure");
      return 1;
    }
    lastReceive = thisBootMs;
    waitedOnFeedPause = false;
    thisIdx = nxt.tid;
    thisTime = nxt.time;
    thisPacket.getString("data", thisData, thisDataLen);

    if (!userSelect[nxt.tid]){
      dropTrack(nxt.tid, "track is not alive!");
      return 1;
    }

    // In a processing stream, a reader that waited at the live point marked its key that way; reading
    // data again it has a position, which the buffer's hold needs at once: a slow reader would
    // otherwise look caught up until its next 5 s boundary.
    const size_t readerKey = processControlled ? userSelect[nxt.tid].getKeyNum() : 0;
    //Update keynum only when the second flips over in the timestamp
    //We do this because DTSC::Keys is pretty CPU-heavy
    if (nxt.time / 5000 < nextTime / 5000 || readerKey == std::string::npos || readerKey == 0xFFFFFFFFull) {
      uint32_t thisKey = M.getKeyNumForTime(nxt.tid, nxt.time);
      userSelect[nxt.tid].setKeyNum(thisKey);
    }

    // we assume the next packet is the next on this same page
    nxt.offset += thisPacket.getDataLen();
    if (!nextTime){
      // If time is not known yet, insert a ghostPacket with a known safe time
      // If the lastms has gone past our current position, this is not safe,
      // so we insert the current time again to force a re-check

      uint64_t trackNowMs = M.getNowms(nxt.tid);
      uint32_t partIndex = M.getPartIndex(nxt.time, nxt.tid);
      uint64_t dur = DTSC::Parts(M, nxt.tid).getDuration(partIndex);

      if (!dur) {
        if (trackNowMs > nxt.time) {
          nxt.ghostPacket = true;
          nxt.unavailable = true;
        } else {
          nxt.ghostPacket = false;
          nxt.unavailable = false;
        }
      } else {
        nxt.ghostPacket = false;
        nxt.unavailable = false;
        nxt.time += dur;
      }

    }else{
      nxt.time = nextTime;
      nxt.ghostPacket = false;
      nxt.unavailable = false;
    }
    ++nxt.partIndex;

    // exchange the current packet in the buffer for the next one
    buffer.replaceFirst(nxt);
    lastSentMs[thisIdx] = thisTime;
    return 0;
  }

  /// Returns the name as it should be used in statistics.
  /// Outputs used as an input should return INPUT, outputs used for automation should return OUTPUT, others should return their proper name.
  /// The default implementation is usually good enough for all the non-INPUT types.
  std::string Output::getStatsName(){
    if (isPushing()){return "INPUT:" + capa["name"].asStringRef();}
    if (config->hasOption("target") && config->getString("target").size()){
      return "OUTPUT:" + capa["name"].asStringRef();
    }
    return capa["name"].asStringRef();
  }

  /// Writes data to statConn once per second, or more often if force==true.
  /// Also handles push status updates
  void Output::stats(bool force){
    // cancel stats update if not initialized
    if (!isInitialized){return;}
    // also cancel if it has been less than a second since the last update
    // unless force is set to true
    uint64_t now = thisBootMs / 1000;
    if (now <= lastStats && !force){return;}
    collectRecordingGaps();

    if (isRecording()) {
      if (lastPushUpdate + 5 <= now){
        JSON::Value pStat;
        pStat["push_status_update"]["id"] = getpid();
        pStat["push_status_update"]["stream"] = streamName;
        if (config->hasOption("target")) { pStat["push_status_update"]["target"] = config->getString("target"); }
        if (getenv("MST_ORIG_TARGET")) { pStat["push_status_update"]["orig_target"] = getenv("MST_ORIG_TARGET"); }
        JSON::Value & pData = pStat["push_status_update"]["status"];
        pData["mediatime"] = currentTime();
        pData["media_tx"] = (lastPacketTime - lastSeekPos) + totalPlaytime;
        pData["active_seconds"] = (thisBootMs - outputStartMs) / 1000;
        pData["active_ms"] = thisBootMs - outputStartMs;
        pData["current_target"] = currentTarget;
        if (M && buffer.size()) { pData["latency"] = endTime() - currentTime(); }
        for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
          pData["tracks"].append((uint64_t)it->first);
        }
        if (statComm) {
          pData["bytes"] = statComm.getUp();
          uint64_t pktCntNow = statComm.getPacketCount();
          if (pktCntNow) {
            uint64_t pktLosNow = statComm.getPacketLostCount();
            static uint64_t prevPktCount = pktCntNow;
            static uint64_t prevLosCount = pktLosNow;
            uint64_t pktCntDiff = pktCntNow - prevPktCount;
            uint64_t pktLosDiff = pktLosNow - prevLosCount;
            if (pktCntDiff) { pData["pkt_loss_perc"] = (pktLosDiff * 100) / pktCntDiff; }
            pData["pkt_loss_count"] = pktLosNow;
            pData["pkt_retrans_count"] = statComm.getPacketRetransmitCount();
            prevPktCount = pktCntNow;
            prevLosCount = pktLosNow;
          }
        }
        Util::sendUDPApi(pStat);
        lastPushUpdate = now;
      }
    }

    // Disable stats for HTTP internal output
    if (Comms::sessionStreamInfoMode == SESS_HTTP_DISABLED && capa["name"].asStringRef() == "HTTP"){return;}
    if (getenv("NOSESS")) { return; } // Disable sessions and stats if NOSESS env variable is set
    if (getenv("MIST_ADMIN_HTTP")) { return; } // Disable sessions if using the admin_http feature
    if (capa["name"].asStringRef() == "JPG") { return; }

    // Set the token to the pid for outputs which do not generate it in the requestHandler
    if (!tkn.size()){ tkn = JSON::Value(getpid()).asString(); }

    if (!statComm){
      statComm.reload(streamName, getConnectedBinHost(), tkn, getStatsName(), reqUrl, false, false, viewerOrigin,
                      viewerReferer, playRewriteSource, UA);
    }
    if (!statComm &&
        !Comms::missingSessionEndsConnection(Util::Config::binaryType == Util::PROCESS, statComm.sessionStartFailed())) {
      lastStats = now;
      return;
    }
    if (!statComm){
      Util::logExitReason(ER_SHM_LOST, "could not connect to session %s", statComm.sessionId.c_str());
      onFail("Shutting down since this session is not allowed to view this stream");
      statComm.unload();
      return;
    }
    lastStats = now;
    if (!targetWaitStats && isRecording()) {
      targetWaitStats = &statComm;
      Socket::setBlockedSendCallback(keepTargetWaitStatsCurrent);
    }
    VERYHIGH_MSG("Writing stats: %s, %s, %" PRIu64 ", %" PRIu64, getConnectedHost().c_str(), streamName.c_str(),
                 myConn.dataUp(), myConn.dataDown());
    if (force || keepStatsActive()) { statComm.setNow(now); }
    connStats(now, statComm);
    statComm.setLastSecond(thisPacket ? thisPacket.getTime()/1000 : 0);
    statComm.setPid(getpid());
    if (statComm.getExit() || statComm.getStatus() & COMM_STATUS_REQDISCONNECT){
      if (leavingSession) {
        MEDIUM_MSG("Session %s ended as the connection moved on to another session", statComm.sessionId.c_str());
        return;
      }
      // For a process, a session that was told to stop is a request from the controller, which its
      // buffer does not answer with a restart. A session that ended because this process stalled
      // and stopped updating it is no such request.
      const bool controllerStop = Util::Config::binaryType == Util::PROCESS && (statComm.getStatus() & COMM_STATUS_SESSSTOP);
      sessionGaveUp = sessionEndedOutput();
      Util::logExitReason(controllerStop ? ER_CLEAN_CONTROLLER_REQ : ER_CLEAN_INTENDED_STOP, "shutdown due to session end");
      onFail("Shutting down due to session end");
      statComm.unload();
      return;
    }


    if (newUA && ((now - myConn.connTime()) >= uaDelay || !myConn) && UA.size()){
      JSON::Value APIcall;
      APIcall["tag_sessid"][statComm.sessionId] = "UA:"+UA;
      Util::sendUDPApi(APIcall);
      newUA = false;
    }

    if (isPushing()){
      for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
        if (it->second.getStatus() & COMM_STATUS_REQDISCONNECT){
          if (dropPushTrack(it->second.getTrack(), "disconnect request from buffer")){break;}
        }
        if (!it->second){
          if (dropPushTrack(it->second.getTrack(), "track mapping no longer valid")){break;}
        }
      }
    }
  }

  void Output::connStats(uint64_t now, Comms::Connections &statComm){
    statComm.setUp(myConn.dataUp());
    statComm.setDown(myConn.dataDown());
    statComm.setTime(now - myConn.connTime());
  }

  bool Output::dropPushTrack(uint32_t trackId, const std::string & dropReason){
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      if (it->second.getTrack() == trackId){
        WARN_MSG("Dropping input track %" PRIu32 ": %s", trackId, dropReason.c_str());
        userSelect.erase(it);
        trackSelectionChanged();
        return true;
        break;
      }
    }
    return false;
  }

  void Output::onRequest(){
    // simply clear the buffer, we don't support any kind of input by default
    myConn.Received().clear();
    wantRequest = false;
  }

  void Output::sendHeader(){
    // just set the sentHeader bool to true, by default
    sentHeader = true;
  }

  std::string Output::getExitTriggerPayload(bool includeTrackSummary) {
    uint64_t rightNow = Util::epoch();
    std::stringstream payl;
    payl << Triggers::payload({streamName, config->getString("target"), capa["name"].asStringRef(), ""});
    payl << myConn.dataUp() << '\n';
    payl << (Util::bootSecs() - myConn.connTime()) << '\n';
    payl << (rightNow - (Util::bootSecs() - myConn.connTime())) << '\n';
    payl << rightNow << '\n';
    if (firstPacketTime != 0xFFFFFFFFFFFFFFFFull){
      payl << (lastPacketTime - firstPacketTime) << '\n';
    }else{
      payl << 0 << '\n';
    }
    payl << firstPacketTime << '\n';
    payl << lastPacketTime << '\n';
    payl << Util::mRExitReason << '\n';
    payl << Triggers::payloadLine(Util::exitReason) << '\n';
    if (includeTrackSummary) {
      JSON::Value tracks;
      std::set<size_t> selectedTracks;
      for (const auto & it : userSelect) { selectedTracks.insert(it.first); }
      // The summary reports the tracks this output actually consumed (its own
      // selection = what a recording wrote), not whatever happens to still be
      // valid in the stream buffer at exit: process tracks may already be torn
      // down by then, and buffer tracks that appeared after the header was
      // written are not in the file at all.
      // What the recording wrote: the tracks still selected at exit plus every
      // track that was selected and dropped earlier (drained, end of VoD track,
      // producer ended). Only when neither is known (nothing was ever selected)
      // does the current buffer inventory stand in.
      std::set<size_t> finalTracks = selectedTracks;
      finalTracks.insert(recordedTracks.begin(), recordedTracks.end());
      if (!finalTracks.size() && M) { finalTracks = M.getValidTracks(true); }
      for (const auto & trackIdx : finalTracks) {
        JSON::Value & T = tracks.append();
        // A dropped track's snapshot was taken while its metadata was complete
        // and is the record of what was written; live metadata is read only for
        // tracks that never left the selection. Reading live metadata for a
        // dropped track risks zeroed dimensions/bounds after buffer teardown.
        const bool snapshot = recordedTrackDetails.count(trackIdx) > 0;
        const bool liveMeta = !snapshot && M && recordedTrackDescribable(M, trackIdx);
        if (snapshot) { T = recordedTrackDetails[trackIdx]; }
        T["idx"] = trackIdx;
        T["selected"] = (bool)(selectedTracks.count(trackIdx) || recordedTracks.count(trackIdx));
        const std::string knownSource = writtenSources.count(trackIdx) ? writtenSources[trackIdx] : std::string();
        if (liveMeta) { describeRecordedTrack(M, trackIdx, T, knownSource); }
        if (!T.isMember("source") && knownSource.size()) { T["source"] = knownSource; }
        if (writtenSpans.count(trackIdx)) {
          T["written_firstms"] = writtenSpans[trackIdx].first;
          T["written_lastms"] = writtenSpans[trackIdx].second;
        }
      }
      JSON::Value trackSummary;
      trackSummary["tracks"] = tracks;
      // The frames the live stream lost within the media time of this recording.
      if (isRecordingToFile && firstPacketTime != 0xFFFFFFFFFFFFFFFFull) {
        const RecordingGaps::Totals gaps = recordingGaps.within(firstPacketTime, lastPacketTime);
        if (gaps.frames) {
          JSON::Value & gap = trackSummary["gap"];
          gap["frames"] = gaps.frames;
          gap["missing_ms"] = gaps.missingMs;
          for (const MediaGap & range : gaps.ranges) {
            JSON::Value & r = gap["ranges"].append();
            r["firstms"] = range.firstMs;
            r["lastms"] = range.lastMs;
            r["frames"] = range.frames;
          }
          if (recordingGaps.incomplete) { gap["incomplete"] = true; }
        }
      }
      // Per-job feeder speed stats from the buffer's rate controller, for
      // process-controlled recordings. Lets RECORDING_END consumers see how
      // fast the job actually ran and what gated it, instead of inferring
      // from wall-clock alone.
      if (isRecordingToFile && processingControlledRealtime()) {
        refreshProcessStreamState();
        if (processStreamState.ticks) {
          JSON::Value & sp = trackSummary["speed"];
          sp["ticks"] = processStreamState.ticks;
          sp["min"] = processStreamState.speedMin;
          sp["avg"] = (double)processStreamState.speedSum / (double)processStreamState.ticks;
          sp["max"] = processStreamState.speedMax;
          sp["hard_slow_ticks"] = processStreamState.hardSlowTicks;
          sp["regular_slow_ticks"] = processStreamState.regularSlowTicks;
          sp["ramp_ups"] = processStreamState.rampUps;
          sp["lockout_ticks"] = processStreamState.lockoutTicks;
          sp["stale_hold_ticks"] = processStreamState.staleHoldTicks;
          sp["warmup_ticks"] = processStreamState.warmupTicks;
          sp["source_limited_ticks"] = processStreamState.sourceLimitedTicks;
          sp["processor_limited_ticks"] = processStreamState.processorLimitedTicks;
          sp["node_limited_ticks"] = processStreamState.nodeLimitedTicks;
          sp["achieved_input_avg"] = (double)processStreamState.inputSpeedSumQ16 / 65536.0 / (double)processStreamState.ticks;
          sp["achieved_output_avg"] =
            (double)processStreamState.outputSpeedSumQ16 / 65536.0 / (double)processStreamState.ticks;
          if (processStreamState.capacitySamples) {
            sp["processor_capacity_avg"] =
              (double)processStreamState.capacitySpeedSumQ16 / 65536.0 / (double)processStreamState.capacitySamples;
            sp["processor_capacity_samples"] = processStreamState.capacitySamples;
          }
        }
        if (procSourceEndedSinceMs) {
          trackSummary["drain_ms"] = Util::bootMS() - procSourceEndedSinceMs;
          INFO_MSG("Recording drain tail took %" PRIu64 "ms after source end", Util::bootMS() - procSourceEndedSinceMs);
        }
      }
      payl << trackSummary.toString() << '\n';
    }
    return payl.str();
  }

  void Output::discardFailedRecording() {
    if (!isRecordingToFile || !outputFailed || !currentTarget.size() || currentTarget == "-" ||
        targetParams.count("append") || targetParams.count("m3u8")) {
      return;
    }

    HTTP::URL target = HTTP::localURIResolver().link(currentTarget);
    if (!target.isLocalPath()) { return; }

    const std::string path = target.getFilePath();
    if (!unlink(path.c_str())) {
      INFO_MSG("Removed failed recording artifact '%s'", path.c_str());
    } else if (errno != ENOENT) {
      WARN_MSG("Could not remove failed recording artifact '%s': %s", path.c_str(), strerror(errno));
    }
  }

  void Output::recEndTrigger(){
    if (Util::Config::binaryType == Util::OUTPUT && config->hasOption("target") && Triggers::shouldTrigger("RECORDING_END", streamName)){
      Triggers::doTrigger("RECORDING_END", getExitTriggerPayload(true), streamName);
    }
  }

  void Output::outputEndTrigger(){
    if (Util::Config::binaryType == Util::OUTPUT && config->hasOption("target") && Triggers::shouldTrigger("OUTPUT_END", streamName)){
      Triggers::doTrigger("OUTPUT_END", getExitTriggerPayload(), streamName);
    }
  }

  bool Output::checkStreamKey() {
    // The requested name may still be a publishing credential. Only the
    // validated stream belongs in the log context.
    Util::setStreamName("");
    // No streamkey? Maybe its a valid JWT
    if (!Util::checkStreamKey(streamName)) {
      if (!JWT::isJWS(streamName)) { return false; }
      JWT::JWS jws(streamName, JWK_PERM_INPUT, true);
      if (!jws || jws.hasWildcard() || !jws.checkClaims("", getConnectedBinHost())) return false;

      // Attempt to validate the signature and replace streamname with 'sub' if so
      if (!jws.validateSignature()) return false;
      streamName = jws.getPayload()["sub"].asStringRef();
    }

    Util::sanitizeName(streamName);
    Util::setStreamName(streamName);

    // If a new input is started, default to this source URL
    sourceOverride = "push://STREAM_KEY_ONLY:STREAM_KEY_ONLY";

    pushing = true;
    std::string strmSource;

    // Initialize the stream source if needed, connect to it
    waitForStreamPushReady();
    // pull the source setting from metadata
    if (meta) { strmSource = meta.getSource(); }

    if (!strmSource.size()) {
      onFail("Push rejected: stream " + streamName + " not configured or unavailable", true);
      pushing = false;
      sourceOverride.clear();
      streamName.clear();
    }
    if ((strmSource.size() >= 7 && strmSource.substr(0, 7) != "push://") || strmSource.find("INTERNAL_") != std::string::npos) {
      onFail("Push rejected: stream " + streamName + " not a push-able stream", true);
      pushing = false;
      sourceOverride.clear();
      streamName.clear();
    }

    return true;
  }

  /// Checks if the set streamName allows pushes from this connector/IP/password combination.
  /// Runs all appropriate triggers and checks.
  /// Returns true if the push should continue, false otherwise.
  bool Output::allowPush(const std::string &passwd){
    pushing = true;
    std::string strmSource;

    Util::sanitizeName(streamName);
    Util::setStreamName(streamName);

    // Initialize the stream source if needed, connect to it
    waitForStreamPushReady();
    // pull the source setting from metadata
    if (meta){strmSource = meta.getSource();}

    if (!strmSource.size()){
      FAIL_MSG("Push rejected - stream %s not configured or unavailable", streamName.c_str());
      pushing = false;
      return false;
    }
    if ((strmSource.size() >= 7 && strmSource.substr(0, 7) != "push://") || strmSource.find("INTERNAL_") != std::string::npos){
      FAIL_MSG("Push rejected - stream %s not a push-able stream. (%s)", streamName.c_str(), strmSource.c_str());
      pushing = false;
      return false;
    }

    std::string source = strmSource.substr(7);
    std::string IP = source.substr(0, source.find('@'));

    /*LTS-START*/
    std::string password;
    if (source.find('@') != std::string::npos){
      password = source.substr(source.find('@') + 1);
      if (password != ""){
        if (password == passwd){
          INFO_MSG("Password accepted - ignoring IP settings.");
          IP = "";
        }else{
          INFO_MSG("Password rejected - checking IP.");
          if (IP == ""){IP = "deny-all.invalid";}
        }
      }
    }

    if (Triggers::shouldTrigger("STREAM_PUSH", streamName)){
      std::string payload = Triggers::payload({streamName, getConnectedHost(), capa["name"].asStringRef(), reqUrl});
      if (!Triggers::doTrigger("STREAM_PUSH", payload, streamName)){
        WARN_MSG("Push from %s rejected by STREAM_PUSH trigger", getConnectedHost().c_str());
        pushing = false;
        return false;
      }
    }
    /*LTS-END*/

    if (IP != ""){
      if (!Socket::isBinAddress(getConnectedBinHost(), IP)) {
        WARN_MSG("Push from %s rejected; not whitelisted", getConnectedHost().c_str());
        pushing = false;
        return false;
      }
    }
    initialize();
    return true;
  }

  /// Attempts to wait for a stream to finish shutting down if it is, then restarts and reconnects.
  void Output::waitForStreamPushReady(){
    uint8_t streamStatus = Util::getStreamStatus(streamName);
    MEDIUM_MSG("Current status for %s buffer is %u", streamName.c_str(), streamStatus);
    if (streamStatus == STRMSTAT_READY){
      reconnect();
      std::set<size_t> vTracks = M.getValidTracks(true);
      INFO_MSG("Stream already active (%zu valid tracks) - check if it's not shutting down...", vTracks.size());
      uint64_t oneTime = 0;
      uint64_t twoTime = 0;
      for (std::set<size_t>::iterator it = vTracks.begin(); it != vTracks.end(); ++it){
        if (M.getNowms(*it) > oneTime){oneTime = M.getNowms(*it);}
      }
      size_t waitNum = 0;
      while (twoTime <= oneTime + 100 && ++waitNum <= 20) {
        Util::wait(100);
        for (std::set<size_t>::iterator it = vTracks.begin(); it != vTracks.end(); ++it) {
          if (M.getNowms(*it) > twoTime) { twoTime = M.getNowms(*it); }
        }
      }
      if (twoTime <= oneTime + 100) {
        disconnect();
        INFO_MSG("Waiting for stream reset before attempting push input accept (%" PRIu64 " <= %" PRIu64 "+100)", twoTime, oneTime);
        while (streamStatus != STRMSTAT_OFF && streamStatus != STRMSTAT_OFFLINE && keepGoing()) {
          userSelect.clear();
          trackSelectionChanged();
          Util::wait(250);
          streamStatus = Util::getStreamStatus(streamName);
        }
        reconnect();
      }
    }
    while (((streamStatus != STRMSTAT_WAIT && streamStatus != STRMSTAT_READY) || !meta) && keepGoing()){
      INFO_MSG("Waiting for %s buffer to be ready... (%u)", streamName.c_str(), streamStatus);
      disconnect();
      streamStatus = Util::getStreamStatus(streamName);
      if (streamStatus == STRMSTAT_OFF || streamStatus == STRMSTAT_OFFLINE || streamStatus == STRMSTAT_WAIT ||
          streamStatus == STRMSTAT_READY) {
        INFO_MSG("Reconnecting to %s buffer... (%u)", streamName.c_str(), streamStatus);
        reconnect();
        if ((streamStatus == STRMSTAT_OFF || streamStatus == STRMSTAT_OFFLINE) && !M) { break; }
        streamStatus = Util::getStreamStatus(streamName);
      }
      if (((streamStatus != STRMSTAT_WAIT && streamStatus != STRMSTAT_READY) || !meta) && keepGoing()){
        Util::wait(100);
      }
    }
    if (streamStatus == STRMSTAT_READY || streamStatus == STRMSTAT_WAIT){reconnect();}
    if (!meta){
      onFail("Could not connect to stream data", true);
    }
  }

  void Output::selectAllTracks(){
    std::set<size_t> tracks = getSupportedTracks();
    for (std::set<size_t>::iterator it = tracks.begin(); it != tracks.end(); it++){
      userSelect[*it].reload(streamName, *it);
      markBufferHold(*it);
    }
    trackSelectionChanged();
  }

  /// A processing recording pins the buffer: the input keeps every key this
  /// reader has not written yet and paces its feed to it, instead of evicting
  /// the start of the recording while the header waits or the writer lags.
  void Output::markBufferHold(size_t trackIdx) {
    if (!(isRecordingToFile || isRecording())) { return; }
    std::map<size_t, Comms::Users>::iterator it = userSelect.find(trackIdx);
    if (it == userSelect.end() || !it->second) { return; }
    if (!processingControlledRealtime()) { return; }
    it->second.setStatus(it->second.getStatus() | COMM_STATUS_HOLDBUFFER);
  }

  /// Whether the stream this output reads is process-controlled, by its configuration page. The
  /// answer is kept while that page is: the controller flags it for reload and unlinks it before
  /// it writes a changed configuration on a new page. While the new page is not complete yet the
  /// previous answer stands. A stream without a configuration page is looked up again at most
  /// once a second. The answer of the last real page also stands while the page is missing: the
  /// controller removes a page that it cannot replace, and a recording that read its stream as not
  /// process-controlled from then on would end without the renditions it waits for.
  bool Output::processingControlledRealtime() const {
    std::string strName = streamName.substr(0, streamName.find_first_of("+ "));
    if (strName != streamConfName) {
      streamConfName = strName;
      streamConf = Util::RelAccX();
      streamConfPage.close();
      streamConfMissingMs = 0;
      streamConfProcessControlled = false;
    }
    const uint64_t now = Util::bootMS();
    // Outputs ask this several times per packet. A reload flag is seen at once; that the page was
    // unlinked (an fstat) is checked at most once a second, as a missing page is looked for again.
    if (streamConf.isReady() && !streamConf.isReload()) {
      if (now >= streamConfCheckedMs && now < streamConfCheckedMs + 1000) { return streamConfProcessControlled; }
      if (streamConfPage.exists()) {
        streamConfCheckedMs = now;
        return streamConfProcessControlled;
      }
    }
    if (streamConfMissingMs && now < streamConfMissingMs + 1000) { return streamConfProcessControlled; }
    streamConf = Util::RelAccX();
    char tmpBuf[NAME_BUFFER_SIZE];
    snprintf(tmpBuf, NAME_BUFFER_SIZE, SHM_STREAM_CONF, strName.c_str());
    streamConfPage.init(tmpBuf, 0, false, false);
    if (!streamConfPage) {
      streamConfMissingMs = now;
      return streamConfProcessControlled;
    }
    streamConfMissingMs = 0;
    Util::RelAccX conf(streamConfPage.mapped);
    if (!conf.isReady() || conf.isReload()) {
      streamConfPage.close();
      return streamConfProcessControlled;
    }
    streamConf = conf;
    DTSC::Scan streamCfg(streamConf.getPointer("dtsc_data"), streamConf.getSize("dtsc_data"));
    streamConfProcessControlled = streamCfg && streamCfg.getMember("process_controlled_realtime").asBool();
    return streamConfProcessControlled;
  }

  /// Remembers the type of a selected track that is leaving the selection
  /// because it left the stream. Tracks deselected while still valid (drained,
  /// end of a VoD track, a changed selection) are not losses.
  void Output::noteSelectedTrackLost(size_t trackIdx) {
    if (!isRecordingToFile || !M || M.trackValid(trackIdx)) { return; }
    // The type field stays readable after the buffer invalidated the track.
    const std::string type = M.getType(trackIdx);
    if (type.empty() || lostSelectedTypes.count(type)) { return; }
    INFO_MSG("Selected %s track %zu left the stream", type.c_str(), trackIdx);
    lostSelectedTypes.insert(type);
  }

  /// True when selecting this track would put a new track in the place of a
  /// selected track of the same type that left the stream, or that lost its
  /// producer and waits for a returning publisher to resume it: a new track of
  /// that type comes from a publisher that did not resume it. Process-controlled
  /// recordings follow their processes' track lifecycle and never qualify.
  bool Output::replacesLostSelectedTrack(size_t trackIdx) const {
    if (!isRecordingToFile || userSelect.count(trackIdx) || processingControlledRealtime()) { return false; }
    const std::string type = M.getType(trackIdx);
    if (lostSelectedTypes.count(type)) { return true; }
    if (!M.getLive()) { return false; }
    for (const auto & selected : userSelect) {
      if (M.trackValid(selected.first) && M.getType(selected.first) == type && !M.isClaimed(selected.first)) {
        return true;
      }
    }
    return false;
  }

  /// Records a track this recording wrote, with a snapshot of its metadata,
  /// so the exit summary can still describe it after it left the selection
  /// and after the buffer tore it down.
  void Output::rememberRecordedTrack(size_t trackIdx) {
    recordedTracks.insert(trackIdx);
    if (recordedTrackDetails.count(trackIdx) || !M) { return; }
    if (!recordedTrackDescribable(M, trackIdx)) { return; }
    describeRecordedTrack(M, trackIdx, recordedTrackDetails[trackIdx]);
  }

  /// Whether the stream buffer ended this processing recording: when it shuts down it asks every
  /// reader to disconnect before it drains, and it can exit or be killed.
  bool Output::bufferEndedOutput() {
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it) {
      if (it->second && (it->second.getStatus() & COMM_STATUS_REQDISCONNECT)) { return true; }
    }
    return processingBufferState(true, true, Util::getStreamStatus(streamName), streamInputAlive()) != PROCESSING_BUFFER_ALIVE;
  }

  /// Whether the session of this output ended without being told to stop, which also ends this
  /// output. A session does so when its connections stopped updating it: this process stalled.
  bool Output::sessionEndedOutput() {
    if (sessionGaveUp) { return true; }
    if (!statComm) { return false; }
    return (statComm.getExit() || (statComm.getStatus() & COMM_STATUS_REQDISCONNECT)) &&
      !(statComm.getStatus() & COMM_STATUS_SESSSTOP);
  }

  /// The buffer of the process-controlled live stream this output reads (see
  /// processingBufferState); alive for any other stream.
  ProcessingBufferState Output::processingBuffer() {
    if (!M || !M.getLive() || !processingControlledRealtime()) { return PROCESSING_BUFFER_ALIVE; }
    return processingBufferState(true, true, Util::getStreamStatus(streamName), streamInputAlive());
  }

  /// Whether the input process holding the stream this output reads still exists: the process
  /// its input PID page names (which marks a buffer that died under it invalid). Once that process
  /// is gone the page is read again, as it can name a restarted input by now. True while the page
  /// is not found, which is looked for again at most once a second.
  bool Output::streamInputAlive() {
    const uint64_t now = Util::bootMS();
    // Asked once or more per packet: an input seen alive within the last 100 ms still counts as alive.
    if (streamInputPid && now >= streamInputAliveMs && now < streamInputAliveMs + 100) { return true; }
    if (streamInputPid && (!kill(streamInputPid, 0) || errno == EPERM)) {
      streamInputAliveMs = now;
      return true;
    }
    const bool hadInput = streamInputPid;
    if (!hadInput && streamInputPidReadMs && now < streamInputPidReadMs + 1000) { return true; }
    streamInputPidReadMs = now;
    streamInputPid = 0;
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_IPID, streamName.c_str());
    IPC::sharedPage pidPage(pageName, 8, false, false);
    if (pidPage && pidPage.len >= sizeof(uint64_t)) { streamInputPid = (pid_t) * (uint64_t *)pidPage.mapped; }
    if (!streamInputPid) { return !hadInput; }
    return !kill(streamInputPid, 0) || errno == EPERM;
  }

  /// Whether the process-controlled buffer of this stream currently pauses its source feed.
  bool Output::processingFeedPaused() const {
    const IPC::sharedPage & statePage = Util::streamStatePage(streamName);
    return statePage && statePage.len > STRMSTATE_PROCESS_FEED_PAUSED_OFFSET &&
      statePage.mapped[STRMSTATE_PROCESS_FEED_PAUSED_OFFSET];
  }

  /// Whether this push stops reading its sender while the buffer pauses the feed: its media arrives
  /// on the connection, a stream socket or a pipe, so the sender waits on flow control and nothing
  /// is lost. A protocol whose media comes in over UDP answers false: what it does not read, the
  /// kernel or the protocol's own latency window drops.
  bool Output::pushBackpressure() {
    const int sock = myConn.getPureSocket();
    if (sock == -1) { return (bool)myConn; }
    int type = 0;
    socklen_t len = sizeof(type);
    return !getsockopt(sock, SOL_SOCKET, SO_TYPE, &type, &len) && type == SOCK_STREAM;
  }

  /// Whether this push into a process-controlled stream waits for the buffer to resume its feed. The
  /// buffer pauses the feed while the source leads its slowest consequential reader by the hold
  /// threshold, as for a realtime file input; a push that kept reading would grow the buffer until
  /// it refuses frames. Process sinks are left out: their output is what the feed may wait for.
  /// Before any of its tracks is valid the push reads on, since processes start only once tracks are.
  /// A push also stops where the buffer would pause the feed (FeedHolds): a sender with a backlog,
  /// such as what its socket buffers held through a pause, sends it at once, and the buffer
  /// notices the lead it makes only on its next scan of its readers.
  bool Output::pushHeldByFeedPause() {
    if (!isPushing() || Util::Config::binaryType.load(std::memory_order_relaxed) != Util::OUTPUT) { return false; }
    const bool paused = processingFeedPaused();
    if (!paused) { pushFeedPauseLogged = false; }
    bool anyValid = false;
    for (const auto & sel : userSelect) {
      if (M.trackValid(sel.first)) { anyValid = true; }
    }
    if (!anyValid) { return false; }
    if (!paused) {
      const IPC::sharedPage & statePage = Util::streamStatePage(streamName);
      FeedHolds holds;
      if (!holds.read(statePage.mapped, statePage.len)) { return false; }
      const bool reached = holds.reached([&](size_t track, uint64_t & ms) {
        if (!M.trackLoaded(track) || !M.trackValid(track)) { return false; }
        ms = M.getLastms(track);
        return true;
      });
      return reached && pushBackpressure();
    }
    if (pushBackpressure()) { return true; }
    if (!pushFeedPauseLogged) {
      pushFeedPauseLogged = true;
      WARN_MSG("The processing feed of %s is paused, but this %s push cannot be slowed without losing data; "
               "reading on",
               streamName.c_str(), capa["name"].asStringRef().c_str());
    }
    return false;
  }

  /// Whether this push holds back what it would send its sender unasked, such as acknowledgements,
  /// because data from a feed pause is still unread. A sender that finished during the pause has
  /// closed its socket with its last data still queued in its own kernel: anything sent to that
  /// socket makes its kernel reset the connection and drop that data, and the reset drops what
  /// arrived here unread too. Once a read finds nothing pending, the sender has nothing queued
  /// that could be lost and replies go out again; one that waits for them sends nothing meanwhile,
  /// so it gets them then.
  bool Output::pushRepliesDeferred() {
    if (!pushCatchingUp) { return false; }
    if (myConn && myConn.Received().size()) { return true; }
    const int fd = myConn.getPureSocket();
    if (fd != -1) {
      struct pollfd state = {fd, POLLIN, 0};
      if (poll(&state, 1, 0) > 0 && state.revents) { return true; }
    }
    pushCatchingUp = false;
    return false;
  }

  /// Fails a processing recording of a stream that misses a frame, unless it already failed by
  /// itself. A recording that waits for media does so at once: what it waits for may be the frame
  /// that was refused. A plain live recording records on and reports the frames it misses
  /// (collectRecordingGaps).
  bool Output::failForRefusedFrame() {
    if (!isRecordingToFile || !processingControlledRealtime()) { return false; }
    if (Util::exitReason[0] && strncmp(Util::mRExitReason, "CLEAN", 5)) { return false; }
    refreshProcessStreamState();
    if (processStreamState.frameRefused == FRAME_REFUSED_NONE) { return false; }
    Util::exitReason[0] = 0;
    outputFailed = true;
    logRefusedFrame(processStreamState.frameRefused);
    return true;
  }

  /// Reads the runs of frames the stream lost from its state page while this recording runs, so
  /// that its end can report those within the time it recorded, as ffmpeg and OBS do: a lost frame
  /// cannot be recorded again, and the rest of the recording is still good.
  void Output::collectRecordingGaps() {
    if (!isRecordingToFile || !streamName.size()) { return; }
    const IPC::sharedPage & statePage = Util::streamStatePage(streamName);
    if (statePage) { recordingGaps.collect(statePage.mapped, statePage.len); }
  }

  /// Logs why a frame is missing from the stream as the exit reason of this recording.
  void Output::logRefusedFrame(uint8_t refused) {
    switch (refused) {
      case FRAME_REFUSED_SOURCE_PAGE_FULL:
        // The only reason that is the same on every node and in every attempt.
        Util::logExitReason(ER_UNSUPPORTED, "a frame of the source did not fit its data page");
        break;
      case FRAME_REFUSED_SHM_BUSY:
        Util::logExitReason(ER_MEMORY, "not enough shared memory was available to store every frame");
        break;
      case FRAME_REFUSED_SHM_SMALL:
        Util::logExitReason(ER_MEMORY, "this node has too little shared memory to store every frame");
        break;
      case FRAME_REFUSED_NO_PAGE:
        Util::logExitReason(ER_SHM_LOST, "a data page for the stream could not be created");
        break;
      default: Util::logExitReason(ER_INTERNAL_ERROR, "a frame of the stream did not fit its data page");
    }
  }

  /// Remembers how far the source of every derived track this recording wrote has reached.
  void Output::noteWrittenSourceEnds() {
    if (!M) { return; }
    for (const auto & it : writtenSourceTracks) {
      if (!M.trackLoaded(it.second)) { continue; }
      const uint64_t sourceEnd = M.getLastms(it.second);
      if (sourceEnd > writtenSourceEnds[it.first]) { writtenSourceEnds[it.first] = sourceEnd; }
    }
  }

  /// Fails a processing recording that played out to its end but misses the end of a process
  /// output track it wrote (processingRecordingTrackCutShort): the producer of that track stopped
  /// before its source did, so the file is incomplete although the recording reached its end.
  /// The end it is held to is its source's end, or the end of the recording when that came
  /// first (a planned stop). The reason names the first such track.
  bool Output::failForTrackCutShort() {
    noteWrittenSourceEnds();
    const bool endOfStream = !strcmp(Util::mRExitReason, ER_CLEAN_EOF);
    for (const auto & it : writtenSourceTracks) {
      const size_t trackIdx = it.first;
      const auto span = writtenSpans.find(trackIdx);
      const auto sourceEnd = writtenSourceEnds.find(trackIdx);
      if (span == writtenSpans.end() || sourceEnd == writtenSourceEnds.end()) { continue; }
      uint64_t end = sourceEnd->second;
      if (!endOfStream && lastPacketTime < end) { end = lastPacketTime; }
      JSON::Value track;
      if (recordedTrackDetails.count(trackIdx)) {
        track = recordedTrackDetails[trackIdx];
      } else if (M && recordedTrackDescribable(M, trackIdx)) {
        describeRecordedTrack(M, trackIdx, track);
      }
      const std::string type = track["type"].asString();
      const std::string codec = track["codec"].asString();
      const uint64_t keyInterval = writtenKeyIntervals.count(trackIdx) ? writtenKeyIntervals[trackIdx].second : 0;
      if (!processingRecordingTrackCutShort(true, type, codec, span->second.second, end, processingTrackEndToleranceMs(keyInterval))) {
        continue;
      }
      std::string name = type + " track " + std::to_string(trackIdx) + " (" + codec;
      if (track["width"].asInt() && track["height"].asInt()) {
        name += " " + track["width"].asString() + "x" + track["height"].asString();
      }
      if (writtenSources.count(trackIdx)) { name += " from " + writtenSources[trackIdx]; }
      name += ")";
      Util::exitReason[0] = 0;
      outputFailed = true;
      Util::logExitReason(ER_TRACK_CUT_SHORT, "%s ends at %" PRIu64 "ms, %" PRIu64 "ms before its source ends at %" PRIu64 "ms: its process stopped early",
                          name.c_str(), span->second.second, end - span->second.second, end);
      return true;
    }
    return false;
  }

  void Output::refreshProcessStreamState() {
    const IPC::sharedPage & statePage = Util::streamStatePage(streamName);
    ProcessStreamState current;
    if (!statePage || !current.read(statePage.mapped, statePage.len)) { return; }
    // A frame that was refused stays missing, also when a restarted buffer cleared the page.
    if (current.frameRefused == FRAME_REFUSED_NONE) { current.frameRefused = processStreamState.frameRefused; }
    const bool sourceResumed = processStreamState.sourceEof && !current.sourceEof;
    processStreamState = current;
    if (current.sourceEof) {
      if (!procSourceEndedSinceMs) { procSourceEndedSinceMs = Util::bootMS(); }
    } else {
      // A resumable producer came back; measure a future EOF from the new loss.
      procSourceEndedSinceMs = 0;
      if (sourceResumed) { processingDrainedTracks.clear(); }
    }
  }

  bool Output::processingControlledRealtimeSelectionEnded(ProcessingBufferState bufferState) {
    if (!M || !M.getLive()) { return false; }

    const bool processControlled = processingControlledRealtime();
    if (!processControlled) { return false; }
    refreshProcessStreamState();
    if (bufferState == PROCESSING_BUFFER_DRAINING) { return true; }
    bool anySelectedTrackClaimed = false;
    for (std::map<size_t, Comms::Users>::const_iterator it = userSelect.begin(); it != userSelect.end(); ++it) {
      if (M.isClaimed(it->first)) {
        anySelectedTrackClaimed = true;
        break;
      }
    }
    return processingSelectedProducersEnded(true, processControlled, processStreamState.processProducersFinished, anySelectedTrackClaimed);
  }

  bool Output::processingRecordingTracksReady() {
    const ProcessingRecordingGateWork work = processingRecordingGateWork(sentHeader, thisBootMs, recordingReselectMs);
    if (work == PROCESSING_GATE_SKIP) { return true; }
    if (work == PROCESSING_GATE_RESELECT) { recordingReselectMs = thisBootMs; }
    const bool hasMetadata = M;
    const bool processControlled = hasMetadata && processingControlledRealtime();
    // Before the header the gate holds until the track set is known (see below);
    // no stream state releases it. After the header it only keeps reselecting
    // (see processingRecordingGateWork), which is how a replaced producer is
    // noticed and the recording retried, until the stream drains.
    const bool gateReleased = sentHeader && Util::getStreamStatus(streamName) == STRMSTAT_SHUTDOWN;
    refreshProcessStreamState();
    if (!processingRecordingNeedsTrackGate(isRecordingToFile, hasMetadata, processControlled, gateReleased)) {
      recordingHeaderWaitLog.clear();
      return true;
    }

    // The graph names the outputs the configured processes will add; this recording waits for the
    // ones its own track selection takes from the stream once they all exist.
    JSON::Value graph;
    {
      char pageName[NAME_BUFFER_SIZE];
      snprintf(pageName, sizeof(pageName), SHM_STREAM_PGRAPH, streamName.c_str());
      IPC::sharedPage graphPage(pageName, PROCESS_GRAPH_PAGE_LEN, false, false);
      if (!readProcessGraphPage(graphPage, graph)) { graph.null(); }
      graphPage.master = false;
    }
    const bool graphResolved = graph["resolved"].asBool();
    if (!graphResolved) {
      if (recordingHeaderWaitLog.shouldLog("graph", Util::bootMS())) {
        INFO_MSG("Waiting for the processing graph before recording header");
      }
      return false;
    }

    meta.reloadReplacedPagesIfNeeded();
    const std::pair<std::set<size_t>, std::set<size_t>> withData = processingRecordingSnapshotThenSelect([this]() {
      return std::make_pair(M.getValidTracks(true), tracksWithDataAnyMask(M));
    }, [this]() { selectDefaultTracks(); });
    if (work == PROCESSING_GATE_RESELECT) { return true; }
    const std::set<size_t> & validTracksWithData = withData.first;
    size_t expectedOutputTracks = 0;
    size_t readyOutputTracks = 0;
    std::set<std::string> acknowledged;
    jsonForEachConst (graph["ready_outputs"], it) { acknowledged.insert(it->asString()); }
    recordingExpectedOutputs(M, withData.second, graph["outputs"], targetParams, capa, UA, expectedOutputTracks,
                             readyOutputTracks, &acknowledged);

    // Every original video and audio track must have data, selected or not: a
    // processing stream's media originals all come from its one input, and a
    // selector that names a track with no data yet (by id, say) matches
    // nothing, so a header written then would leave that track out for good.
    // Other originals (metadata, subtitles) can stay empty for the whole
    // stream, so they count only when this output selects them. Once the
    // source ended no original can get data any more, so the originals with
    // data are exactly the ones the header needs.
    size_t selectedOriginalTracks = 0;
    size_t readyOriginalTracks = 0;
    for (const size_t track : processGraphOriginalTracks(M, false)) {
      const std::string type = M.getType(track);
      if (!processingOriginalNeededForHeader(type, userSelect.count(track), processStreamState.sourceEof,
                                             withData.second.count(track))) {
        continue;
      }
      // A graph resolved before this original arrived does not expect its outputs yet.
      if (!processGraphCoversOriginal(graph, track)) {
        if (recordingHeaderWaitLog.shouldLog("graph-original", Util::bootMS())) {
          INFO_MSG("Waiting for the processing graph to include original track %zu before recording header", track);
        }
        return false;
      }
      ++selectedOriginalTracks;
      if (withData.second.count(track)) { ++readyOriginalTracks; }
    }
    size_t readySelectedOutputTracks = 0;
    size_t selectedOutputTracks = 0;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it) {
      if (M.getSourceTrack(it->first) == INVALID_TRACK_ID) { continue; }
      ++selectedOutputTracks;
      if (validTracksWithData.count(it->first)) { ++readySelectedOutputTracks; }
    }

    if (processingRecordingTrackCountsReady(graphResolved, expectedOutputTracks, readyOutputTracks, selectedOriginalTracks,
                                            readyOriginalTracks, selectedOutputTracks, readySelectedOutputTracks)) {
      recordingHeaderWaitLog.clear();
      if (!sentHeader) {
        INFO_MSG("Recording header: %zu original tracks and %zu/%zu expected processing outputs ready",
                 readyOriginalTracks, readyOutputTracks, expectedOutputTracks);
      }
      return true;
    }
    char waitState[128];
    snprintf(waitState, sizeof(waitState), "%zu/%zu %zu/%zu %zu/%zu", readyOriginalTracks, selectedOriginalTracks,
             readyOutputTracks, expectedOutputTracks, readySelectedOutputTracks, selectedOutputTracks);
    if (recordingHeaderWaitLog.shouldLog(waitState, Util::bootMS())) {
      INFO_MSG("Waiting for processing tracks before recording header: %zu/%zu original tracks ready, %zu/%zu expected "
               "processing outputs ready (%zu/%zu selected)",
               readyOriginalTracks, selectedOriginalTracks, readyOutputTracks, expectedOutputTracks,
               readySelectedOutputTracks, selectedOutputTracks);
    }
    return false;
  }
}// namespace Mist
