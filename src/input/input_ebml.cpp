#include "input_ebml.h"

#include "ebml_seek_policy.h"

#include <mist/bitfields.h>
#include <mist/defines.h>
#include <mist/ebml_socketglue.h>
#include <mist/procs.h>

namespace Mist{

  /// Version of the index this input writes; an older stored index is regenerated.
  static const int64_t EBML_INDEX_VERSION = 10;

  InputEBML::InputEBML(Util::Config *cfg) : Input(cfg) {
    liveOffsetSet = false;
    capa["name"] = "EBML";
    capa["index"]["field"] = "version";
    capa["index"]["version"] = EBML_INDEX_VERSION;
    capa["desc"] = "Allows loading MKV, MKA, MK3D, MKS and WebM files for Video on Demand, or "
                   "accepts live streams in those formats over standard input.";
    capa["source_match"].append("/*.mkv");
    capa["source_match"].append("/*.mka");
    capa["source_match"].append("/*.mk3d");
    capa["source_match"].append("/*.mks");
    capa["source_match"].append("/*.webm");
    capa["source_match"].append("http://*.mkv");
    capa["source_match"].append("http://*.mka");
    capa["source_match"].append("http://*.mk3d");
    capa["source_match"].append("http://*.mks");
    capa["source_match"].append("http://*.webm");
    capa["source_match"].append("https://*.mkv");
    capa["source_match"].append("https://*.mka");
    capa["source_match"].append("https://*.mk3d");
    capa["source_match"].append("https://*.mks");
    capa["source_match"].append("https://*.webm");
    capa["source_match"].append("s3+http://*.mkv");
    capa["source_match"].append("s3+http://*.mka");
    capa["source_match"].append("s3+http://*.mk3d");
    capa["source_match"].append("s3+http://*.mks");
    capa["source_match"].append("s3+http://*.webm");
    capa["source_match"].append("s3+https://*.mkv");
    capa["source_match"].append("s3+https://*.mka");
    capa["source_match"].append("s3+https://*.mk3d");
    capa["source_match"].append("s3+https://*.mks");
    capa["source_match"].append("s3+https://*.webm");
    capa["source_prefill"].append("/");
    capa["source_prefill"].append("http://");
    capa["source_prefill"].append("https://");
    capa["source_prefill"].append("s3+http://");
    capa["source_prefill"].append("s3+https://");
    capa["source_prefill"].append("mkv-exec:");
#if defined(__CYGWIN__)
    capa["source_syntax"].append("/cygdrive/[DRIVE/path/to/][file_name]");
#else
    capa["source_syntax"].append("/[path/to/][file_name]");
#endif
    capa["source_syntax"].append("http://[address]");
    capa["source_syntax"].append("https://[address]");
    capa["source_syntax"].append("s3+http://[address]");
    capa["source_syntax"].append("s3+https://[address]");
    capa["source_syntax"].append("mkv-exec:[COMMAND]");
    capa["source_help"]["default"] = "Location where MistServer can find the input file.";
    capa["source_help"]["mkv-exec:[COMMAND]"] = "MistServer will execute the command as if it's ran in the terminal and will expect to receive matroska data from the command.";
    capa["source_match"].append("mkv-exec:*");
    capa["always_match"].append("mkv-exec:*");
    capa["source_file"] = "$source";
    capa["priority"] = 9;
    capa["codecs"]["video"].append("H264");
    capa["codecs"]["video"].append("MPEG4");
    capa["codecs"]["video"].append("HEVC");
    capa["codecs"]["video"].append("VP8");
    capa["codecs"]["video"].append("VP9");
    capa["codecs"]["video"].append("AV1");
    capa["codecs"]["video"].append("theora");
    capa["codecs"]["video"].append("MPEG2");
    capa["codecs"]["video"].append("JPEG");
    capa["codecs"]["video"].append("YUYV");
    capa["codecs"]["video"].append("UYVY");
    capa["codecs"]["video"].append("NV12");
    capa["codecs"]["video"].append("I420");
    capa["codecs"]["video"].append("I422");
    capa["codecs"]["video"].append("I444");
    capa["codecs"]["audio"].append("opus");
    capa["codecs"]["audio"].append("EAC-3");
    capa["codecs"]["audio"].append("vorbis");
    capa["codecs"]["audio"].append("AAC");
    capa["codecs"]["audio"].append("PCM");
    capa["codecs"]["audio"].append("ALAW");
    capa["codecs"]["audio"].append("ULAW");
    capa["codecs"]["audio"].append("MP2");
    capa["codecs"]["audio"].append("MP3");
    capa["codecs"]["audio"].append("AC3");
    capa["codecs"]["audio"].append("FLOAT");
    capa["codecs"]["audio"].append("DTS");
    capa["codecs"]["audio"].append("FLAC");
    capa["codecs"]["metadata"].append("JSON");
    capa["codecs"]["subtitle"].append("subtitle");
    lastClusterBPos = 0;
    totalBytes = 0;
    readBufferOffset = 0;
    readPos = 0;
    readingMinimal = true;
    firstRead = true;
  }

