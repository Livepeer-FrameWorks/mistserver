#include "input_ogg.h"

#include <mist/bitfields.h>
#include <mist/defines.h>
#include <mist/stream.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace Mist {
  // Headers written by this version address packets as described on OggPacket::bpos.
  static const int64_t OGG_INDEX_VERSION = 2;

  OggStream::OggStream()
    : idx(INVALID_TRACK_ID), serial(0), codec(OGG::OPUS), headersLeft(0), unitsNum(1), unitsDen(1), kfgShift(0),
      theoraOneBased(true), channels(0), nextPage(0), partialBpos(0), havePartial(false), dropContinuation(false),
      skipStarts(0), lastTime(0), ended(false) {
    blockSize[0] = blockSize[1] = 0;
  }

  InputOGG::InputOGG(Util::Config *cfg) : Input(cfg) {
    capa["name"] = "OGG";
    capa["desc"] = "This input allows streaming of OGG files as Video on Demand.";
    capa["source_match"] = "/*.ogg";
    capa["source_prefill"] = "/";
#if defined(__CYGWIN__)
    capa["source_syntax"] = "/cygdrive/[DRIVE/path/to/][file_name]";
#else
    capa["source_syntax"] = "/[path/to/][file_name]";
#endif
    capa["source_help"] = "Location where MistServer can find the input file.";
    capa["source_file"] = "$source";
    capa["codecs"]["video"].append("theora");
    capa["codecs"]["audio"].append("vorbis");
    capa["codecs"]["audio"].append("opus");
    inFile = 0;
    fileSize = 0;
  }

  bool InputOGG::checkArguments() {
    if (config->getString("input") == "-") {
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Input from stdin not yet supported");
      return false;
    }
    return true;
  }

  bool InputOGG::preRun() {
    inFile = fopen(config->getString("input").c_str(), "r");
    if (!inFile) {
      Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed",
                          HTTP::logTarget(config->getString("input")).c_str());
      return false;
    }
    fseek(inFile, 0, SEEK_END);
    fileSize = ftell(inFile);
    fseek(inFile, 0, SEEK_SET);
    return true;
  }

  bool InputOGG::needHeader() {
    if (!readExistingHeader()) { return true; }
    return M.inputLocalVars["oggIndex"].asInt() != OGG_INDEX_VERSION;
  }

  bool InputOGG::readPage(uint64_t offset, OggPage & page, uint64_t & next) {
    if (offset + 27 > fileSize) { return false; }
    char head[27];
    fseek(inFile, offset, SEEK_SET);
    if (fread(head, 27, 1, inFile) != 1 || memcmp(head, "OggS", 4)) {
      WARN_MSG("No Ogg page at byte %" PRIu64 " of %" PRIu64, offset, fileSize);
      return false;
    }
    const uint8_t count = head[26];
    char lacing[255];
    if (count && fread(lacing, count, 1, inFile) != 1) { return false; }
    size_t bodySize = 0;
    for (size_t i = 0; i < count; ++i) { bodySize += (uint8_t)lacing[i]; }
    std::string body(bodySize, '\0');
    if (bodySize && fread((char *)body.data(), bodySize, 1, inFile) != 1) { return false; }
    page.offset = offset;
    page.type = head[5];
    page.granule = Bit::btohll_le(head + 6);
    page.serial = Bit::btohl_le(head + 14);
    page.segments.clear();
    page.complete.clear();
    size_t at = 0;
    size_t length = 0;
    for (size_t i = 0; i < count; ++i) {
      length += (uint8_t)lacing[i];
      if ((uint8_t)lacing[i] == 255) { continue; }
      page.segments.push_back(body.substr(at, length));
      page.complete.push_back(true);
      at += length;
      length = 0;
    }
    if (length) {
      page.segments.push_back(body.substr(at, length));
      page.complete.push_back(false);
    }
    next = offset + 27 + count + bodySize;
    return true;
  }

  /// Reads the header packets of every stream from the start of the file. With createTracks, it
  /// also describes each stream as a new track; otherwise it finds the track a loaded header made.
  bool InputOGG::parseHeaders(bool createTracks) {
    streams.clear();
    std::map<uint32_t, std::string> partials;
    uint64_t offset = 0;
    OggPage page;
    uint64_t next = 0;
    while (readPage(offset, page, next)) {
      offset = next;
      if (page.type & OGG::BeginOfStream) {
        if (page.segments.empty()) { continue; }
        const std::string & first = page.segments[0];
        OggStream stream;
        stream.serial = page.serial;
        if (first.size() >= 42 && !memcmp(first.data(), "\200theora", 7)) {
          stream.codec = OGG::THEORA;
          stream.headersLeft = 3;
        } else if (first.size() >= 30 && !memcmp(first.data(), "\001vorbis", 7)) {
          stream.codec = OGG::VORBIS;
          stream.headersLeft = 3;
        } else if (first.size() >= 19 && !memcmp(first.data(), "OpusHead", 8)) {
          stream.codec = OGG::OPUS;
          stream.headersLeft = 2;
        } else {
          INFO_MSG("Ignoring Ogg stream %" PRIu32 " of an unsupported codec", page.serial);
          continue;
        }
        if (createTracks) {
          stream.idx = meta.addTrack();
          meta.setID(stream.idx, page.serial);
        } else {
          std::set<size_t> tracks = M.getValidTracks();
          for (std::set<size_t>::iterator it = tracks.begin(); it != tracks.end(); ++it) {
            if (M.getID(*it) == page.serial) { stream.idx = *it; }
          }
          if (stream.idx == INVALID_TRACK_ID) {
            FAIL_MSG("Ogg stream %" PRIu32 " has no track in the loaded header", page.serial);
            return false;
          }
        }
        streams[page.serial] = stream;
        addHeader(streams[page.serial], first, createTracks);
        continue;
      }
      if (!streams.count(page.serial)) { continue; }
      OggStream & stream = streams[page.serial];
      for (size_t i = 0; i < page.segments.size() && stream.headersLeft; ++i) {
        partials[page.serial] += page.segments[i];
        if (!page.complete[i]) { break; }
        addHeader(stream, partials[page.serial], createTracks);
        partials[page.serial].clear();
      }
      bool done = true;
      for (std::map<uint32_t, OggStream>::iterator it = streams.begin(); it != streams.end(); ++it) {
        if (it->second.headersLeft) { done = false; }
      }
      if (done) { break; }
    }
    for (std::map<uint32_t, OggStream>::iterator it = streams.begin(); it != streams.end(); ++it) {
      if (it->second.headersLeft) {
        FAIL_MSG("Ogg stream %" PRIu32 " ends before its codec headers", it->first);
        return false;
      }
    }
    return streams.size();
  }

  /// Takes one header packet; the last one sets the stream's timing and, with createTracks, its track.
  void InputOGG::addHeader(OggStream & stream, const std::string & packet, bool createTracks) {
    stream.headers.push_back(packet);
    if (--stream.headersLeft) { return; }
    const std::string & id = stream.headers[0];
    if (stream.codec == OGG::THEORA) {
      const uint8_t major = id[7], minor = id[8], revision = id[9];
      stream.unitsNum = Bit::btohl(id.data() + 22);
      stream.unitsDen = Bit::btohl(id.data() + 26);
      if (!stream.unitsNum || !stream.unitsDen) { stream.unitsNum = stream.unitsDen = 1; }
      stream.kfgShift = (Bit::btohs(id.data() + 40) >> 5) & 0x1F;
      // Theora 3.2.1 and later count granule frames from one.
      stream.theoraOneBased = major > 3 || (major == 3 && (minor > 2 || (minor == 2 && revision >= 1)));
    }
    if (stream.codec == OGG::VORBIS) {
      stream.channels = id[11];
      stream.unitsNum = Bit::btohl_le(id.data() + 12);
      stream.unitsDen = 1;
      stream.blockSize[0] = 1 << ((uint8_t)id[28] & 0x0F);
      stream.blockSize[1] = 1 << ((uint8_t)id[28] >> 4);
      vorbis::header setup((char *)stream.headers[2].data(), stream.headers[2].size());
      stream.modes = setup.readModeDeque(stream.channels);
    }
    if (stream.codec == OGG::OPUS) {
      stream.unitsNum = 48000;
      stream.unitsDen = 1;
    }
    if (!createTracks) { return; }
    const size_t idx = stream.idx;
    if (stream.codec == OGG::OPUS) {
      meta.setType(idx, "audio");
      meta.setCodec(idx, "opus");
      meta.setInit(idx, id);
      return;
    }
    // Theora and Vorbis keep their three headers Xiph-laced, as Matroska stores them.
    std::string init(1, (char)2);
    for (size_t i = 0; i < 2; ++i) {
      init.append(stream.headers[i].size() / 255, (char)255);
      init += (char)(stream.headers[i].size() % 255);
    }
    for (size_t i = 0; i < 3; ++i) { init += stream.headers[i]; }
    if (stream.codec == OGG::THEORA) {
      meta.setType(idx, "video");
      meta.setCodec(idx, "theora");
      meta.setWidth(idx, Bit::btoh24(id.data() + 14));
      meta.setHeight(idx, Bit::btoh24(id.data() + 17));
      meta.setFpks(idx, stream.unitsNum * 1000 / stream.unitsDen);
    } else {
      meta.setType(idx, "audio");
      meta.setCodec(idx, "vorbis");
      meta.setRate(idx, stream.unitsNum);
      meta.setChannels(idx, stream.channels);
      meta.setSize(idx, 16);
    }
    meta.setInit(idx, init);
  }

  bool InputOGG::readHeader() {
    if (!inFile) { return false; }
    meta.reInit(config->getString("streamname"), true);
    if (!parseHeaders(true)) {
      Util::logExitReason(ER_FORMAT_SPECIFIC, "No playable Ogg stream in '%s'",
                          HTTP::logTarget(config->getString("input")).c_str());
      return false;
    }
    meta.inputLocalVars["oggIndex"] = OGG_INDEX_VERSION;
    for (std::map<uint32_t, OggStream>::iterator it = streams.begin(); it != streams.end(); ++it) {
      resetReading(it->second, 0);
      // The scan from the start reads the codec headers again; they are not media.
      it->second.headersLeft = it->second.headers.size();
      it->second.dropContinuation = false;
    }
    getNext();
    while (thisPacket) {
      meta.update(thisPacket);
      getNext();
    }
    return true;
  }

  void InputOGG::resetReading(OggStream & stream, uint64_t pageOffset) {
    stream.nextPage = pageOffset;
    stream.partial.clear();
    stream.havePartial = false;
    // A page found by seeking may open with the tail of a packet that started earlier.
    stream.dropContinuation = true;
    stream.skipStarts = 0;
    stream.headersLeft = 0;
    stream.untimed.clear();
    stream.ready.clear();
    stream.lastTime = 0;
    stream.ended = false;
  }

  /// Duration of a packet in granule units. Vorbis packets count half their block: the true
  /// overlap also depends on the previous packet, which a page read after a seek does not have.
  uint64_t InputOGG::packetUnits(const OggStream & stream, const std::string & data) const {
    if (stream.codec == OGG::THEORA) { return 1; }
    if (!data.size()) { return 0; }
    const uint8_t first = data[0];
    if (stream.codec == OGG::OPUS) {
      const uint8_t config = first >> 3;
      static const uint32_t silk[4] = {480, 960, 1920, 2880};
      static const uint32_t hybrid[2] = {480, 960};
      static const uint32_t celt[4] = {120, 240, 480, 960};
      const uint32_t frameSamples = config < 12 ? silk[config % 4] : (config < 16 ? hybrid[config % 2] : celt[config % 4]);
      const uint8_t code = first & 3;
      const uint32_t frames = code == 0 ? 1 : (code < 3 ? 2 : (data.size() > 1 ? ((uint8_t)data[1] & 0x3F) : 0));
      return (uint64_t)frameSamples * frames;
    }
    if ((first & 1) || stream.modes.empty()) { return 0; }
    size_t bits = 0;
    for (size_t left = stream.modes.size() - 1; left; left >>= 1) { ++bits; }
    size_t mode = 0;
    for (size_t b = 0; b < bits; ++b) {
      const size_t pos = 1 + b;
      if (pos / 8 >= data.size()) { return 0; }
      mode |= (((uint8_t)data[pos / 8] >> (pos % 8)) & 1) << b;
    }
    if (mode >= stream.modes.size()) { return 0; }
    return stream.blockSize[stream.modes[mode].blockFlag ? 1 : 0] / 2;
  }

  /// Gives the waiting packets their times, counting back from the granule position of the page
  /// the last of them completed on, and moves those to play to the ready queue.
  void InputOGG::timePackets(OggStream & stream, uint64_t granule) {
    int64_t end = granule;
    if (stream.codec == OGG::THEORA) {
      int64_t frame = (granule >> stream.kfgShift) + (granule & ((1ull << stream.kfgShift) - 1));
      if (stream.theoraOneBased && frame) { --frame; }
      end = frame + 1;
    }
    for (std::deque<OggPacket>::reverse_iterator it = stream.untimed.rbegin(); it != stream.untimed.rend(); ++it) {
      end -= it->units;
      const uint64_t start = end > 0 ? end : 0;
      it->time = start * 1000 * stream.unitsDen / stream.unitsNum;
    }
    while (stream.untimed.size()) {
      OggPacket & packet = stream.untimed.front();
      if (packet.time < stream.lastTime) { packet.time = stream.lastTime; }
      stream.lastTime = packet.time;
      if (packet.emit) { stream.ready.push_back(packet); }
      stream.untimed.pop_front();
    }
  }

  /// Reads this stream's pages until it has a timed packet or its file ends.
  bool InputOGG::fill(OggStream & stream) {
    while (stream.ready.empty() && !stream.ended) {
      OggPage page;
      uint64_t next = 0;
      if (!readPage(stream.nextPage, page, next)) {
        stream.ended = true;
        break;
      }
      stream.nextPage = next;
      if (page.serial != stream.serial) { continue; }
      uint64_t starts = 0;
      for (size_t i = 0; i < page.segments.size(); ++i) {
        if (i == 0 && (page.type & OGG::Continued)) {
          if (!stream.havePartial || stream.dropContinuation) {
            stream.havePartial = false;
            stream.partial.clear();
            stream.dropContinuation = !page.complete[i];
            continue;
          }
          stream.partial += page.segments[i];
        } else {
          stream.partial = page.segments[i];
          stream.partialBpos = page.offset * 256 + starts;
          stream.havePartial = true;
          ++starts;
        }
        stream.dropContinuation = false;
        if (!page.complete[i]) { break; }
        OggPacket packet;
        packet.data.swap(stream.partial);
        packet.bpos = stream.partialBpos;
        stream.havePartial = false;
        if (stream.headersLeft) {
          --stream.headersLeft;
          continue;
        }
        if (stream.codec == OGG::THEORA && packet.data.size() && ((uint8_t)packet.data[0] & 0x80)) { continue; }
        packet.emit = true;
        if (stream.skipStarts) {
          --stream.skipStarts;
          packet.emit = false;
        }
        // Theora repeats the previous frame for an empty packet; it still takes a frame's time.
        if (!packet.data.size()) { packet.emit = false; }
        packet.units = packetUnits(stream, packet.data);
        packet.keyframe = stream.codec == OGG::THEORA && packet.data.size() && !((uint8_t)packet.data[0] & 0x40);
        packet.time = 0;
        stream.untimed.push_back(packet);
      }
      if (page.granule != 0xFFFFFFFFFFFFFFFFull && stream.untimed.size()) { timePackets(stream, page.granule); }
    }
    if (stream.ready.empty() && stream.ended && stream.untimed.size()) {
      // No page with a granule position followed: continue from the last timed packet.
      uint64_t units = stream.lastTime * stream.unitsNum / (1000 * stream.unitsDen);
      for (std::deque<OggPacket>::iterator it = stream.untimed.begin(); it != stream.untimed.end(); ++it) {
        units += it->units;
      }
      timePackets(stream, units);
    }
    return stream.ready.size();
  }

  OggStream *InputOGG::streamForTrack(size_t idx) {
    for (std::map<uint32_t, OggStream>::iterator it = streams.begin(); it != streams.end(); ++it) {
      if (it->second.idx == idx) { return &it->second; }
    }
    return 0;
  }

  void InputOGG::getNext(size_t idx) {
    thisPacket.null();
    if (streams.empty() && !parseHeaders(false)) { return; }
    OggStream *chosen = 0;
    if (idx != INVALID_TRACK_ID) {
      chosen = streamForTrack(idx);
      if (!chosen || !fill(*chosen)) { return; }
    } else {
      for (std::map<uint32_t, OggStream>::iterator it = streams.begin(); it != streams.end(); ++it) {
        if (!fill(it->second)) { continue; }
        if (!chosen || it->second.ready.front().time < chosen->ready.front().time) { chosen = &it->second; }
      }
      if (!chosen) { return; }
    }
    OggPacket packet = chosen->ready.front();
    chosen->ready.pop_front();
    thisTime = packet.time;
    thisIdx = chosen->idx;
    thisPacket.genericFill(packet.time, 0, chosen->idx, packet.data.data(), packet.data.size(), packet.bpos, packet.keyframe);
  }

  void InputOGG::seek(uint64_t seekTime, size_t idx) {
    if (streams.empty() && !parseHeaders(false)) { return; }
    std::set<size_t> tracks;
    if (idx != INVALID_TRACK_ID) {
      tracks.insert(idx);
    } else {
      for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it) {
        tracks.insert(it->first);
      }
    }
    for (std::map<uint32_t, OggStream>::iterator it = streams.begin(); it != streams.end(); ++it) {
      // Streams that are not read stay at their end so they give no packets.
      if (!tracks.count(it->second.idx)) {
        resetReading(it->second, fileSize);
        it->second.ended = true;
        continue;
      }
      DTSC::Keys keys(M.keys(it->second.idx));
      size_t key = keys.getFirstValid();
      for (size_t i = keys.getFirstValid(); i < keys.getEndValid() && keys.getTime(i) <= seekTime; ++i) { key = i; }
      const uint64_t bpos = keys.getEndValid() > keys.getFirstValid() ? keys.getBpos(key) : 0;
      resetReading(it->second, bpos / 256);
      it->second.skipStarts = bpos % 256;
    }
  }
} // namespace Mist
