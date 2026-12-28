#include "output_hls.h"

#include "output_track_readiness.h"

#include <mist/encode.h>
#include <mist/langcodes.h>
#include <mist/stream.h>
#include <mist/triggers.h>
#include <mist/url.h>

#include <unistd.h>

namespace Mist{
  bool OutHLS::isReadyForPlay(){
    if (!isInitialized){return false;}
    meta.reloadReplacedPagesIfNeeded();
    if (!M.getValidTracks().size()){return false;}
    uint32_t mainTrack = outputSelectionTimingTrack(M, targetParams, capa, UA);
    if (mainTrack == INVALID_TRACK_ID){return false;}
    DTSC::Fragments fragments(M.fragments(mainTrack));
    if (fragments.getValidCount() > 4) { return true; }
    // A cold HLS viewer can play a partial fragment window after 5 s. This waits for
    // fragments on an available video track; the generic waittrackcount path's 120 s
    // default instead allows explicitly requested additional tracks to appear.
    // maxwaittrackms overrides this HLS startup bound as well.
    const uint64_t maxWait = targetParams.count("maxwaittrackms") ? JSON::Value(targetParams["maxwaittrackms"]).asInt() : 5000;
    return fragments.getValidCount() && outputAgeMs() > maxWait;
  }

  /// Whether an output with these capabilities carries a codec to a client with this user agent:
  /// the codec is in its codec lists and its "exceptions" allow the user agent.
  static bool carriesCodec(const JSON::Value & outputCapa, const std::string & codec, const std::string & agent) {
    bool listed = false;
    jsonForEachConst (outputCapa["codecs"], set) {
      jsonForEachConst (*set, group) {
        jsonForEachConst (*group, entry) {
          const std::string & name = entry->asStringRef();
          if (name == codec || name == "+" + codec) { listed = true; }
        }
      }
    }
    if (!listed) { return false; }
    const std::string key = "codec:" + codec;
    return !outputCapa["exceptions"].isMember(key) || Util::checkException(outputCapa["exceptions"][key], agent);
  }

  /// The video tracks of the stream that this output does not carry to this client. TS carries
  /// no AV1, VP8 or VP9, and HLS carries HEVC in fMP4 only, so a client that names itself does
  /// not get HEVC in TS either (capa "exceptions").
  std::set<size_t> OutHLS::uncarriedVideo() {
    std::set<size_t> uncarried;
    for (const size_t track : M.getValidTracks()) {
      if (M.getType(track) == "video" && !carriesCodec(capa, M.getCodec(track), UA)) { uncarried.insert(track); }
    }
    return uncarried;
  }

  /// Whether a configured CMAF output, which serves HLS in fMP4 next to this one, carries all of
  /// these tracks to this client.
  bool OutHLS::cmafCarries(const std::set<size_t> & tracks) {
    bool configured = false;
    {
      Util::DTSCShmReader rProto(SHM_PROTO);
      DTSC::Scan protocols = rProto.getScan();
      for (unsigned int i = 0; i < protocols.getSize(); ++i) {
        const std::string connector = protocols.getIndice(i).getMember("connector").asString();
        if (connector == "CMAF" || connector == "CMAF.exe") { configured = true; }
      }
    }
    if (!configured) { return false; }
    Util::DTSCShmReader rCapa(SHM_CAPA);
    const JSON::Value cmafCapa = rCapa.getMember("connectors").getMember("CMAF").asJSON();
    for (const size_t track : tracks) {
      if (!carriesCodec(cmafCapa, M.getCodec(track), UA)) { return false; }
    }
    return true;
  }