  bool InputEBML::checkArguments(){
    if (!config->getString("streamname").size()){
      if (config->getString("output") == "-"){
        Util::logExitReason(ER_FORMAT_SPECIFIC, "Output to stdout not yet supported");
        return false;
      }
    }else{
      if (config->getString("output") != "-"){
        Util::logExitReason(ER_FORMAT_SPECIFIC, "File output in player mode not supported");
        return false;
      }
      // The angel process takes the lock of the sole input of the stream when needsLock() says so,
      // before preRun() opened the source. A URL that cannot be seeked in (a live HTTP pull) is
      // read into a buffer this input starts, which that lock would keep from starting, so whether
      // it can be seeked in is known before then. The probe is closed so that the angel process
      // keeps no connection to the source.
      const std::string input = config->getString("input");
      if (input != "-" && input.substr(0, 9) != "mkv-exec:" && input.find("://") != std::string::npos) {
        HTTP::URIReader probe;
        if (!probe.open(input)) {
          Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed", HTTP::logTarget(input).c_str());
          return false;
        }
        standAlone = probe.isSeekable();
        probe.close();
      }
    }
    return true;
  }

  bool InputEBML::needsLock(){
    // Streamed input requires no lock, non-streamed does
    if (!standAlone){return false;}
    if (config->getString("input") == "-" || config->getString("input").substr(0, 9) == "mkv-exec:"){return false;}
    return Input::needsLock();
  }

