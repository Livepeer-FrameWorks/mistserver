#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <inttypes.h>
#include <mist/bitfields.h>
#include <mist/defines.h>
#include <mist/flv_tag.h>
#include <mist/h264.h>
#include <mist/stream.h>
#include <string>

#include "input_mp4.h"

namespace Mist{

  MP4::TrackHeader &InputMP4::headerData(size_t trackID){
    static MP4::TrackHeader none;
    for (std::deque<MP4::TrackHeader>::iterator it = trackHeaders.begin(); it != trackHeaders.end(); it++){
      if (it->trackId == trackID){return *it;}
    }
    return none;
  }

  /// Version of the index this input writes; a stored index of another version is regenerated.
  static const int64_t MP4_INDEX_VERSION = 6;

  InputMP4::InputMP4(Util::Config *cfg) : Input(cfg){
    capa["name"] = "MP4";
    capa["index"]["field"] = "mp4_input_version";
    capa["index"]["version"] = MP4_INDEX_VERSION;
    capa["desc"] = "This input allows streaming of MP4 or MOV files as Video on Demand.";
    capa["source_match"].append("/*.mp4");
    capa["source_match"].append("http://*.mp4");
    capa["source_match"].append("https://*.mp4");
    capa["source_match"].append("s3+http://*.mp4");
    capa["source_match"].append("s3+https://*.mp4");
    capa["source_match"].append("/*.mov");
    capa["source_match"].append("http://*.mov");
    capa["source_match"].append("https://*.mov");
    capa["source_match"].append("s3+http://*.mov");
    capa["source_match"].append("s3+https://*.mov");
    capa["source_prefill"].append("/");
    capa["source_prefill"].append("http://");
    capa["source_prefill"].append("https://");
    capa["source_prefill"].append("s3+http://");
    capa["source_prefill"].append("s3+https://");
#if defined(__CYGWIN__)
    capa["source_syntax"].append("/cygdrive/[DRIVE/path/to/][file_name]");
#else
    capa["source_syntax"].append("/[path/to/][file_name]");
#endif
    capa["source_syntax"].append("http://[address]");
    capa["source_syntax"].append("https://[address]");
    capa["source_syntax"].append("s3+http://[address]");
    capa["source_syntax"].append("s3+https://[address]");
    capa["source_help"] = "Location where MistServer can find the input file.";
    capa["source_file"] = "$source";
    capa["priority"] = 9;
    capa["codecs"]["video"].append("HEVC");
    capa["codecs"]["video"].append("H264");
    capa["codecs"]["video"].append("MPEG4");
    capa["codecs"]["video"].append("H263");
    capa["codecs"]["video"].append("VP6");
    capa["codecs"]["video"].append("VP8");
    capa["codecs"]["video"].append("VP9");
    capa["codecs"]["video"].append("AV1");
    capa["codecs"]["audio"].append("AAC");
    capa["codecs"]["audio"].append("EAC-3");
    capa["codecs"]["audio"].append("AC3");
    capa["codecs"]["audio"].append("MP3");
    capa["codecs"]["audio"].append("opus");
    capa["codecs"]["subtitle"].append("subtitle");
    readPos = 0;
    nextBox = 0;
  }

