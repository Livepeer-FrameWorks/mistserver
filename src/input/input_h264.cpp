#include "input_h264.h"
#include <algorithm>
#include <mist/bitfields.h>
#include <mist/h264.h>
#include <mist/mp4_generic.h>

namespace Mist{
  InputH264::InputH264(Util::Config *cfg) : Input(cfg){
    capa["name"] = "H264";
    capa["desc"] = "This input allows you to take raw H264 Annex B data over a standard input "
                   "pipe, and turn it into a live stream.";
    capa["source_match"] = "h264-exec:*";
    // May be set to always-on mode
    capa["source_prefill"] = "h264-exec:";
    capa["source_syntax"].append("h264-exec:[COMMAND]");
    capa["source_syntax"].append("h264:[COMMAND]");
    capa["source_help"] = "Run whatever command is given as if it's ran in the terminal. MistServer will expect to receive raw H264 Annex B data from the command.";
    capa["always_match"].append("h264-exec:*");
    capa["priority"] = 0;
    capa["codecs"]["video"].append("H264");
    frameCount = 0;
    startTime = Util::bootMS();
    inputProcess = 0;
  }

  bool InputH264::openStreamSource(){
    sourceWaits = true;
    if (config->getString("input") != "-"){
      std::deque<std::string> args;
      Util::shellSplit(config->getString("input").substr(10), args);
      inputProgram = args.size() ? args[0] : "";
      if (!Util::Procs::prepareConfigured(args)) {
        Util::logExitReason(ER_EXEC_FAILURE, "this command is not allowed as a source");
        return false;
      }

      int fin = -1, fout = -1, ferr = -1;
      inputProcess = Util::Procs::StartPiped(args, &fin, &fout, &ferr);
      if (inputProcess) { inputErrors.start(ferr); }
      INFO_MSG("Reading from process %d: %s", inputProcess, HTTP::logTarget(config->getString("input")).c_str());
      myConn.open(-1, fout);
    }else{
      myConn.open(fileno(stdout), fileno(stdin));
    }
    // The units are found in annexB, across reads; the connection only hands over what it read.
    myConn.Received().splitter.clear();
    return true;
  }

  void InputH264::parseStreamHeader(){
    tNumber = meta.addTrack();
    meta.setType(tNumber, "video");
    meta.setCodec(tNumber, "H264");
    meta.setID(tNumber, tNumber);
    waitsSinceData = 0;
    INFO_MSG("Waiting for init data...");
    // Frames are only made once the SPS and PPS set the init data, so the first frame marks it. That
    // frame is the first keyframe: it is buffered as the first packet of the stream.
    getNext();
    if (!thisPacket) { return; }
    replayPacket = true;
    INFO_MSG("Init data received!");
  }

  bool InputH264::checkArguments(){
    std::string input = config->getString("input");
    if (input != "-" && input.substr(0, 10) != "h264-exec:"){
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Unsupported input type: %s", HTTP::logTarget(input).c_str());
      return false;
    }
    return true;
  }

  /// Takes the next NAL unit of the Annex B source data from annexB into nal, without its start
  /// code and trailing zero bytes. A unit is complete once the start code after it was read, or once
  /// the source ended. Returns false when no complete unit was read yet.
  bool InputH264::takeNal(std::string & nal) {
    static const std::string startCode("\000\000\001", 3);
    const size_t begin = annexB.find(startCode);
    if (begin == std::string::npos) {
      // Nothing before the first start code belongs to a unit; its last two bytes may begin one.
      if (sourceEnded) {
        annexB.clear();
      } else if (annexB.size() > 2) {
        annexB.erase(0, annexB.size() - 2);
      }
      annexBScanned = 0;
      return false;
    }
    const size_t payload = begin + startCode.size();
    size_t end = annexB.find(startCode, std::max(payload, annexBScanned));
    if (end == std::string::npos) {
      if (!sourceEnded) {
        // The start code that ends this unit may begin in the last two bytes read so far.
        annexBScanned = std::max(payload, annexB.size() - std::min(annexB.size(), (size_t)2));
        return false;
      }
      end = annexB.size();
    }
    size_t len = end - payload;
    while (len && !annexB[payload + len - 1]) { --len; }
    nal.assign(annexB, payload, len);
    annexB.erase(0, end);
    annexBScanned = 0;
    return true;
  }