  bool InputEBML::preRun(){
    if (config->getString("input").substr(0, 9) == "mkv-exec:"){
      standAlone = false;
      sourceWaits = true;
      std::deque<std::string> args;
      Util::shellSplit(config->getString("input").substr(9), args);
      if (!Util::Procs::prepareConfigured(args)) {
        Util::logExitReason(ER_EXEC_FAILURE, "this command is not allowed as a source");
        return false;
      }

      int fin = -1, fout = -1;
      pid_t inProc = Util::Procs::StartPiped(args, &fin, &fout, 0);
      if (fout == -1){
        Util::logExitReason(ER_EXEC_FAILURE, "Unable to start mkv-exec process `%s`",
                            HTTP::logTarget(config->getString("input")).c_str());
        return false;
      }
      // Standard input is then the only read end of the pipe, so closing the source ends the writer.
      if (fout != 0) {
        dup2(fout, 0);
        close(fout);
      }
      inFile.open(0);
      inFile.binaryMode();
      INFO_MSG("Reading from process %d: %s", inProc, HTTP::logTarget(config->getString("input")).c_str());
      return true;
    }
    if (config->getString("input") == "-"){
      standAlone = false;
      sourceWaits = true;
      inFile.open(0);
    }else{
      // open File
      inFile.open(config->getString("input"));
      if (!inFile){
        Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed",
                            HTTP::logTarget(config->getString("input")).c_str());
        return false;
      }
      standAlone = inFile.isSeekable();
      // A live source read this way comes over a TCP connection (HTTP) or from a pipe.
      sourceWaits = !standAlone;
      sourceHoldLimited = sourceWaits && !HTTP::localURIResolver().link(config->getString("input")).isLocalPath();
    }
    inFile.binaryMode();
    return true;
  }

  void InputEBML::dataCallback(const char *ptr, size_t size){
    readBuffer.append(ptr, size);
    totalBytes += size;
    noteBootActivity();
  }
  size_t InputEBML::getDataCallbackPos() const{return readPos + readBuffer.size();}

  bool InputEBML::readElement(){
    uint64_t needed = EBML::Element::needBytes(readBuffer + readBufferOffset, readBuffer.size() - readBufferOffset, readingMinimal);
    if (!firstRead && readBuffer.size() >= needed + readBufferOffset){
      readBufferOffset += needed;
      needed = EBML::Element::needBytes(readBuffer + readBufferOffset, readBuffer.size() - readBufferOffset, readingMinimal);
      readingMinimal = true;
      if (readBuffer.size() >= needed + readBufferOffset){
        // Make sure TrackEntry types are read whole
        if (readingMinimal &&
            (EBML::Element(readBuffer + readBufferOffset).getID() == EBML::EID_TRACKENTRY ||
             EBML::Element(readBuffer + readBufferOffset).getID() == EBML::EID_BLOCKGROUP)) {
          readingMinimal = false;
          needed = EBML::Element::needBytes(readBuffer + readBufferOffset, readBuffer.size() - readBufferOffset, readingMinimal);
        }
      }
    }

    while (readBuffer.size() < needed + readBufferOffset && config->is_active){
      // The read buffer holds at most 4 GiB; a larger element cannot be read whole.
      if (needed + readBufferOffset > 0xFFFFFFFFull) {
        WARN_MSG("EBML element of %" PRIu64 " bytes at byte %" PRIu64 " does not fit the read buffer; stopping", needed,
                 readPos + readBufferOffset);
        return false;
      }
      if (!readBuffer.allocate(needed + readBufferOffset)){return false;}
      if (!inFile){return false;}
      int64_t toRead = needed - readBuffer.size() + readBufferOffset;

      if (standAlone){
        //If we have more than 10MiB buffered and are more than 10MiB into the buffer, shift the first 4MiB off the buffer.
        //This prevents infinite growth of the read buffer for large files, but allows for some re-use of data.
        if (readBuffer.size() >= 10*1024*1024 && readBufferOffset > 10*1024*1024){
          readBuffer.shift(4*1024*1024);
          readBufferOffset -= 4*1024*1024;
          readPos += 4*1024*1024;
        }
      }else{
        //For non-standalone mode, we know we're always live streaming, and can always cut off what we've shifted
        if (readBufferOffset){
          readBuffer.shift(readBufferOffset);
          readPos += readBufferOffset;
          readBufferOffset = 0;
        }
      }

      size_t preSize = readBuffer.size();
      inFile.readSome(toRead, *this);
      if (readBuffer.size() == preSize){
        Util::sleep(5);
        continue;
      }

      needed = EBML::Element::needBytes(readBuffer + readBufferOffset, readBuffer.size() - readBufferOffset, readingMinimal);
      if (readBuffer.size() >= needed + readBufferOffset){
        // Make sure TrackEntry types are read whole
        if (readingMinimal &&
            (EBML::Element(readBuffer + readBufferOffset).getID() == EBML::EID_TRACKENTRY ||
             EBML::Element(readBuffer + readBufferOffset).getID() == EBML::EID_BLOCKGROUP)) {
          readingMinimal = false;
          needed = EBML::Element::needBytes(readBuffer + readBufferOffset, readBuffer.size() - readBufferOffset, readingMinimal);
        }
      }
    }
    EBML::Element E(readBuffer + readBufferOffset);
    if (E.getID() == EBML::EID_CLUSTER){
      if (!inFile.isSeekable()){
        lastClusterBPos = 0;
      }else{
        int64_t bp = readPos + readBufferOffset;
        if (bp == -1 && errno == ESPIPE){
          lastClusterBPos = 0;
        }else{
          lastClusterBPos = bp;
        }
      }
      DONTEVEN_MSG("Found a cluster at position %" PRIu64, lastClusterBPos);
    }
    firstRead = false;
    return true;
  }

  bool InputEBML::readExistingHeader(){
    if (!Input::readExistingHeader()) { return false; }
    if (!M.inputLocalVars.isMember("version") || M.inputLocalVars["version"].asInt() < EBML_INDEX_VERSION) {
      INFO_MSG("Header needs update, regenerating");
      return false;
    }
    if (!needsLock() && indexesWholeFile() && !M.inputLocalVars.isMember("complete")) {
      INFO_MSG("Header does not index the whole file, regenerating");
      return false;
    }
    for (const size_t track : M.getValidTracks()) {
      const JSON::Value & clock = M.inputLocalVars["decode_clocks"][std::to_string(M.getID(track))];
      if (!clock.isMember("depth")) { continue; }
      EBML::trackPredictor & predictor = parser.packBuf[M.getID(track)];
      predictor.maxDelay = clock["depth"].asInt();
      predictor.decodeDelay = clock["delay"].asInt();
      predictor.decodeOrigin = clock["origin"].asInt();
      jsonForEachConst (clock["steps"], step) {
        predictor.decodeDelays[strtoull(step.key().c_str(), 0, 10)] = step->asInt();
      }
      if (predictor.maxDelay && predictor.decodeDelays.empty()) { return false; }
      predictor.initialized = true;
    }
    if (M.inputLocalVars.isMember("decode_lead")) {
      parser.lead = M.inputLocalVars["decode_lead"].asInt();
      parser.leadKnown = true;
    }
    jsonForEachConst (M.inputLocalVars["codec_delays"], delay) {
      parser.codecDelays[strtoull(delay.key().c_str(), 0, 10)] = delay->asInt();
    }
    return true;
  }

  /// Whether the header indexes every frame: always for a file served on demand, and for a
  /// finished local file fed in real time, whose tracks are registered from that index.
  bool InputEBML::indexesWholeFile() {
    if (needsLock()) { return true; }
    const std::string input = config->getString("input");
    return config->getBool("realtime") && standAlone && input.find("://") == std::string::npos;
  }

  bool InputEBML::headerIndexComplete() {
    return M.inputLocalVars.isMember("complete");
  }

  uint64_t InputEBML::unindexedSourceSize() {
    const size_t size = inFile.getSize();
    return headerIndexComplete() || size == std::string::npos ? 0 : size;
  }

  bool InputEBML::readHeader(){
    if (!inFile){
      Util::logExitReason(ER_READ_START_FAILURE, "Reading header for '%s' failed: Could not open input stream",
                          HTTP::logTarget(config->getString("input")).c_str());
      return false;
    }
    if (!meta || (needsLock() && isSingular())){
      meta.reInit(isSingular() ? streamName : "");
    }

    parser.enableData(false);
    const bool wholeFile = indexesWholeFile();
    if (wholeFile) { meta.startIndexKeyframes(); }

    while (readElement()){
      if (!config->is_active){
        WARN_MSG("Aborting header generation due to shutdown: %s", Util::exitReason);
        return false;
      }
      EBML::Element E(readBuffer + readBufferOffset, readingMinimal);
      if (E.getID() == EBML::EID_CLUSTER){
        // Live streams stop parsing the header as soon as the first Cluster is encountered
        if (!wholeFile) { break; }
        //Set progress counter for non-live inputs
        if (streamStatus && streamStatus.len > 1 && inFile.getSize()){
          streamStatus.mapped[1] = (255 * (readPos + readBufferOffset)) / inFile.getSize();
        }
      }

      parser.parseElement(E, lastClusterBPos, meta);
      parser.fillPacketData(meta);
    }
    parser.finish();
    parser.fillPacketData(meta);
    parser.flush();
    parser.enableData(true);

    // Cached keys and subsequently loaded packets must share one decode clock.
    for (const auto & track : parser.packBuf) {
      if (!track.second.initialized) { continue; }
      JSON::Value & clock = meta.inputLocalVars["decode_clocks"][std::to_string(track.first)];
      clock["depth"] = uint64_t(track.second.maxDelay);
      clock["delay"] = track.second.decodeDelay;
      clock["origin"] = track.second.decodeOrigin;
      for (const auto & step : track.second.decodeDelays) { clock["steps"][std::to_string(step.first)] = step.second; }
    }
    // Every track of the cached index and of later reads shares this timeline shift.
    if (parser.leadKnown) { meta.inputLocalVars["decode_lead"] = parser.lead; }
    for (const auto & delay : parser.codecDelays) {
      meta.inputLocalVars["codec_delays"][std::to_string(delay.first)] = delay.second;
    }
    meta.inputLocalVars["version"] = EBML_INDEX_VERSION;
    if (wholeFile) { meta.inputLocalVars["complete"] = 1; }
    return true;
  }

  void InputEBML::postHeader(){
    parser.postHeader(meta);
  }

  void InputEBML::applyLiveOffset() {
    if (!M.getLive()) { return; }
    if (!liveOffsetSet) {
      liveOffset = static_cast<int64_t>(Util::bootMS()) - M.getBootMsOffset() - static_cast<int64_t>(thisTime);
      liveOffsetSet = true;
    }
    thisTime = static_cast<uint64_t>(static_cast<int64_t>(thisTime) + liveOffset);
    thisPacket.setTime(thisTime);
  }

  void InputEBML::getNext(size_t idx){
    bool singleTrack = (idx != INVALID_TRACK_ID);
    size_t wantedID = singleTrack ? M.getID(idx) : 0;

    do {
      // Make sure we empty our buffer first
      while (parser.fillPacket(M, thisIdx, thisTime, thisPacket)) {
        applyLiveOffset();
        if (!singleTrack || M.getID(thisIdx) == wantedID) { return; }
      }

      // Nothing buffered, attempt to read a new block
      if (!readElement()) {
        // If that fails, set the parser to finished so we can read the last few frames
        parser.finish();
        // Attempt to read from the parser again
        while (parser.fillPacket(M, thisIdx, thisTime, thisPacket)) {
          applyLiveOffset();
          if (!singleTrack || M.getID(thisIdx) == wantedID) { return; }
        }
        // Nothing left? Set to empty and return. We reached end of stream.
        thisPacket.null();
        return;
      }
      // Success - feed it into the parser
      EBML::Element E(readBuffer + readBufferOffset);
      parser.parseElement(E, lastClusterBPos, meta);
    } while (config->is_active);

    // Aborted, return empty packet
    thisPacket.null();
  }

  void InputEBML::seek(uint64_t seekTime, size_t idx){
    parser.flush();
    // Seek by the keys of the track being loaded (all tracks for a full read),
    // not the main track: a track whose data starts before the main track's
    // first key (audio ahead of video) must still be read from its own start.
    std::set<size_t> seekTracks;
    if (idx != INVALID_TRACK_ID) {
      seekTracks.insert(idx);
    } else {
      seekTracks = M.getValidTracks();
    }
    if (seekTracks.empty()) { seekTracks.insert(M.mainTrack()); }
    std::vector<EBMLSeekTrack> indexes;
    for (size_t tid : seekTracks) {
      DTSC::Keys keys(M.keys(tid));
      EBMLSeekTrack t;
      for (size_t i = keys.getFirstValid(); i < keys.getEndValid(); i++) {
        t.keyTimes.push_back(keys.getTime(i));
        t.keyBpos.push_back(keys.getBpos(i));
      }
      indexes.push_back(t);
    }
    uint64_t seekPos = ebmlSeekPosition(indexes, seekTime);
    DONTEVEN_MSG("Seeking to %" PRIu64 " for %zu track(s): byte position %" PRIu64, seekTime, seekTracks.size(), seekPos);

    firstRead = true;
    if (readPos > seekPos || seekPos > readPos + readBuffer.size() + 4*1024*1024){
      readBuffer.truncate(0);
      readBufferOffset = 0;
      if (!inFile.seek(seekPos)){
        FAIL_MSG("Seek to %" PRIu64 " failed! Aborting load", seekPos);
      }
      readPos = inFile.getPos();
    }else{
      while (seekPos > readPos + readBuffer.size() && config->is_active){
        size_t preSize = readBuffer.size();
        inFile.readSome(seekPos - (readPos + readBuffer.size()), *this);
        if (readBuffer.size() == preSize){
          // A seek position past the end of the source is never reached.
          if (!inFile) { break; }
          Util::sleep(5);
        }
      }
      if (seekPos > readPos + readBuffer.size()){
        Util::logExitReason(ER_READ_START_FAILURE, "Input file seek abort");
        config->is_active = false;
        readBufferOffset = 0;
        return;
      }
      readBufferOffset = seekPos - readPos;
    }


  }

}// namespace Mist
