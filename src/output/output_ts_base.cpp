#include "output_ts_base.h"

#include <mist/bitfields.h>

namespace Mist{
  TSOutput::TSOutput(Socket::Connection & conn, Util::Config & _cfg, JSON::Value & _capa)
    : TS_BASECLASS(conn, _cfg, _capa) {
    packCounter = 0;
    ts_from = 0;
    setBlocking(true);
    sendRepeatingHeaders = 0;
    lastHeaderTime = 0;
    maxSkipAhead = 0;
    batchTS = false;
  }

  void TSOutput::queueTS(const char *tsData, size_t len) {
    if (!batchTS) {
      sendTS(tsData, len);
      return;
    }
    tsBatch.append(tsData, len);
  }

  void TSOutput::flushTS() {
    if (!tsBatch.size()) { return; }
    sendTS(tsBatch, tsBatch.size());
    tsBatch.truncate(0);
  }

  void TSOutput::fillPacket(const char *data, size_t dataLen, bool & firstPack, bool video, bool keyframe,
                            size_t pkgPid, uint16_t & contPkg) {
    do{
      if (!packData.getBytesFree()){
        if ((sendRepeatingHeaders && thisPacket.getTime() - lastHeaderTime > sendRepeatingHeaders) || !packCounter){

          std::set<size_t> selectedTracks;
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            selectedTracks.insert(it->first);
          }

          lastHeaderTime = thisPacket.getTime();
          TS::Packet tmpPack;
          tmpPack.FromPointer(TS::PAT);
          tmpPack.setContinuityCounter(++contPAT);
          queueTS(tmpPack.checkAndGetBuffer());
          queueTS(TS::createPMT(selectedTracks, M, ++contPMT,
                                [this](const DTSC::Meta & M, size_t idx) { return pidMapper(M, idx); }));
          queueTS(TS::createSDT(streamName, ++contSDT));
          packCounter += 3;
        }
        queueTS(packData.checkAndGetBuffer());
        packCounter++;
        packData.clear();
      }

      if (!dataLen) { return; }

      if (packData.getBytesFree() == 184){
        packData.clear();
        packData.setPID(pkgPid);
        packData.setContinuityCounter(++contPkg);
        if (firstPack){
          packData.setUnitStart(1);
          if (video){
            if (keyframe){
              packData.setRandomAccess(true);
              packData.setESPriority(true);
            }
            packData.setPCR(thisPacket.getTime() * 27000);
          }
          firstPack = false;
        }
      }

      size_t tmp = packData.fillFree(data, dataLen);
      data += tmp;
      dataLen -= tmp;
    } while (dataLen);
  }

  size_t TSOutput::pidMapper(const DTSC::Meta & M, size_t idx) {
    // EOF removes finished tracks from userSelect; their PIDs remain reserved for this output.
    if (!pidMap.count(idx)) {
      std::set<size_t> selectedTracks;
      for (const auto & selection : userSelect) { selectedTracks.insert(selection.first); }
      pidMap = TS::buildPidMap(M, selectedTracks, targetParams, pidMap);
    }
    // Return 0 if not found, or found mapping otherwise
    auto f = pidMap.find(idx);
    if (f == pidMap.end()) { return 0; }
    return f->second;
  }

  void TSOutput::sendNext(){
    // An output that adds live tracks between packets (see Output::addsLiveTracksMidStream) does
    // not reselect here, where a reselection loses the packet in hand.
    static uint64_t lastMeta = 0;
    if (!addsLiveTracksMidStream() && Util::epoch() > lastMeta + 5) {
      lastMeta = Util::epoch();
      if (selectDefaultTracks()){
        INFO_MSG("Track selection changed - resending headers and continuing");
        packCounter = 0;
        return;
      }
    }
    if (liveSeek(true)) { return; }
    if (!M.trackLoaded(thisIdx)){return;}
    // Get ready some data to speed up accesses
    std::string type = M.getType(thisIdx);
    std::string codec = M.getCodec(thisIdx);
    bool video = (type == "video");
    size_t pkgPid = pidMapper(M, thisIdx);
    bool &firstPack = first[thisIdx];
    uint16_t &contPkg = contCounters[pkgPid];
    uint64_t packTime = thisPacket.getTime();
    bool keyframe = thisPacket.getInt("keyframe");
    firstPack = true;
    char *dataPointer = 0;
    size_t dataLen = 0;
    thisPacket.getString("data", dataPointer, dataLen); // data

    if (codec == "rawts"){
      for (size_t i = 0; i+188 <= dataLen; i+=188){sendTS(dataPointer+i, 188);}
      return;
    }

    packTime *= 90;
    std::string bs;
    // prepare bufferstring
    if (video){
      bool addInit = keyframe;
      bool addEndNal = true;
      if (codec == "H264" || codec == "HEVC"){
        uint32_t extraSize = 0;
        // A keyframe that carries both parameter sets itself needs no copy of the init data. One
        // that carries only one of them still gets both: a reader of the TS cannot set up the
        // track without the other, which is then only in the init data.
        if (codec == "H264"){
          size_t lenSize = 4;
          const std::string & init = M.getInit(thisIdx);
          if (init.size() > 4) { lenSize = (init[4] & 3) + 1; }
          bool hasSPS = false, hasPPS = false;
          size_t ctr = 0;
          size_t pos = 0;
          while (pos + lenSize < dataLen && ++ctr <= 5) {
            uint32_t nalSize = lenSize == 4 ? Bit::btohl(dataPointer + pos)
                                            : (lenSize == 2 ? Bit::btohs(dataPointer + pos) : (uint8_t)dataPointer[pos]);
            const uint8_t nalType = dataPointer[pos + lenSize] & 0x1f;
            if (nalType == 0x07) { hasSPS = true; }
            if (nalType == 0x08) { hasPPS = true; }
            if (nalType == 0x09) { addEndNal = false; }
            pos += nalSize + lenSize;
          }
          if (hasSPS && hasPPS) { addInit = false; }
        }

        if (addEndNal && codec == "H264"){extraSize += 6;}
        if (addInit){
          if (codec == "H264"){
            MP4::AVCC avccbox;
            avccbox.setPayload(M.getInit(thisIdx));
            bs = avccbox.asAnnexB();
            extraSize += bs.size();
          }
          if (codec == "HEVC"){
            MP4::HVCC hvccbox;
            hvccbox.setPayload(M.getInit(thisIdx));
            bs = hvccbox.asAnnexB();
            extraSize += bs.size();
          }
        }

        const uint32_t MAX_PES_SIZE = 65490 - 13;
        uint32_t ThisNaluSize = 0;
        uint32_t i = 0;
        int64_t offset = (int64_t)thisPacket.getInt("offset") * 90;

        bs.clear();
        TS::Packet::getPESVideoLeadIn(bs,
            (((dataLen + extraSize) > MAX_PES_SIZE) ? 0 : dataLen + extraSize),
            packTime, offset, true, M.getBps(thisIdx));
        fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);

        // End of previous nal unit, if not already present
        if (addEndNal && codec == "H264"){
          fillPacket("\000\000\000\001\011\360", 6, firstPack, video, keyframe, pkgPid, contPkg);
        }
        // Init data, if keyframe and not already present
        if (addInit){
          if (codec == "H264"){
            MP4::AVCC avccbox;
            avccbox.setPayload(M.getInit(thisIdx));
            bs = avccbox.asAnnexB();
            fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);
          }
          /*LTS-START*/
          if (codec == "HEVC"){
            MP4::HVCC hvccbox;
            hvccbox.setPayload(M.getInit(thisIdx));
            bs = hvccbox.asAnnexB();
            fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);
          }
          /*LTS-END*/
        }
        size_t lenSize = 4;
        if (codec == "H264"){
          std::string init = M.getInit(thisIdx);
          if (init.size() > 4){lenSize = (init[4] & 3) + 1;}
        }
        while (i + lenSize < (unsigned int)dataLen){
          if (lenSize == 4){
            ThisNaluSize = Bit::btohl(dataPointer + i);
          }else if (lenSize == 2){
            ThisNaluSize = Bit::btohs(dataPointer + i);
          }else{
            ThisNaluSize = dataPointer[i];
          }
          if (ThisNaluSize + i + lenSize > dataLen){
            WARN_MSG("Too big NALU detected (%" PRIu32 " > %zu) - skipping!",
                     ThisNaluSize + i + 4, dataLen);
            break;
          }
          fillPacket("\000\000\000\001", 4, firstPack, video, keyframe, pkgPid, contPkg);
          fillPacket(dataPointer + i + lenSize, ThisNaluSize, firstPack, video, keyframe, pkgPid, contPkg);
          i += ThisNaluSize + lenSize;
        }
      }else{
        int64_t offset = (int64_t)thisPacket.getInt("offset") * 90;
        bs.clear();
        TS::Packet::getPESVideoLeadIn(bs, 0, packTime, offset, true, M.getBps(thisIdx));
        fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);

        fillPacket(dataPointer, dataLen, firstPack, video, keyframe, pkgPid, contPkg);
      }
    }else if (type == "audio"){
      size_t tempLen = dataLen;
      if (codec == "AAC"){
        tempLen += 7;
        // Millisecond packet times jitter around the frame cadence. Snap them to whole 1024-sample
        // frames counted from the track's first frame, since a timeline may start at any sample;
        // every request for a VoD track then shares one grid.
        uint32_t freq = M.getRate(thisIdx);
        if (freq){
          const uint64_t aacSamples = packTime * freq / 90000;
          const auto phase = aacPhases.emplace(thisIdx, M.getFirstms(thisIdx) * freq / 1000 % 1024).first->second;
          const uint64_t frames = (aacSamples + 512 - std::min<uint64_t>(aacSamples + 512, phase)) / 1024;
          packTime = (frames * 1024 + phase) * 90000 / freq;
        }
      }
      if (codec == "opus"){
        tempLen += 3 + (dataLen/255);
        bs = TS::Packet::getPESPS1LeadIn(tempLen, packTime, M.getBps(thisIdx));
        fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);
        bs = "\177\340";
        bs.append(dataLen/255, (char)255);
        bs.append(1, (char)(dataLen-255*(dataLen/255)));
        fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);
      }else{
        bs.clear();
        TS::Packet::getPESAudioLeadIn(bs, tempLen, packTime, M.getBps(thisIdx));
        fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);
        if (codec == "AAC"){
          bs = TS::getAudioHeader(dataLen, M.getInit(thisIdx));
          fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);
        }
      }
      fillPacket(dataPointer, dataLen, firstPack, video, keyframe, pkgPid, contPkg);
    }else if (type == "meta"){
      if (codec == "SCTE35") {
        if (dataLen && dataPointer[0] == '{') {
          uint64_t duration = 30000;
          JSON::Value cmd(PARSEJSON, dataPointer, dataLen);
          if (cmd.isMember("splice_out")) { duration = cmd["splice_out"].asInt(); }
          TS::SpliceInfoSection sis;
          sis.randomizeSpliceID();
          sis.writeSpliceDuration(duration);
          sis.writeCRC();
          fillPacket(sis.checkAndGetBuffer() + 4, 36, firstPack, false, true, pkgPid, contPkg);
        }
      } else {
        long unsigned int tempLen = dataLen;
        if (codec == "JSON") { tempLen += 2; }
        bs = TS::Packet::getPESMetaLeadIn(tempLen, packTime, M.getBps(thisIdx));
        fillPacket(bs.data(), bs.size(), firstPack, video, keyframe, pkgPid, contPkg);
        if (codec == "JSON") {
          char dLen[2];
          Bit::htobs(dLen, dataLen);
          fillPacket(dLen, 2, firstPack, video, keyframe, pkgPid, contPkg);
        }
        fillPacket(dataPointer, dataLen, firstPack, video, keyframe, pkgPid, contPkg);
      }
    }
    if (packData.getBytesFree() < 184){
      packData.addStuffing();
      fillPacket(0, 0, firstPack, video, keyframe, pkgPid, contPkg);
    }
    flushTS();
  }
}// namespace Mist