  ///\brief Builds an index file for HTTP Live streaming.
  ///\return The index file for HTTP Live Streaming.
  std::string OutHLS::liveIndex(){
    std::stringstream result;
    selectDefaultTracks();
    result << "#EXTM3U\r\n";
    // A video track this playlist leaves out is named, so that it is not missing without a trace.
    for (const size_t track : uncarriedVideo()) {
      result << "## NOTE: Track " << track << " (" << M.getCodec(track)
             << ") is available, but not in this playlist: this output cannot carry it to this client\r\n";
      WARN_MSG("HLS playlist without video track %zu (%s): this output cannot carry it to this client, and no CMAF "
               "output is configured that carries it",
               track, M.getCodec(track).c_str());
    }
    size_t audioId = INVALID_TRACK_ID;
    size_t vidTracks = 0;
    bool hasSubs = false;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it){
      if (M.getType(it->first) == "audio" &&
          (audioId == INVALID_TRACK_ID || (M.getCodec(audioId) != "AAC" && M.getCodec(it->first) == "AAC"))) {
        audioId = it->first;
      }
      if (!hasSubs && M.getCodec(it->first) == "subtitle"){hasSubs = true;}
    }
    std::string tknStr;
    if (tkn.size() && Comms::tknMode & 0x04){tknStr = "?tkn=" + tkn;}
    if (targetParams.count("start")){
      if (tknStr.size()){ tknStr += "&"; }else{ tknStr = "?"; }
      tknStr += "start="+targetParams["start"];
    }
    if (targetParams.count("stop")){
      if (tknStr.size()){ tknStr += "&"; }else{ tknStr = "?"; }
      tknStr += "stop="+targetParams["stop"];
    }
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it){
      if (M.getType(it->first) == "video"){
        ++vidTracks;
        int bWidth = M.getBps(it->first);
        if (bWidth < 5){bWidth = 5;}
        if (audioId != INVALID_TRACK_ID){bWidth += M.getBps(audioId);}
        result << "#EXT-X-STREAM-INF:PROGRAM-ID=1,BANDWIDTH=" << (bWidth * 8);
        result << ",RESOLUTION=" << M.getWidth(it->first) << "x" << M.getHeight(it->first);
        if (M.getFpks(it->first)){
          result << ",FRAME-RATE=" << (float)M.getFpks(it->first) / 1000;
        }
        if (hasSubs){result << ",SUBTITLES=\"sub1\"";}
        result << ",CODECS=\"";
        result << Util::codecString(M.getCodec(it->first), M.getInit(it->first));
        if (audioId != INVALID_TRACK_ID){
          result << "," << Util::codecString(M.getCodec(audioId), M.getInit(audioId));
        }
        result << "\"\r\n" << it->first;
        if (audioId != INVALID_TRACK_ID){result << "_" << audioId;}
        result << "/index.m3u8" << tknStr << "\r\n";
      }else if (M.getCodec(it->first) == "subtitle"){

        if (M.getLang(it->first).empty()){meta.setLang(it->first, "und");}

        result << "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"sub1\",LANGUAGE=\"" << M.getLang(it->first)
               << "\",NAME=\"" << Encodings::ISO639::decode(M.getLang(it->first))
               << "\",AUTOSELECT=NO,DEFAULT=NO,FORCED=NO,URI=\"" << it->first << "/index.m3u8" << tknStr << "\""
               << "\r\n";
      }
    }

    if (!vidTracks){
      if (audioId != INVALID_TRACK_ID){
        // Audio only playlist
        result << "#EXT-X-STREAM-INF:PROGRAM-ID=1,BANDWIDTH=" << (M.getBps(audioId) * 8);
        result << ",CODECS=\"" << Util::codecString(M.getCodec(audioId), M.getInit(audioId)) << "\"";
        result << "\r\n";
        result << audioId << "/index.m3u8" << tknStr << "\r\n";
      }else{
        // No compatible tracks at all
        return "";
      }
    }
    return result.str();
  }

  std::string OutHLS::liveIndex(size_t tid, const std::string &tknStr, const std::string &urlPrefix){
    //Timing track is current track, unless non-video, then time by video track
    size_t timingTid = tid;
    if (M.getType(timingTid) != "video") { timingTid = outputSelectionTimingTrack(M, targetParams, capa, UA); }
    if (timingTid == INVALID_TRACK_ID){timingTid = tid;}

    uint64_t systemBoot = 0;
    if (M.getLive()){
      systemBoot = Util::getGlobalConfig("systemBoot").asInt();
      if (!systemBoot){systemBoot = Util::unixMS() - Util::bootMS();}
    }

    std::stringstream result;
    // parse single track
    uint32_t targetDuration = (M.biggestFragment(timingTid) / 1000) + 1;
    result << "#EXTM3U\r\n#EXT-X-VERSION:";

    result << (M.getEncryption(tid) == "" ? "3" : "5");

    result << "\r\n#EXT-X-TARGETDURATION:" << targetDuration << "\r\n";

    if (M.getEncryption(tid) != ""){
      result << "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"";
      result << "urlHere";
      result << "\",KEYFORMAT=\"com.apple.streamingkeydelivery" << std::endl;
    }

    std::deque<std::string> lines;
    std::deque<uint16_t> durations;
    uint32_t totalDuration = 0;
    DTSC::Keys keys(M.keys(timingTid));
    DTSC::Fragments fragments(M.fragments(timingTid));
    uint32_t firstFragment = fragments.getFirstValid();
    uint32_t endFragment = fragments.getEndValid();
    // A live stream is listed up to its newest packet. A VOD stream ends past its last packet,
    // so that its final segment holds it.
    const uint64_t mediaEnd = M.getLive() ? M.getLastms(timingTid) : M.getMediaEnd(timingTid);
    for (int i = firstFragment; i < endFragment; i++){
      uint64_t duration = fragments.getDuration(i);
      size_t keyNumber = fragments.getFirstKey(i);
      uint64_t startTime = keys.getTime(keyNumber);
      if (!duration) { duration = mediaEnd - startTime; }
      if (startTime + duration < M.getFirstms(timingTid)){continue;}
      if (startTime >= mediaEnd) { continue; }
      if (startTime + duration > mediaEnd) { duration = mediaEnd - startTime; }
      double floatDur = (double)duration / 1000;
      char lineBuf[512];
      std::string dateTimeLine;
      if (M.getLive()){
        uint64_t unixMs = M.packetTimeToUnixMs(startTime, systemBoot);
        if (unixMs){dateTimeLine = "#EXT-X-PROGRAM-DATE-TIME:" + Util::getUTCStringMillis(unixMs) + "\r\n";}
      }

      if (M.getCodec(tid) == "subtitle"){
        snprintf(lineBuf, sizeof(lineBuf), "%s#EXTINF:%f,\r\n../../../%s.webvtt?meta=%zu&from=%" PRIu64
                                              "&to=%" PRIu64 "\r\n",
                 dateTimeLine.c_str(), (double)duration / 1000, streamName.c_str(), tid, startTime,
                 startTime + duration);
      }else{
        snprintf(lineBuf, sizeof(lineBuf), "%s#EXTINF:%f,\r\n%s%" PRIu64 "_%" PRIu64 ".ts%s\r\n",
                 dateTimeLine.c_str(), floatDur, urlPrefix.c_str(), startTime, startTime + duration,
                 tknStr.c_str());
      }
      totalDuration += duration;
      durations.push_back(duration);
      lines.push_back(lineBuf);
    }
    size_t skippedLines = 0;
    if (M.getLive() && lines.size() > 1){
      // only print the last segment when non-live
      lines.pop_back();
      totalDuration -= durations.back();
      durations.pop_back();
      // skip the first two segments when live, unless that brings us under 4 target durations
      while (durations.size() && (totalDuration - durations.front()) > (targetDuration * 4000) && skippedLines < 2){
        lines.pop_front();
        totalDuration -= durations.front();
        durations.pop_front();
        ++skippedLines;
      }
      /*LTS-START*/
      // remove lines to reduce size towards listlimit setting - but keep at least 4X target
      // duration available
      uint64_t listlimit = config->getInteger("listlimit");
      if (listlimit){
        while (lines.size() > listlimit && (totalDuration - durations.front()) > (targetDuration * 4000)){
          lines.pop_front();
          totalDuration -= durations.front();
          durations.pop_front();
          ++skippedLines;
        }
      }
      /*LTS-END*/
    }

    result << "#EXT-X-MEDIA-SEQUENCE:" << firstFragment + skippedLines << "\r\n";

    for (std::deque<std::string>::iterator it = lines.begin(); it != lines.end(); it++){
      result << *it;
    }
    if (!M.getLive() || !totalDuration){result << "#EXT-X-ENDLIST\r\n";}
    HIGH_MSG("Sending this index: %s", result.str().c_str());
    return result.str();
  }

  OutHLS::OutHLS(Socket::Connection & conn, Util::Config & _cfg, JSON::Value & _capa) : TSOutput(conn, _cfg, _capa) {
    uaDelay = 0;
    realTime = 0;
    until = 0xFFFFFFFFFFFFFFFFull;
    batchTS = true;
    // If this connection is a socket and not already connected to stdio, connect it to stdio.
    if (myConn.getPureSocket() != -1 && myConn.getSocket() != STDIN_FILENO && myConn.getSocket() != STDOUT_FILENO){
      std::string host = getConnectedHost();
      dup2(myConn.getSocket(), STDIN_FILENO);
      dup2(myConn.getSocket(), STDOUT_FILENO);
      myConn.open(STDOUT_FILENO, STDIN_FILENO);
      myConn.setHost(host);
    }
  }

  void OutHLS::preHTTP() {
    if (H.method != "PUT" && H.method != "POST") {
      HTTPOutput::preHTTP();
      return;
    }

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
        } else {
          streamName = newStream;
        }
      }

      if (!allowPush(H.GetVar("password"))) {
        onFail("Pushing not allowed");
        return;
      }
    }

    if (H.headerOnly) { bodyData.assign(H.BuildRequest()); }

    H.headerOnly = false;
  }

  OutHLS::~OutHLS(){}

  void OutHLS::init(Util::Config *cfg, JSON::Value & capa) {
    HTTPOutput::init(cfg, capa);
    capa["name"] = "HLS";
    capa["friendly"] = "Apple segmented over HTTP (HLS)";
    capa["desc"] =
        "Segmented streaming in Apple (TS-based) format over HTTP ( = HTTP Live Streaming)";
    capa["url_rel"] = "/hls/$/index.m3u8";
    capa["url_prefix"] = "/hls/$/";
    capa["codecs"][0u][0u].append("+HEVC");
    capa["codecs"][0u][1u].append("+H264");
    capa["codecs"][0u][2u].append("+MPEG2");
    capa["codecs"][0u][3u].append("+AAC");
    capa["codecs"][0u][4u].append("+MP3");
    capa["codecs"][0u][5u].append("+AC3");
    capa["codecs"][0u][5u].append("+EAC-3");
    capa["codecs"][0u][6u].append("+MP2");
    capa["codecs"][0u][7u].append("+subtitle");
    { // playback method
      JSON::Value & M = capa["methods"].append();
      M["hrn"] = "HLS (TS)";
      M["handler"] = "http";
      M["type"] = "html5/application/vnd.apple.mpegurl";
      M["ttff"] = "segs";
      M["ttff_segs"] = 3;
      M["latency"] = "frag*1.5";
      M["bw"].fromString("[4, 184, 16, true]");
      M["control"] = 10;
      M["stability"] = 8;
      M["cpu_server"] = 2;
      M["permissibility"] = 10;
      M["abr"] = true;
    }
    // MP3 only works on Edge/Apple
    capa["exceptions"]["codec:MP3"].fromString(R"-([
      ["blacklist",["Mozilla/"]],
      ["whitelist",["iPad","iPhone","iPod","MacIntel","Edge"]]
    ])-");
    capa["exceptions"]["codec:HEVC"].fromString("[[\"blacklist\"]]");

    cfg->addOption("listlimit", R"-({
      "arg":"integer","default":0,
      "short":"y","long":"list-limit",
      "help":"Maximum number of segments in live playlists (0 = infinite)."
    })-");
    capa["optional"]["listlimit"]["name"] = "Live playlist limit";
    capa["optional"]["listlimit"]["help"] =
        "Maximum number of parts in live playlists. (0 = infinite)";
    capa["optional"]["listlimit"]["default"] = 0;
    capa["optional"]["listlimit"]["type"] = "uint";
    capa["optional"]["listlimit"]["option"] = "--list-limit";
    capa["optional"]["listlimit"]["display"] = "advanced";

    cfg->addOption("chunkedsegments", R"-({
      "short":"C","long":"chunked-segments",
      "help":"Use Transfer-Encoding: chunked for completed HLS segments instead of buffering whole segments with Content-Length."
    })-");
    capa["optional"]["chunkedsegments"]["name"] = "Chunked segments";
    capa["optional"]["chunkedsegments"]["help"] =
        "Uses Transfer-Encoding: chunked for completed HLS media segments. By default, completed "
        "segments are buffered and sent with a Content-Length for maximum compatibility.";
    capa["optional"]["chunkedsegments"]["option"] = "--chunked-segments";
    capa["optional"]["chunkedsegments"]["short"] = "C";
    capa["optional"]["chunkedsegments"]["default"] = false;
    capa["optional"]["chunkedsegments"]["display"] = "advanced";

    cfg->addOption("chunkpath", R"-({
      "arg":"string","default":"",
      "short":"e","long":"chunkpath",
      "help":"Alternate URL path to prepend to chunk paths, for serving through e.g. a CDN"
    })-");
    capa["optional"]["chunkpath"]["name"] = "Prepend path for chunks";
    capa["optional"]["chunkpath"]["help"] =
        "Chunks will be served from this path.";
    capa["optional"]["chunkpath"]["default"] = "";
    capa["optional"]["chunkpath"]["type"] = "str";
    capa["optional"]["chunkpath"]["option"] = "--chunkpath";
    capa["optional"]["chunkpath"]["short"] = "e";
    capa["optional"]["chunkpath"]["default"] = "";
    capa["optional"]["chunkpath"]["display"] = "advanced";
  }

  void OutHLS::respondHTTP(const HTTP::Parser & req, bool headersOnly) {
    if (pushing) {
      if (rawIdx == INVALID_TRACK_ID) {
        DTSC::TrackMetadata trkDta;
        trkDta.type = "meta";
        trkDta.codec = "rawhls";
        rawIdx = meta.addOrResumeTrack(trkDta);
        meta.setID(rawIdx, 1);
        userSelect[rawIdx].reload(streamName, rawIdx, COMM_STATUS_ACTSOURCEDNT);
      }

      uint64_t packetTime = Util::bootMS();
      bufferLivePacket(packetTime, 0, rawIdx, bodyData, bodyData.size(), 0, true);

      bodyData.truncate(0);

      H.Clean();
      H.SetHeader("Content-Type", "text/xml");
      H.SetHeader("Server", APPIDENT);
      H.setCORSHeaders();

      H.SendResponse("204", "No content", myConn);
      responded = true;
      return;
    }

    HTTPOutput::respondHTTP(req, headersOnly);
    initialize();
    // A denied PLAY_REWRITE already answered and closed the connection.
    if (!keepGoing()) { return; }

    if (req.url == "/crossdomain.xml") {
      H.SetHeader("Content-Type", "text/xml");
      if (req.method == "OPTIONS") {
        H.StartResponse("204", "No content", req, myConn);
        responded = true;
        return;
      }
      H.SetBody(R"-(<?xml version="1.0"?>
      <!DOCTYPE cross-domain-policy SYSTEM "http://www.adobe.com/xml/dtds/cross-domain-policy.dtd">
      <cross-domain-policy>
        <allow-access-from domain="*" />
        <site-control permitted-cross-domain-policies="all"/>
      </cross-domain-policy>)-");
      H.StartResponse("200", "OK", req, myConn);
      if (headersOnly) {
        H.Chunkify(0, 0, myConn);
        responded = true;
        return;
      }
      responded = true;
      return;
    } // crossdomain.xml

    if (req.method == "OPTIONS") {
      bool isTS = (HTTP::URL(req.url).getExt().substr(0, 3) != "m3u");
      H.Clean();
      H.setCORSHeaders();
      if (isTS){
        H.SetHeader("Content-Type", "video/mp2t");
      }else{
        H.SetHeader("Content-Type", "application/vnd.apple.mpegurl");
      }
      if (isTS && !(!(Comms::tknMode & 0x04) || config->getOption("chunkpath"))){
        uint64_t dura = 120000;
        if (M && M.getValidTracks().size()){
          size_t mTrk = outputSelectionTimingTrack(M, targetParams, capa, UA);
          if (mTrk != INVALID_TRACK_ID){dura = M.getDuration(mTrk);}
        }
        H.SetHeader("Cache-Control",
                    "public, max-age=" +
                        JSON::Value(dura / 1000).asString() +
                        ", immutable");
        H.SetHeader("Pragma", "");
        H.SetHeader("Expires", "");
      }else{
        H.SetHeader("Cache-Control", "no-store");
      }
      H.SetBody("");
      H.SendResponse("204", "No content", myConn);
      responded = true;
      return;
    }

    if (req.url.find("hls") == std::string::npos) {
      onFail("HLS handler active, but this is not a HLS URL. Eh... What...?");
      return;
    }

    bool VLCworkaround = false;
    if (UA.substr(0, 3) == "VLC") {
      std::string vlcver = UA.substr(4);
      if (vlcver[0] == '0' || vlcver[0] == '1' || (vlcver[0] == '2' && vlcver[2] < '2')){
        INFO_MSG("Enabling VLC version < 2.2.0 bug workaround.");
        VLCworkaround = true;
      }
    }

    initialize();
    if (!keepGoing()){return;}

    if (HTTP::URL(req.url).getExt().substr(0, 3) != "m3u") {
      std::string tmpStr = req.getUrl();
      if (tmpStr.find('/', 5) == std::string::npos){
        tmpStr = "";
      }else{
        tmpStr.erase(0, tmpStr.find('/', 5));
      }
      uint64_t from;
      if (sscanf(tmpStr.c_str(), "/%zu_%zu/%" PRIu64 "_%" PRIu64 ".ts", &vidTrack, &audTrack, &from, &until) != 4){
        if (sscanf(tmpStr.c_str(), "/%zu/%" PRIu64 "_%" PRIu64 ".ts", &vidTrack, &from, &until) != 3) {
          MEDIUM_MSG("Could not parse URL: %s", HTTP::logTarget(H.getUrl()).c_str());
          H.SetBody("The HLS URL wasn't understood - what did you want, exactly?\n");
          myConn.SendNow(H.BuildResponse("404", "URL mismatch"));
          return;
        }
        userSelect.clear();
        userSelect[vidTrack].reload(streamName, vidTrack);
        if (M.getType(vidTrack) == "video"){targetParams["video"] = JSON::Value(vidTrack).asString();}
        if (M.getType(vidTrack) == "audio"){targetParams["audio"] = JSON::Value(vidTrack).asString();}
      }else{
        userSelect.clear();
        userSelect[vidTrack].reload(streamName, vidTrack);
        userSelect[audTrack].reload(streamName, audTrack);
        targetParams["video"] = JSON::Value(vidTrack).asString();
        targetParams["audio"] = JSON::Value(audTrack).asString();
      }
      targetParams["meta"] = "none";
      targetParams["subtitle"] = "none";

      std::set<size_t> vTrks = M.getValidTracks(true);
      if (!vTrks.count(vidTrack)) {
        H.SetBody("Track not valid.\n");
        myConn.SendNow(H.BuildResponse("404", "Track not valid"));
        WARN_MSG("Requested invalid track ID %zu", vidTrack);
        return;
      }
      if (M.getLive() && from < M.getFirstms(vidTrack)) {
        H.SetBody("The requested fragment is no longer kept in memory on the server and cannot be "
                  "served.\n");
        myConn.SendNow(H.BuildResponse("404", "Fragment out of range"));
        WARN_MSG("Fragment @ %" PRIu64 " too old", from);
        return;
      }

      // A segment ends where the next one starts, at a key of its track. A VOD stream's final
      // segment ends past the last key: it holds the rest of every selected track to the end of
      // the stream, also packets of other tracks that come after the last one of this track.
      if (!M.getLive()) {
        DTSC::Keys keys(M.keys(vidTrack));
        if (keys.getValidCount() && until > keys.getTime(keys.getEndValid() - 1)) { until = UINT64_MAX; }
      }

      H.SetHeader("Content-Type", "video/mp2t");
      if (!(Comms::tknMode & 0x04) || config->getOption("chunkpath")){
        H.SetHeader("Cache-Control",
                    "public, max-age=" +
                        JSON::Value(M.getDuration(getMainSelectedTrack()) / 1000).asString() +
                        ", immutable");
        H.SetHeader("Pragma", "");
        H.SetHeader("Expires", "");
      }else{
        H.SetHeader("Cache-Control", "no-store");
      }
      if (headersOnly) {
        H.SendResponse("200", "OK", myConn);
        responded = true;
        return;
      }

      // The media of a file stream is loaded before the answer, so a segment whose page cannot be
      // loaded gets a 503 that players retry, not a 200 that ends without its media.
      const bool loadFirst = !M.getLive();
      if (loadFirst && !seek(from)) {
        WARN_MSG("Could not load the media of segment %" PRIu64 "-%" PRIu64 " of track %zu", from, until, vidTrack);
        H.Clean();
        H.SetHeader("Server", APPIDENT);
        H.setCORSHeaders();
        H.SetHeader("Retry-After", "1");
        H.SetHeader("Cache-Control", "no-store");
        H.SetBody("The media of this segment could not be loaded.\n");
        H.SendResponse("503", "Segment unavailable", myConn);
        responded = true;
        return;
      }

      H.StartResponse(req, myConn, VLCworkaround || !config->getBool("chunkedsegments"));
      responded = true;
      // we assume whole fragments - but timestamps may be altered at will
      uint32_t fragIndice = M.getFragmentIndexForTime(vidTrack, from);
      contPAT = fragIndice; // PAT continuity counter
      contPMT = fragIndice; // PMT continuity counter
      contSDT = fragIndice; // SDT continuity counter
      packCounter = 0;
      parseData = true;
      wantRequest = false;
      if (!loadFirst) { seek(from); }
      ts_from = from;
    } else {
      initialize();
      if (!keepGoing()) { return; }
      initialSeek(true);
      std::string request = req.url.substr(req.url.find("/", 5) + 1);
      H.SetHeader("Content-Type", "application/vnd.apple.mpegurl");
      if (!M.getValidTracks().size()){
        sendErrorResponse("404", "Not online or found");
        return;
      }
      if (headersOnly) {
        H.SendResponse("200", "OK", myConn);
        return;
      }
      std::string manifest;
      if (request.find("/") == std::string::npos){
        // A client that this output cannot give a video track (HEVC and AV1, which HLS carries in
        // fMP4 only) gets the playlist of the CMAF output, which carries it, instead of one without it.
        const std::set<size_t> uncarried = uncarriedVideo();
        if (uncarried.size() && cmafCarries(uncarried)) {
          const std::string name = req.url.substr(5, req.url.find('/', 5) - 5);
          H.SetHeader("Location", "../../cmaf/" + Encodings::URL::encode(name) + "/index.m3u8" + req.allVars());
          H.SetHeader("Cache-Control", "no-store");
          H.SendResponse("307", "Temporary Redirect", myConn);
          return;
        }
        manifest = liveIndex();
        if (manifest == ""){
          onFail("No HLS compatible tracks found");
          return;
        }
      }else{
        size_t idx = atoi(request.substr(0, request.find("/")).c_str());
        if (!M.getValidTracks().count(idx)){
          sendErrorResponse("404", "No corresponding track found");
          return;
        }
        if (config->getString("chunkpath").size()){
          manifest = liveIndex(idx, "", HTTP::URL(config->getString("chunkpath")).link(reqUrl).link("./").getUrl());
        }else{
          std::string tknStr;
          if (tkn.size() && Comms::tknMode & 0x04){tknStr = "?tkn=" + tkn;}
          manifest = liveIndex(idx, tknStr);
        }
      }
      H.SetBody(manifest);
      H.SendResponse("200", "OK", myConn);
    }
  }

  /// Ends the segment being sent and waits for the next request.
  void OutHLS::endSegment() {
    stop();
    wantRequest = true;
    parseData = false;

    // Ensure alignment of contCounters, to prevent discontinuities.
    for (std::map<size_t, uint16_t>::iterator it = contCounters.begin(); it != contCounters.end(); it++) {
      if (it->second % 16 != 0) {
        packData.clear();
        packData.setPID(it->first);
        packData.addStuffing();
        while (it->second % 16 != 0) {
          packData.setContinuityCounter(++it->second);
          sendTS(packData.checkAndGetBuffer());
        }
        packData.clear();
      }
    }

    // Signal end of data
    H.Chunkify("", 0, myConn);
    H.Clean();
  }

  void OutHLS::sendNext() {
    // First check if we need to stop.
    if (thisPacket.getTime() >= until) {
      endSegment();
      return;
    }
    // Invoke the generic TS output sendNext handler
    TSOutput::sendNext();
  }

  /// The final segment of a VOD stream ends with the stream.
  bool OutHLS::onFinish() {
    if (wantRequest) { return TSOutput::onFinish(); }
    endSegment();
    return true;
  }

  void OutHLS::sendTS(const char *tsData, size_t len){H.Chunkify(tsData, len, myConn);}

  void OutHLS::onFail(const std::string &msg, bool critical){
    // reqUrl still names the last request after it was answered; without a request in flight the
    // connection only closes.
    if (!requestAwaitsResponse()) {
      Output::onFail(msg, critical);
      return;
    }
    // Trigger refusals use an HTTP status instead of an error playlist: a
    // handler outage remains retryable while an authoritative denial stays final.
    if (failureIsRetryable() || HTTP::URL(reqUrl).getExt().substr(0, 3) != "m3u" || !strncmp(Util::mRExitReason, ER_TRIGGER, 7)) {
      HTTPOutput::onFail(msg, critical);
      return;
    }
    // Prevent retrying too quickly
    if (msg == "Stream open failed") { Util::sleep(1000); }
    H.Clean(); // make sure no parts of old requests are left in any buffers
    H.SetHeader("Server", APPIDENT);
    H.setCORSHeaders();
    H.SetHeader("Content-Type", "application/vnd.apple.mpegurl");
    H.SetHeader("Cache-Control", "no-cache");
    H.SetBody("#EXTM3U\r\n#EXT-X-ERROR: " + msg + "\r\n#EXT-X-ENDLIST\r\n");
    H.SendResponse("200", "OK", myConn);
    Output::onFail(msg, critical);
  }
}// namespace Mist