  /// Collects the NAL units of the source into frames, and fills thisPacket with the next complete
  /// one. A frame ends where the next begins: at an access unit delimiter, SEI, SPS or PPS after its
  /// slices, or at a slice that starts a picture (first_mb_in_slice 0); the last one ends with the
  /// source. The SPS and PPS go into the init data, and frames before it are dropped. Returns false
  /// when the source data read so far completes no frame.
  bool InputH264::fillFrame() {
    std::string nal;
    while (true) {
      const bool haveNal = takeNal(nal);
      if (!haveNal && !sourceEnded) { return false; }
      const uint8_t nalType = haveNal && nal.size() ? (nal[0] & 0x1F) : 0;
      const bool slice = nalType == 1 || nalType == 5;
      const bool startsFrame = (nalType >= 6 && nalType <= 9) || (slice && nal.size() > 1 && (nal[1] & 0x80));
      bool filled = false;
      if (frameHasSlice && (!haveNal || startsFrame)) {
        uint64_t ts = Util::bootMS() - startTime;
        if (M.getFpks(tNumber)) { ts = frameCount * 1000000 / M.getFpks(tNumber); }
        thisPacket.genericFill(ts, 0, tNumber, frameNals.data(), frameNals.size(), 0, frameKey);
        thisTime = ts;
        thisIdx = tNumber;
        ++frameCount;
        frameNals.clear();
        frameHasSlice = false;
        frameKey = false;
        filled = true;
      }
      if (!haveNal) { return filled; }
      if (!nalType) {
        if (filled) { return true; }
        continue;
      }
      INSANE_MSG("NAL unit, type %u, size %zu", nalType, nal.size());
      if (nalType == 7 || nalType == 8) {
        if (nalType == 7) { spsInfo = nal; }
        if (nalType == 8) { ppsInfo = nal; }
        if (!meta.getInit(tNumber).size() && spsInfo.size() && ppsInfo.size()) {
          h264::sequenceParameterSet sps(spsInfo.data(), spsInfo.size());
          if (sps) {
            meta.setWidth(tNumber, sps.chars.width);
            meta.setHeight(tNumber, sps.chars.height);
            meta.setFpks(tNumber, sps.chars.fps * 1000);
            if (M.getFpks(tNumber) < 100 || M.getFpks(tNumber) > 1000000) { meta.setFpks(tNumber, 0); }
          }
          MP4::AVCC avccBox;
          avccBox.setVersion(1);
          avccBox.setProfile(spsInfo[1]);
          avccBox.setCompatibleProfiles(spsInfo[2]);
          avccBox.setLevel(spsInfo[3]);
          avccBox.setSPSCount(1);
          avccBox.setSPS(spsInfo);
          avccBox.setPPSCount(1);
          avccBox.setPPS(ppsInfo);
          meta.setInit(tNumber, avccBox.payload(), avccBox.payloadSize());
        }
      } else if (M.getInit(tNumber).size()) {
        char size[4];
        Bit::htobl(size, nal.size());
        frameNals.append(size, 4);
        frameNals.append(nal);
        if (slice) { frameHasSlice = true; }
        if (nalType == 5) { frameKey = true; }
      }
      if (filled) { return true; }
    }
  }

  void InputH264::getNext(size_t idx) {
    if (replayPacket) {
      replayPacket = false;
      return;
    }
    bool sourceExited = false;
    while (config->is_active) {
      if (fillFrame()) { return; }
      if (sourceEnded) { break; }
      if (myConn.spool(true)) {
        waitsSinceData = 0;
        annexB.append(myConn.Received().remove(myConn.Received().bytes()));
        continue;
      }
      // A source process that exited wrote all it will before it did: read on until nothing is left.
      if (!myConn || sourceExited) {
        sourceEnded = true;
        if (inputProcess) { Util::Procs::logSourceExit(inputProcess, inputProgram, &inputErrors); }
        continue;
      }
      if (inputProcess && !Util::Procs::childRunning(inputProcess)) {
        sourceExited = true;
        continue;
      }
      Util::sleep(25);
      ++waitsSinceData;
      if (inputProcess && waitsSinceData > 5000 / 25 && (waitsSinceData % 40) == 0) {
        WARN_MSG("No H264 data received for > 5s, killing source process");
        Util::Procs::Stop(inputProcess);
      }
    }
    thisPacket.null();
  }
}// namespace Mist