  bool InputMP4::checkArguments(){
    if (config->getString("input") == "-"){
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Input from stdin not yet supported");
      return false;
    }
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
      streamName = config->getString("streamname");
    }
    return true;
  }

  bool InputMP4::preRun(){
    // open File
    inFile.open(config->getString("input"));
    if (!inFile){
      Util::logExitReason(ER_READ_START_FAILURE, "Could not open URL or contains no data");
      return false;
    }
    if (!inFile.isSeekable()){
      Util::logExitReason(ER_READ_START_FAILURE,
                          "MP4 input only supports seekable data sources, for now, and this source is not seekable: %s",
                          HTTP::logTarget(config->getString("input")).c_str());
      return false;
    }
    return true;
  }

  void InputMP4::dataCallback(const char *ptr, size_t size) {
    readBuffer.append(ptr, size);
    noteBootActivity();
  }
  size_t InputMP4::getDataCallbackPos() const{return readPos + readBuffer.size();}

  bool InputMP4::needHeader(){
    //Attempt to read cache, but force calling of the readHeader function anyway
    bool r = Input::needHeader();
    if (!r && M.inputLocalVars["mp4_input_version"].asInt() != MP4_INDEX_VERSION) {
      meta.clear();
      return true;
    }
    if (!r){r = !readHeader();}
    return r;
  }

  bool InputMP4::readHeader(){
    if (!inFile){
      Util::logExitReason(ER_READ_START_FAILURE, "Reading header for '%s' failed: Could not open input stream",
                          HTTP::logTarget(config->getString("input")).c_str());
      return false;
    }
    bool hasMoov = false;
    readBuffer.truncate(0);
    readPos = 0;
    meta.startIndexKeyframes();

    // first we get the necessary header parts
    size_t tNumber = 0;
    activityCounter = Util::bootSecs();
    while ((readBuffer.size() >= 16 || inFile) && keepRunning()){
      //Read box header if needed
      while (readBuffer.size() < 16 && inFile && keepRunning()){inFile.readSome(16, *this);}
      //Failed? Abort.
      if (readBuffer.size() < 16){
        Util::logExitReason(ER_FORMAT_SPECIFIC, "Could not read box header from input!");
        break;
      }
      //Box type is always on bytes 5-8 from the start of a box
      std::string boxType = std::string(readBuffer+4, 4);
      uint64_t boxSize = MP4::calcBoxSize(readBuffer);
      if (boxType == "moov"){
        moovPos = readPos;
        while (readBuffer.size() < boxSize && inFile && keepRunning()){inFile.readSome(boxSize-readBuffer.size(), *this);}
        if (readBuffer.size() < boxSize){
          Util::logExitReason(ER_FORMAT_SPECIFIC, "Could not read entire MOOV box into memory");
          break;
        }
        MP4::Box moovBox(readBuffer, false);

        // for all box in moov
        std::deque<MP4::TRAK> trak = ((MP4::MOOV*)&moovBox)->getChildren<MP4::TRAK>();
        for (std::deque<MP4::TRAK>::iterator trakIt = trak.begin(); trakIt != trak.end(); trakIt++){
          trackHeaders.push_back(MP4::TrackHeader());
          MP4::Box movieBox = ((MP4::MOOV *)&moovBox)->getChild("mvhd");
          MP4::MVHD & movie = (MP4::MVHD &)movieBox;
          trackHeaders.rbegin()->read(*trakIt, movie.isType("mvhd") ? movie.getOrientation() : Mist::Orientation(),
                                      movie.isType("mvhd") ? movie.getTimeScale() : 0);
        }
        std::deque<MP4::TREX> trex = ((MP4::MOOV*)&moovBox)->getChild<MP4::MVEX>().getChildren<MP4::TREX>();
        for (std::deque<MP4::TREX>::iterator trexIt = trex.begin(); trexIt != trex.end(); trexIt++){
          for (std::deque<MP4::TrackHeader>::iterator it = trackHeaders.begin(); it != trackHeaders.end(); it++){
            if (it->trackId == trexIt->getTrackID()){it->read(*trexIt);}
          }
        }
        hasMoov = true;
      }
      activityCounter = Util::bootSecs();
      //Skip to next box
      if (readBuffer.size() > boxSize){
        readBuffer.shift(boxSize);
        readPos += boxSize;
      }else{
        readBuffer.truncate(0);
        if (!inFile.seek(readPos + boxSize)){
          FAIL_MSG("Seek to %" PRIu64 " failed! Aborting load", readPos+boxSize);
        }
        readPos = inFile.getPos();
      }
      // Stop if we've found a MOOV box - we'll do the rest afterwards
      if (hasMoov){break;}
    }

    if (!hasMoov){
      if (!inFile){
        Util::logExitReason(ER_READ_START_FAILURE, "Reading header for '%s' failed: URIReader for source file was disconnected!",
                            HTTP::logTarget(config->getString("input")).c_str());
      }else{
        Util::logExitReason(ER_FORMAT_SPECIFIC, "Reading header for '%s' failed: No MOOV box found in source file; aborting!",
                            HTTP::logTarget(config->getString("input")).c_str());
      }
      return false;
    }

    // Place every track at its edit-list presentation time with non-negative composition
    // offsets and decode times, keeping multi-track sync: PTS = movie time + globalTimeOffset
    // for every track. A cached header holds these times, so later reads apply the same shifts.
    const int64_t globalTimeOffset = MP4::TrackHeader::normalizeCompositionOffsets(trackHeaders);
    for (std::deque<MP4::TrackHeader>::iterator it = trackHeaders.begin(); it != trackHeaders.end(); it++) {
      if (!it->compatible()) { continue; }
      int64_t minCTS = it->getMinCTSOffsetMs();
      int64_t dtsCtsOffset = it->offsetShift;
      if (dtsCtsOffset || it->timeShift) {
        INFO_MSG("Track %" PRIu32 ": rebasing offsets by +%" PRId64 " ms, DTS by %+" PRId64
                 " ms (min CTS offset was %" PRId64 " ms, edit shift %+" PRId64 " ms, global shift %" PRId64 " ms)",
                 (uint32_t)it->trackId, dtsCtsOffset, it->timeShift, minCTS, it->editShift, globalTimeOffset);
      }
    }

    // If we already read a cached header, we can exit here.
    if (M){
      bps = 0;
      std::set<size_t> tracks = M.getValidTracks();
      for (std::set<size_t>::iterator it = tracks.begin(); it != tracks.end(); it++){bps += M.getBps(*it);}
      return true;
    }

    meta.reInit(isSingular() ? streamName : "");
    tNumber = 0;
    bps = 0;

    bool sawParts = false;
    bool parsedInitial = false;
    for (std::deque<MP4::TrackHeader>::iterator it = trackHeaders.begin(); it != trackHeaders.end(); it++){
      if (!it->compatible()){
        INFO_MSG("Unsupported track: %s", it->trackType.c_str());
        continue;
      }
      tNumber = meta.addTrack();
      HIGH_MSG("Found track %zu of type %s -> %s", tNumber, it->sType.c_str(), it->codec.c_str());
      meta.setID(tNumber, it->trackId);
      meta.setType(tNumber, it->trackType);
      meta.setCodec(tNumber, it->codec);
      meta.setInit(tNumber, it->initData);
      meta.setLang(tNumber, it->lang);
      if (it->trackType == "video"){
        meta.setType(tNumber, "video");
        meta.setWidth(tNumber, it->vidWidth);
        meta.setRotation(tNumber, it->rotation);
        meta.setMirror(tNumber, it->mirror);
        meta.setHeight(tNumber, it->vidHeight);
      }
      if (it->trackType == "audio"){
        meta.setType(tNumber, "audio");
        meta.setChannels(tNumber, it->audChannels);
        meta.setRate(tNumber, it->audRate);
        meta.setSize(tNumber, it->audSize);
        // The edit list starts an audio track after its encoder's priming. Opus says so itself.
        if (it->codec != "opus") { meta.setCodecDelay(tNumber, it->editMediaNs); }
      }
      if (it->size()){sawParts = true;}
    }

    // Might be an fMP4 file! Let's try finding some moof boxes...
    bool sawMoof = false;
    size_t moofPos = 0;
    while ((readBuffer.size() >= 16 || inFile) && keepRunning()){
      //Read box header if needed
      while (readBuffer.size() < 16 && inFile && keepRunning()){inFile.readSome(16, *this);}
      //Failed? Abort - this is not fatal, unlike in the loop above (could just be EOF).
      if (readBuffer.size() < 16){break;}
      //Box type is always on bytes 5-8 from the start of a box
      std::string boxType = std::string(readBuffer+4, 4);
      uint64_t boxSize = MP4::calcBoxSize(readBuffer);
      if (boxType == "moof"){
        sawMoof = true;
        while (readBuffer.size() < boxSize && inFile && keepRunning()){inFile.readSome(boxSize-readBuffer.size(), *this);}
        if (readBuffer.size() < boxSize){
          WARN_MSG("Could not read entire MOOF box into memory at %" PRIu64 " bytes, aborting further parsing!", readPos);
          break;
        }
        if (sawParts && !parsedInitial){
          for (std::deque<MP4::TrackHeader>::iterator it = trackHeaders.begin(); it != trackHeaders.end(); ++it){
            tNumber = M.trackIDToIndex(it->trackId);
            if (tNumber == INVALID_TRACK_ID) { continue; }
            for (uint64_t partNo = 0; partNo < it->size(); ++partNo){
              uint64_t prtBpos = 0, prtTime = 0, prtDuration = 0;
              uint32_t prtBlen = 0;
              int32_t prtTimeOff = 0;
              bool prtKey = false;
              it->getPart(partNo, &prtBpos, &prtBlen, &prtTime, &prtTimeOff, &prtKey, 0, &prtDuration);
              if (it->codec == "subtitle" && !subtitleLength(prtBpos, prtBlen)) { return false; }
              const bool key = it->codec == "subtitle" || (prtKey && it->trackType != "audio");
              meta.update(prtTime, prtTimeOff, tNumber, prtBlen, moovPos, key,
                          DTSC::Packet::genericSize(prtTimeOff, moovPos, key, prtBlen, it->codec == "subtitle" ? prtDuration : 0));
              if (prtKey && it->trackType == "video") { meta.noteIndexKeyframe(tNumber); }
              sawParts = true;
            }
            bps += M.getBps(tNumber);
          }
          parsedInitial = true;
        }
        MP4::Box moofBox(readBuffer, false);
        moofPos = readPos;
        // Indicate that we're reading the next moof box to all track headers
        for (std::deque<MP4::TrackHeader>::iterator t = trackHeaders.begin(); t != trackHeaders.end(); ++t){
          t->nextMoof();
        }
        // Loop over traf boxes inside the moof box, but them in our header parser
        std::deque<MP4::TRAF> trafs = ((MP4::MOOF*)&moofBox)->getChildren<MP4::TRAF>();
        for (std::deque<MP4::TRAF>::iterator t = trafs.begin(); t != trafs.end(); ++t){
          if (!(t->getChild<MP4::TFHD>())){
            WARN_MSG("Could not find thfd box inside traf box!");
            continue;
          }
          uint32_t trackId = t->getChild<MP4::TFHD>().getTrackID();
          headerData(trackId).read(*t);
        }

        // Parse data from moof header into our header
        for (std::deque<MP4::TrackHeader>::iterator it = trackHeaders.begin(); it != trackHeaders.end(); it++){
          if (!it->compatible()){continue;}
          tNumber = M.trackIDToIndex(it->trackId);
          if (tNumber == INVALID_TRACK_ID) { continue; }
          for (uint64_t partNo = 0; partNo < it->size(); ++partNo){
            uint64_t prtBpos = 0, prtTime = 0, prtDuration = 0;
            uint32_t prtBlen = 0;
            int32_t prtTimeOff = 0;
            bool prtKey = false;
            it->getPart(partNo, &prtBpos, &prtBlen, &prtTime, &prtTimeOff, &prtKey, moofPos, &prtDuration);
            // Skip any parts that are outside the file limits
            if (inFile.getSize() != std::string::npos && prtBpos + prtBlen > inFile.getSize()){continue;}
            // Note: we set the byte position to the position of the moof, so we can re-read it later with ease
            if (it->codec == "subtitle" && !subtitleLength(prtBpos, prtBlen)) { return false; }
            const bool key = it->codec == "subtitle" || (prtKey && it->trackType != "audio");
            meta.update(prtTime, prtTimeOff, tNumber, prtBlen, moofPos, key,
                        DTSC::Packet::genericSize(prtTimeOff, moofPos, key, prtBlen, it->codec == "subtitle" ? prtDuration : 0));
            if (prtKey && it->trackType == "video") { meta.noteIndexKeyframe(tNumber); }
            sawParts = true;
          }
        }
        parsedInitial = true;
      }
      activityCounter = Util::bootSecs();
      //Skip to next box
      if (readBuffer.size() > boxSize){
        readBuffer.shift(boxSize);
        readPos += boxSize;
      }else{
        readBuffer.truncate(0);
        if (!inFile.seek(readPos + boxSize)){
          FAIL_MSG("Seek to %" PRIu64 " failed! Aborting load", readPos+boxSize);
        }
        readPos = inFile.getPos();
      }
    }
    if (!sawParts){
      WARN_MSG("Could not find any MOOF boxes with data, either! Considering load failed and aborting.");
      return false;
    }
    // Mark file as fmp4 so we know to treat it as one
    if (sawMoof){meta.inputLocalVars["fmp4"] = true;}
    if (!parsedInitial){
      for (std::deque<MP4::TrackHeader>::iterator it = trackHeaders.begin(); it != trackHeaders.end(); ++it){
        tNumber = M.trackIDToIndex(it->trackId);
        if (tNumber == INVALID_TRACK_ID) { continue; }
        for (uint64_t partNo = 0; partNo < it->size(); ++partNo){
          uint64_t prtBpos = 0, prtTime = 0, prtDuration = 0;
          uint32_t prtBlen = 0;
          int32_t prtTimeOff = 0;
          bool prtKey = false;
          it->getPart(partNo, &prtBpos, &prtBlen, &prtTime, &prtTimeOff, &prtKey, 0, &prtDuration);
          if (it->codec == "subtitle" && !subtitleLength(prtBpos, prtBlen)) { return false; }
          const bool key = it->codec == "subtitle" || (prtKey && it->trackType != "audio");
          meta.update(prtTime, prtTimeOff, tNumber, prtBlen, prtBpos, key,
                      DTSC::Packet::genericSize(prtTimeOff, prtBpos, key, prtBlen, it->codec == "subtitle" ? prtDuration : 0));
          if (prtKey && it->trackType == "video") { meta.noteIndexKeyframe(tNumber); }
          sawParts = true;
        }
        bps += M.getBps(tNumber);
      }
    }

    meta.inputLocalVars["mp4_input_version"] = MP4_INDEX_VERSION;
    return true;
  }

  void InputMP4::getNext(size_t idx) { // get next part from track in stream
    do {
      thisPacket.null();

      if (curPositions.empty()) {
        // fMP4 file? Seek to the right header and read it in
        while (curPositions.empty() && nextBox) {
          uint32_t trackId = M.getID(idx);
          MP4::TrackHeader & thisHeader = headerData(trackId);

          std::string boxType;
          while (boxType != "moof") {
            if (!shiftTo(nextBox, 12)) { return; }
            boxType = std::string(readBuffer + (nextBox - readPos) + 4, 4);
            if (boxType == "moof") { break; }
            if (boxType != "mdat") { INFO_MSG("Skipping box: %s", boxType.c_str()); }
            uint64_t boxSize = MP4::calcBoxSize(readBuffer + (nextBox - readPos));
            nextBox += boxSize;
          }

          uint64_t boxSize = MP4::calcBoxSize(readBuffer + (nextBox - readPos));
          if (!shiftTo(nextBox, boxSize)) { return; }
          uint64_t moofPos = nextBox;

          {
            MP4::Box moofBox(readBuffer + (nextBox - readPos), false);

            thisHeader.nextMoof();
            // Loop over traf boxes inside the moof box, but them in our header parser
            std::deque<MP4::TRAF> trafs = ((MP4::MOOF *)&moofBox)->getChildren<MP4::TRAF>();
            for (std::deque<MP4::TRAF>::iterator t = trafs.begin(); t != trafs.end(); ++t) {
              if (!(t->getChild<MP4::TFHD>())) {
                WARN_MSG("Could not find thfd box inside traf box!");
                continue;
              }
              if (t->getChild<MP4::TFHD>().getTrackID() == trackId) { thisHeader.read(*t); }
            }
          }

          size_t headerDataSize = thisHeader.size();
          MP4::PartTime addPart;
          addPart.trackID = idx;
          for (size_t i = 0; i < headerDataSize; i++) {
            thisHeader.getPart(i, &addPart.bpos, &addPart.size, &addPart.time, &addPart.offset, &addPart.keyframe,
                               moofPos, &addPart.duration);
            addPart.index = i;
            curPositions.insert(addPart);
          }
          nextBox += boxSize;
        }
        if (!curPositions.size()) { return; }
      }

      // pop uit set
      MP4::PartTime curPart = *curPositions.begin();
      curPositions.erase(curPositions.begin());

      const bool subtitle = M.getCodec(curPart.trackID) == "subtitle";
      const uint64_t samplePosition = subtitle ? curPart.bpos - 2 : curPart.bpos;
      if (!shiftTo(samplePosition, curPart.size + (subtitle ? 2 : 0))) { return; }

      if (subtitle) {
        // getPart omits the length prefix; the sample can also contain styling boxes.
        const char *sample = readBuffer + (samplePosition - readPos);
        const uint32_t textSize = Bit::btohs(sample);
        if (textSize > curPart.size) {
          Util::logExitReason(ER_FORMAT_SPECIFIC, "Timed text length exceeds its MP4 sample");
          thisPacket.null();
          return;
        }
        thisPacket.genericFill(curPart.time, 0, curPart.trackID, textSize ? sample + 2 : 0, textSize, curPart.bpos,
                               true, curPart.duration);
      } else {
        bool isKeyframe = (curPart.keyframe && meta.getType(curPart.trackID) == "video");
        thisPacket.genericFill(curPart.time, curPart.offset, curPart.trackID, readBuffer + (curPart.bpos - readPos),
                               curPart.size, 0, isKeyframe);
      }
      thisTime = curPart.time;
      thisIdx = curPart.trackID;

      if (!nextBox) {
        // get the next part for this track
        curPart.index++;
        if (curPart.index < headerData(M.getID(curPart.trackID)).size()) {
          headerData(M.getID(curPart.trackID))
            .getPart(curPart.index, &curPart.bpos, &curPart.size, &curPart.time, &curPart.offset, &curPart.keyframe, 0,
                     &curPart.duration);
          noteSampleRead(M.getID(curPart.trackID), curPart);
          curPositions.insert(curPart);
        }
      }
    } while (idx != INVALID_TRACK_ID && thisIdx != idx);
  }

  void InputMP4::noteSampleRead(size_t trackID, const MP4::PartTime & part) {
    std::pair<SampleRead, SampleRead> & read = samplesRead[trackID];
    if (read.first.valid && read.first.part.index == part.index) {
      read.first.part = part;
      return;
    }
    SampleRead sample;
    sample.part = part;
    sample.valid = true;
    if (!part.index) {
      sample.previousKnown = true;
    } else if (read.first.valid && read.first.part.index + 1 == part.index) {
      sample.previousKnown = true;
      sample.previousTime = read.first.part.time;
    }
    read.second = read.first;
    read.first = sample;
  }

  void InputMP4::seek(uint64_t seekTime, size_t idx){// seek to a point
    curPositions.clear();
    size_t seekIdx = (idx == INVALID_TRACK_ID) ? M.mainTrack() : idx;

    MP4::PartTime addPart;
    uint64_t moofPos = 0;

    // fMP4 file? Seek to the right header and read it in
    if (M.inputLocalVars.isMember("fmp4")){
      DTSC::Keys keys = M.getKeys(seekIdx);
      size_t bPos = keys.getBpos(keys.getIndexForTime(seekTime));
      if (bPos == moovPos){
        for (auto & H : trackHeaders) { H.revertToMoov(); }
        if (!shiftTo(bPos, 12)){return;}
        uint64_t boxSize = MP4::calcBoxSize(readBuffer + (bPos - readPos));
        nextBox = bPos + boxSize;
      }else{
        if (!shiftTo(bPos, 12)){return;}
        std::string boxType = std::string(readBuffer+(bPos - readPos)+4, 4);
        if (boxType != "moof"){
          FAIL_MSG("Read %s box instead of moof box at %zub!", boxType.c_str(), bPos);
          Util::logExitReason(ER_FORMAT_SPECIFIC, "Did not find moof box at expected position");
          return;
        }
        uint64_t boxSize = MP4::calcBoxSize(readBuffer + (bPos - readPos));
        if (!shiftTo(bPos, boxSize)){return;}
        
        MP4::Box moofBox(readBuffer + (bPos-readPos), false);
        moofPos = bPos;

        for (auto & H : trackHeaders) { H.nextMoof(); }
        // Loop over traf boxes inside the moof box, put them in our header parser
        std::deque<MP4::TRAF> trafs = ((MP4::MOOF*)&moofBox)->getChildren<MP4::TRAF>();
        for (std::deque<MP4::TRAF>::iterator t = trafs.begin(); t != trafs.end(); ++t){
          if (!(t->getChild<MP4::TFHD>())){
            WARN_MSG("Could not find thfd box inside traf box!");
            continue;
          }
          uint32_t hereTrackId = t->getChild<MP4::TFHD>().getTrackID();
          for (auto & H : trackHeaders) {
            if (H.trackId == hereTrackId) { H.read(*t); }
          }
        }
        nextBox = bPos + boxSize;
      }
    }

    std::set<size_t> indexes;
    if (idx != INVALID_TRACK_ID) {
      indexes.insert(idx);
    } else {
      indexes = M.getValidTracks();
    }

    for (auto & currIdx : indexes) {
      addPart.trackID = currIdx;
      const size_t trackID = M.getID(currIdx);
      MP4::TrackHeader & thisHeader = headerData(trackID);
      size_t headerDataSize = thisHeader.size();
      // Each page load seeks to the first sample of the page, which usually is a sample read just
      // before (the one that ended the previous page) or lies past the last one read. Sample times
      // never decrease, so the search for it can start at the last sample read whenever that one
      // is not past it; only seeking back reads the sample tables from the first sample again.
      size_t firstSample = 0;
      if (!nextBox && samplesRead.count(trackID)) {
        const std::pair<SampleRead, SampleRead> & read = samplesRead[trackID];
        bool cached = false;
        for (const SampleRead *sample : {&read.first, &read.second}) {
          if (!sample->firstAtOrAfter(seekTime) || !partInFile(sample->part)) { continue; }
          addPart = sample->part;
          addPart.trackID = currIdx;
          curPositions.insert(addPart);
          cached = true;
          break;
        }
        if (cached) { continue; }
        if (read.first.valid && read.first.part.index < headerDataSize &&
            (read.first.part.time < seekTime || read.first.firstAtOrAfter(seekTime))) {
          firstSample = read.first.part.index;
        }
      }
      for (size_t i = firstSample; i < headerDataSize; i++) {
        thisHeader.getPart(i, &addPart.bpos, &addPart.size, &addPart.time, &addPart.offset, &addPart.keyframe, moofPos,
                           &addPart.duration);
        addPart.index = i;
        if (!nextBox) { noteSampleRead(trackID, addPart); }

        // Skip any parts that are outside the file limits
        if (!partInFile(addPart)) { continue; }

        if (addPart.time >= seekTime) {
          curPositions.insert(addPart);
          if (!nextBox) { break; }
        }
      }
    }
  }

  /// Shifts the read buffer (if needed) so that bytes pos through pos+len are currently buffered.
  /// Returns true on success, false on failure.
  bool InputMP4::subtitleLength(uint64_t textPosition, uint32_t & length) {
    if (textPosition < 2) { return false; }
    const uint64_t resume = inFile.getPos();
    if (!inFile.seek(textPosition - 2)) { return false; }
    char *prefix = 0;
    size_t size = 0;
    inFile.readSome(prefix, size, 2);
    const uint32_t textSize = size == 2 ? Bit::btohs(prefix) : 0;
    const bool restored = inFile.seek(resume);
    if (size != 2 || textSize > length || !restored) {
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Invalid timed text sample length");
      return false;
    }
    length = textSize;
    return true;
  }

  bool InputMP4::shiftTo(size_t pos, size_t len){
    if (pos < readPos || pos > readPos + readBuffer.size() + 512*1024 + bps){
      INFO_MSG("Buffer contains %" PRIu64 "-%" PRIu64 ", but we need %zu; seeking!", readPos, readPos + readBuffer.size(), pos);
      readBuffer.truncate(0);
      if (!inFile.seek(pos)){
        return false;
      }
      readPos = inFile.getPos();
    }else{
      //If we have more than 5MiB buffered and are more than 5MiB into the buffer, shift the first 4MiB off the buffer.
      //This prevents infinite growth of the read buffer for large files
      if (readBuffer.size() >= 5*1024*1024 && pos > readPos + 5*1024*1024 + bps){
        readBuffer.shift(4*1024*1024);
        readPos += 4*1024*1024;
      }
    }

    while (readPos+readBuffer.size() < pos+len && inFile && keepRunning()){
      inFile.readSome((pos+len) - (readPos+readBuffer.size()), *this);
    }
    if (readPos+readBuffer.size() < pos+len){
      if (mp4IncompleteReadMayRecover(inFile.getSize(), readPos + readBuffer.size())) {
        for (size_t attempts = 0; attempts < 3 && keepRunning(); ++attempts) {
          WARN_MSG("Read unsuccessful at %" PRIu64 ", seeking to retry (%zu/3)...", readPos + readBuffer.size(), attempts + 1);
          readBuffer.truncate(0);
          if (!inFile.seek(pos)) { return false; }
          readPos = inFile.getPos();
          while (readPos + readBuffer.size() < pos + len && inFile && keepRunning()) {
            inFile.readSome((pos + len) - (readPos + readBuffer.size()), *this);
          }
          if (readPos + readBuffer.size() >= pos + len) { return true; }
          Util::sleep(100);
        }
        return false;
      } else {
        WARN_MSG("Attempt to read past end of file!");
        return false;
      }
    }
    return true;
  }

}// namespace Mist
