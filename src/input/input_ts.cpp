#include "input_ts.h"
#include "srt_address.h"

#include <mist/defines.h>
#include <mist/flv_tag.h>
#include <mist/http_parser.h>
#include <mist/mp4_generic.h>
#include <mist/procs.h>
#include <mist/stream.h>
#include <mist/timing.h>
#include <mist/ts_packet.h>
#include <mist/util.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>

std::mutex threadClaimMutex;
std::string globalStreamName;
TS::Stream liveStream;
Util::Config *cfgPointer = NULL;

#define THREAD_TIMEOUT 15
/// How much of a source that waits the track threads may have left to buffer before it is read further.
#define PIPE_UNBUFFERED_MS 5000
std::map<size_t, uint64_t> threadTimer;

std::set<size_t> claimableThreads;

/// Global, so that all tracks stay in sync
int64_t timeStampOffset = 0;

void parseThread(Mist::InputTS *input){
  uint64_t lastTimeStamp = 0;

  size_t tid = 0;
  {
    std::lock_guard<std::mutex> guard(threadClaimMutex);
    if (claimableThreads.size()){
      tid = *claimableThreads.begin();
      claimableThreads.erase(claimableThreads.begin());
    }
  }
  if (tid == 0){return;}

  Comms::Users userConn;
  DTSC::Meta meta;
  DTSC::Packet pack;
  bool dataTrack = liveStream.isDataTrack(tid);
  size_t idx = INVALID_TRACK_ID;
  {
    std::lock_guard<std::mutex> guard(threadClaimMutex);
    threadTimer[tid] = Util::bootSecs();
  }
  while (Util::bootSecs() - threadTimer[tid] < THREAD_TIMEOUT && cfgPointer->is_active &&
         (!dataTrack || (userConn ? userConn : true))){
    liveStream.parse(tid);
    if (!liveStream.hasPacket(tid)){
      Util::sleep(100);
      continue;
    }
    threadTimer[tid] = Util::bootSecs();
    //Non-stream tracks simply flush all packets and continue
    if (!dataTrack){
      while (liveStream.hasPacket(tid)){liveStream.getPacket(tid, pack);}
      continue;
    }
    //If we arrive here, we want the stream data
    //Make sure the track is valid, loaded, etc
    if (!meta || idx == INVALID_TRACK_ID || !meta.trackValid(idx)){
      {//Only lock the mutex for as long as strictly necessary
        std::lock_guard<std::mutex> guard(threadClaimMutex);
        std::map<std::string, std::string> overrides;
        overrides["singular"] = "";
        overrides[Util::LITERAL_SOURCE_OVERRIDE] = "";
        if (!Util::streamAlive(globalStreamName) && !Util::startInput(globalStreamName, "push://INTERNAL_ONLY:" + cfgPointer->getString("input"), true, true, overrides)){
          FAIL_MSG("Could not start buffer for %s", globalStreamName.c_str());
          return;
        }
        if (!input->hasMeta()){input->reloadClientMeta();}
      }
      //This meta object is thread local, no mutex needed
      meta.reInit(globalStreamName, false);
      if (!meta){
        // Meta init failure, retry later
        // Clear packet buffers so we don't use infinite memory while waiting
        while (liveStream.hasPacket(tid)) { liveStream.getPacket(tid, pack); }
        Util::sleep(100);
        continue;
      }
      liveStream.initializeMetadata(meta, tid);
      idx = meta.trackIDToIndex(tid, getpid());
      if (idx != INVALID_TRACK_ID){
        //Successfully assigned a track index! Inform the buffer we're pushing
        userConn.reload(globalStreamName, idx, COMM_STATUS_ACTSOURCEDNT);
      }
      //Any kind of failure? Retry later.
      if (idx == INVALID_TRACK_ID || !meta.trackValid(idx)){
        // Clear packet buffers so we don't use infinite memory while waiting
        while (liveStream.hasPacket(tid)) { liveStream.getPacket(tid, pack); }
        Util::sleep(100);
        continue;
      }
      // A thread also takes up a track the buffer kept after the previous thread for it stopped,
      // when the source was silent for THREAD_TIMEOUT. Its first packet arrives late by that
      // silence, which is no jitter of the track: the measurement starts over as for a new track.
      std::lock_guard<std::mutex> guard(threadClaimMutex);
      input->restartTrackJitter(idx);
    }
    while (liveStream.hasPacket(tid)){
      liveStream.getPacket(tid, pack);
      if (pack){
        char *data;
        size_t dataLen;
        pack.getString("data", data, dataLen);
        uint64_t adjustTime = pack.getTime() + timeStampOffset;
        if (lastTimeStamp || timeStampOffset){
          if (lastTimeStamp + 5000 < adjustTime || lastTimeStamp > adjustTime + 5000){
            INFO_MSG("Timestamp jump " PRETTY_PRINT_MSTIME " -> " PRETTY_PRINT_MSTIME ", compensating.", PRETTY_ARG_MSTIME(lastTimeStamp), PRETTY_ARG_MSTIME(adjustTime));
            timeStampOffset += (lastTimeStamp-adjustTime);
            adjustTime = pack.getTime() + timeStampOffset;
          }
        }
        lastTimeStamp = adjustTime;
        if (!meta.getBootMsOffset()){meta.setBootMsOffset(Util::bootMS() - adjustTime);}
        {
          std::lock_guard<std::mutex> guard(threadClaimMutex);
          //If the main thread's local metadata doesn't have this track yet, reload metadata
          if (!input->trackLoaded(idx)){
            input->reloadClientMeta();
            if (!input->trackLoaded(idx)){
              FAIL_MSG("Track %zu could not be loaded into main thread - throwing away packet", idx);
              continue;
            }
          }
          if (input->discardFeedPacket(adjustTime, idx)) { continue; }
          input->bufferLivePacket(adjustTime, pack.getInt("offset"), idx, data, dataLen,
                                pack.getInt("bpos"), pack.getFlag("keyframe"));
        }
      }
    }
  }

  //On shutdown, make sure to clean up stream buffer
  if (idx != INVALID_TRACK_ID){
    std::lock_guard<std::mutex> guard(threadClaimMutex);
    input->liveFinalize(idx);
  }

  std::string reason = "unknown reason";
  if (!(Util::bootSecs() - threadTimer[tid] < THREAD_TIMEOUT)){
    reason = "thread timeout";
  }else{
    if (!cfgPointer->is_active){
      reason = "input shutting down";
    }else{
      if (liveStream.isDataTrack(tid) && !userConn){
        reason = "buffer disconnect";
        cfgPointer->is_active = false;
      }
    }
  }
  INFO_MSG("Shutting down thread for %zu because %s", tid, reason.c_str());
  {
    std::lock_guard<std::mutex> guard(threadClaimMutex);
    threadTimer.erase(tid);
  }
  liveStream.eraseTrack(tid);
  if (dataTrack && userConn){userConn.setStatus(COMM_STATUS_DISCONNECT | userConn.getStatus());}
}

namespace Mist{

  /// Version of the index this input writes; a stored index of another version is regenerated.
  static const int64_t TS_INDEX_VERSION = 2;

  /// Constructor of TS Input
  /// \arg cfg Util::Config that contains all current configurations.
  InputTS::InputTS(Util::Config *cfg) : Input(cfg){
    rawMode = false;
    udpMode = false;
    rawIdx = INVALID_TRACK_ID;
    lastRawPacket = 0;
    readPos = 0;
    unitStartSeen = false;
    capa["name"] = "TS";
    capa["index"]["field"] = "ts_input_version";
    capa["index"]["version"] = TS_INDEX_VERSION;
    capa["desc"] =
        "This input allows you to stream MPEG2-TS data from static files (/*.ts), streamed files "
        "or named pipes (stream://*.ts), streamed over HTTP (http(s)://*.ts, http(s)-ts://*), "
        "standard input (ts-exec:*), or multicast/unicast UDP sockets (tsudp://*).";
    capa["source_match"].append("/*.ts");
    capa["source_match"].append("/*.mts");
    capa["source_file"] = "$source";
    capa["source_match"].append("/*.m2ts");
    capa["source_match"].append("stream://*.ts");
    capa["source_match"].append("tsudp://*");
    capa["source_match"].append("ts-exec:*");
    capa["source_match"].append("http://*.ts");
    capa["source_match"].append("http://*.m2ts");
    capa["source_match"].append("http://*.mts");
    capa["source_match"].append("http-ts://*");
    capa["source_match"].append("https://*.ts");
    capa["source_match"].append("https://*.m2ts");
    capa["source_match"].append("https://*.mts");
    capa["source_match"].append("https-ts://*");
    capa["source_match"].append("s3+http://*.ts");
    capa["source_match"].append("s3+http://*.m2ts");
    capa["source_match"].append("s3+http://*.mts");
    capa["source_match"].append("s3+https://*.ts");
    capa["source_match"].append("s3+https://*.m2ts");
    capa["source_match"].append("s3+https://*.mts");
    // These can/may be set to always-on mode
    capa["source_prefill"].append("/");
    capa["source_prefill"].append("stream://");
    capa["source_prefill"].append("tsudp://");
    capa["source_prefill"].append("ts-exec:");
    capa["source_prefill"].append("http://");
    capa["source_prefill"].append("http-ts://");
    capa["source_prefill"].append("https://");
    capa["source_prefill"].append("https-ts://");
    capa["source_prefill"].append("s3+http://");
    capa["source_prefill"].append("s3+https://");

#if defined(__CYGWIN__)
    capa["source_syntax"].append("/cygdrive/[DRIVE/path/to/][file_name]");
#else
    capa["source_syntax"].append("/[path/to/][file_name]");
#endif
    capa["source_syntax"].append("tsudp://[address]:[port]");
    capa["source_syntax"].append("http://[address]");
    capa["source_syntax"].append("https://[address]");
    capa["source_syntax"].append("http-ts://[address]");
    capa["source_syntax"].append("https-ts://[address]");
    capa["source_syntax"].append("ts-exec:[COMMAND]");
    capa["source_syntax"].append("stream://[path/to/pipe].ts");
    capa["source_help"]["default"] = "Location where MistServer can find the input file.";
    capa["source_help"]["stream://"] = "Location where MistServer can find the named pipe.";
    capa["source_help"]["tsudp://[address]:[port]"] = "UDP address to listen for using uni- or multi-cast. Note: specifying the port is required.";
    capa["source_help"]["ts-exec:[COMMAND]"] = "MistServer will execute the command as if it's ran in the terminal and will expect to receive MPEG-TS data from the command.";
    capa["always_match"].append("stream://*.ts");
    capa["always_match"].append("tsudp://*");
    capa["always_match"].append("ts-exec:*");
    capa["always_match"].append("http://*.ts");
    capa["always_match"].append("http-ts://*");
    capa["always_match"].append("https://*.ts");
    capa["always_match"].append("https-ts://*");
    capa["always_match"].append("s3+http://*.ts");
    capa["always_match"].append("s3+https://*.ts");
    capa["incoming_push_url"] = "udp://$host:$port";
    capa["incoming_push_url_match"] = "tsudp://*";
    capa["priority"] = 9;
    capa["codecs"]["video"].append("H264");
    capa["codecs"]["video"].append("MPEG4");
    capa["codecs"]["video"].append("HEVC");
    capa["codecs"]["video"].append("MPEG2");
    capa["codecs"]["audio"].append("AAC");
    capa["codecs"]["audio"].append("EAC-3");
    capa["codecs"]["audio"].append("AC3");
    capa["codecs"]["audio"].append("MP2");
    capa["codecs"]["audio"].append("opus");
    capa["codecs"]["passthrough"].append("rawts");
    inputProcess = 0;
    isFinished = false;

#ifndef WITH_SRT
    {
      pid_t srt_tx = -1;
      const char *args[] ={"srt-live-transmit", 0};
      srt_tx = Util::Procs::StartPiped(args, 0, 0, 0);
      if (srt_tx > 1){
        capa["source_match"].append("srt://*");
        capa["always_match"].append("srt://*");
        capa["desc"] =
            capa["desc"].asStringRef() + " Non-native SRT support (srt://*) is installed and available.";
      }else{
        capa["desc"] = capa["desc"].asStringRef() +
                       " To enable non-native SRT support, please install the srt-live-transmit binary.";
      }
    }
#endif

    capa["optional"]["DVR"]["name"] = "Buffer time (ms)";
    capa["optional"]["DVR"]["help"] =
        "The target available buffer time for this live stream, in milliseconds. This is the time "
        "available to seek around in, and will automatically be extended to fit whole keyframes as "
        "well as the minimum duration needed for stable playback.";
    capa["optional"]["DVR"]["type"] = "uint";
    capa["optional"]["DVR"]["default"] = 50000;

    capa["optional"]["maxkeepaway"]["name"] = "Maximum live keep-away distance";
    capa["optional"]["maxkeepaway"]["help"] = "Maximum distance in milliseconds to fall behind the live point for stable playback.";
    capa["optional"]["maxkeepaway"]["type"] = "uint";
    capa["optional"]["maxkeepaway"]["default"] = 45000;

    capa["optional"]["segmentsize"]["name"] = "Segment size (ms)";
    capa["optional"]["segmentsize"]["help"] = "Target time duration in milliseconds for segments.";
    capa["optional"]["segmentsize"]["type"] = "uint";
    capa["optional"]["segmentsize"]["default"] = DEFAULT_FRAGMENT_DURATION;

    capa["optional"]["datatrack"]["name"] = "MPEG Data track parser";
    capa["optional"]["datatrack"]["help"] = "Which parser to use for data tracks";
    capa["optional"]["datatrack"]["type"] = "select";
    capa["optional"]["datatrack"]["option"] = "--datatrack";
    capa["optional"]["datatrack"]["short"] = "D";
    capa["optional"]["datatrack"]["default"] = "";
    capa["optional"]["datatrack"]["select"][0u][0u] = "";
    capa["optional"]["datatrack"]["select"][0u][1u] = "None / disabled";
    capa["optional"]["datatrack"]["select"][1u][0u] = "json";
    capa["optional"]["datatrack"]["select"][1u][1u] = "2b size-prepended JSON";

    JSON::Value option;
    option["long"] = "datatrack";
    option["short"] = "D";
    option["arg"] = "string";
    option["default"] = "";
    option["help"] = "Which parser to use for data tracks";
    config->addOption("datatrack", option);

    capa["optional"]["fallback_stream"]["name"] = "Fallback stream";
    capa["optional"]["fallback_stream"]["help"] =
        "Alternative stream to load for playback when there is no active broadcast";
    capa["optional"]["fallback_stream"]["type"] = "str";
    capa["optional"]["fallback_stream"]["default"] = "";

    capa["optional"]["raw"]["name"] = "Raw input mode";
    capa["optional"]["raw"]["help"] = "Enable raw MPEG-TS passthrough mode";
    capa["optional"]["raw"]["option"] = "--raw";

    option.null();
    option["long"] = "raw";
    option["short"] = "R";
    option["help"] = "Enable raw MPEG-TS passthrough mode";
    config->addOption("raw", option);
    capa["optional"]["DVR"]["display"] = "always";
  }

  InputTS::~InputTS(){
    if (!standAlone){
      std::lock_guard<std::mutex> guard(threadClaimMutex);
      threadTimer.clear();
      claimableThreads.clear();
    }
  }

  bool skipPipes = false;

  bool InputTS::checkArguments(){
    // An srt:// source is read through srt-live-transmit. That command is built here from the parsed
    // source, not from configured text, so it is not a configured command and needs no permission;
    // a ts-exec: source that names srt-live-transmit itself still does.
    srtCommand.clear();
    if (config->getString("input").substr(0, 6) == "srt://"){
      const std::string source = HTTP::URL(config->getString("input")).getUrl();
      srtCommand = {"srt-live-transmit", source, "file://con"};
      INFO_MSG("Reading SRT source %s through srt-live-transmit", HTTP::logTarget(source).c_str());
    }
    if (config->getString("datatrack") == "json"){
      liveStream.setRawDataParser(TS::JSON);
      tsStream.setRawDataParser(TS::JSON);
    }

    // We call preRun early and, if successful, close the opened reader.
    // This is to ensure we have udpMode/rawMode/standAlone all set properly before the first call to needsLock.
    // The reader must be closed so that the angel process does not have a reader open.
    // There is no need to close a potential UDP socket, since that doesn't get opened in preRun just yet.
    skipPipes = true;
    if (!preRun()){return false;}
    skipPipes = false;
    reader.close();
    return true;
  }

  /// Live Setup of TS Input
  bool InputTS::preRun(){
    std::string const inCfg = config->getString("input");
    udpMode = false;
    rawMode = config->getBool("raw");
    if (rawMode){INFO_MSG("Entering raw mode");}

    // UDP input (tsudp://[host:]port[/iface[,iface[,...]]])
    if (inCfg.substr(0, 8) == "tsudp://"){
      standAlone = false;
      udpMode = true;
      return true;
    }
    // streamed standard input
    if (inCfg == "-"){
      standAlone = false;
      sourceWaits = true;
      if (skipPipes){return true;}
      reader.open(0);
      return reader;
    }
    //file descriptor input
    if (inCfg.substr(0, 5) == "fd://"){
      standAlone = false;
      sourceWaits = true;
      if (skipPipes){return true;}
      int fd = atoi(inCfg.c_str() + 5);
      INFO_MSG("Opening file descriptor %s (%d)", HTTP::logTarget(inCfg).c_str(), fd);
      reader.open(fd);
      return reader;
    }
    // ts-exec: input, and an srt:// source read through srt-live-transmit
    if (inCfg.substr(0, 8) == "ts-exec:" || srtCommand.size()) {
      standAlone = false;
      // srt-live-transmit receives over UDP: whatever it cannot write to a full pipe, SRT drops.
      sourceWaits = srtCommand.empty();
      if (skipPipes){return true;}
      std::deque<std::string> args = srtCommand;
      if (args.size() && !pinSrtSource(srtCommand[1], args[1])) {
        Util::logExitReason(ER_READ_START_FAILURE, "no address of SRT source %s is allowed for this source",
                            HTTP::logTarget(srtCommand[1]).c_str());
        return false;
      }
      if (!args.size()) {
        Util::shellSplit(inCfg.substr(8), args);
        inputProgram = args.size() ? args[0] : "";
        if (!Util::Procs::prepareConfigured(args)) {
          Util::logExitReason(ER_EXEC_FAILURE, "this command is not allowed as a source");
          return false;
        }
      } else {
        inputProgram = args[0];
      }

      int fin = -1, fout = -1, ferr = -1;
      inputProcess = Util::Procs::StartPiped(args, &fin, &fout, &ferr);
      if (inputProcess) { inputErrors.start(ferr); }
      INFO_MSG("Reading from process %d: %s", inputProcess, srtCommand.size() ? "srt-live-transmit" : inCfg.substr(8).c_str());
      reader.open(fout);
      return reader;
    }
    // streamed file, usually a named pipe
    if (inCfg.substr(0, 9) == "stream://"){
      standAlone = false;
      sourceWaits = true;
      FILE *inFile = fopen(inCfg.c_str() + 9, "r");
      if (!inFile){
        Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed", HTTP::logTarget(inCfg).c_str());
        return false;
      }
      reader.open(fileno(inFile));
      return true;
    }
    //Anything else, read through URIReader
    HTTP::URL url = HTTP::localURIResolver().link(inCfg);
    if (url.protocol == "http-ts"){url.protocol = "http";}
    if (url.protocol == "https-ts"){url.protocol = "https";}
    reader.open(url);
    standAlone = reader.isSeekable();
    // A live source read this way comes over a TCP connection (HTTP) or from a pipe.
    sourceWaits = !standAlone;
    sourceHoldLimited = sourceWaits && !url.isLocalPath();
    if (!reader){
      Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed", HTTP::logTarget(inCfg).c_str());
      return false;
    }
    return true;
  }

  void InputTS::dataCallback(const char *ptr, size_t size){
    noteBootActivity();
    if (standAlone){
      unitStartSeen |= assembler.assemble(tsStream, ptr, size, true, readPos);
    }else{
      liveReadBuffer.append(ptr, size);
    }
    readPos += size;
  }
  size_t InputTS::getDataCallbackPos() const{
    return readPos;
  }

  bool InputTS::needHeader(){
    if (!standAlone){return false;}
    return Input::needHeader() || M.inputLocalVars["ts_input_version"].asInt() != TS_INDEX_VERSION;
  }

  /// Reads headers from a TS stream, and saves them into metadata
  /// It works by going through the entire TS stream, and every time
  /// It encounters a new PES start, it writes the currently found PES data
  /// for a specific track to metadata. After the entire stream has been read,
  /// it writes the remaining metadata.
  bool InputTS::readHeader(){
    if (!reader){
      Util::logExitReason(ER_READ_START_FAILURE, "Reading header for '%s' failed: Could not open input stream",
                          HTTP::logTarget(config->getString("input")).c_str());
      return false;
    }
    meta.reInit(isSingular() ? streamName : "");
    TS::Packet packet; // to analyse and extract data
    DTSC::Packet headerPack;

    while (!reader.isEOF()){
      uint64_t prePos = readPos;
      reader.readSome(assembler.packetSize(), *this);
      if (readPos == prePos){Util::sleep(50);}
      if (unitStartSeen){
        unitStartSeen = false;
        while (tsStream.hasPacketOnEachTrack()){
          tsStream.getEarliestPacket(headerPack);
          size_t pid = headerPack.getTrackId();
          size_t idx = M.trackIDToIndex(pid, getpid());
          if (idx == INVALID_TRACK_ID || !M.getCodec(idx).size()){
            tsStream.initializeMetadata(meta, pid);
            idx = M.trackIDToIndex(pid, getpid());
          }
          char *data;
          size_t dataLen;
          headerPack.getString("data", data, dataLen);
          meta.update(headerPack.getTime(), headerPack.getInt("offset"), idx, dataLen,
                      headerPack.getInt("bpos"), headerPack.getFlag("keyframe"), headerPack.getDataLen());
        }
        //Set progress counter
        if (streamStatus && streamStatus.len > 1 && reader.getSize()){
          streamStatus.mapped[1] = (255 * readPos) / reader.getSize();
        }
      }
    }
    assembler.assemble(tsStream, "", 0, true, readPos);
    tsStream.finish();
    INFO_MSG("Reached %s at %" PRIu64 " bytes", reader.isEOF() ? "EOF" : "error", readPos);
    while (tsStream.hasPacket()){
      tsStream.getEarliestPacket(headerPack);
      size_t pid = headerPack.getTrackId();
      size_t idx = M.trackIDToIndex(pid, getpid());
      if (idx == INVALID_TRACK_ID || !M.getCodec(idx).size()){
        tsStream.initializeMetadata(meta, pid);
        idx = M.trackIDToIndex(pid, getpid());
      }
      char *data;
      size_t dataLen;
      headerPack.getString("data", data, dataLen);
      meta.update(headerPack.getTime(), headerPack.getInt("offset"), idx, dataLen,
                  headerPack.getInt("bpos"), headerPack.getFlag("keyframe"), headerPack.getDataLen());
    }
    meta.inputLocalVars["ts_input_version"] = TS_INDEX_VERSION;
    return true;
  }

  /// Gets the next packet that is to be sent
  /// At the moment, the logic of sending the last packet that was finished has been implemented,
  /// but the seeking and finding data is not yet ready.
  ///\todo Finish the implementation
  void InputTS::getNext(size_t idx){
    size_t pid = (idx == INVALID_TRACK_ID ? 0 : M.getID(idx));
    INSANE_MSG("Getting next on track %zu", idx);
    thisPacket.null();
    bool hasPacket = (idx == INVALID_TRACK_ID ? tsStream.hasPacket() : tsStream.hasPacket(pid));
    while (!hasPacket && !reader.isEOF() &&
           (inputProcess == 0 || Util::Procs::childRunning(inputProcess)) && config->is_active){
      uint64_t prePos = readPos;
      reader.readSome(assembler.packetSize(), *this);
      if (readPos == prePos){Util::sleep(50);}
      if (unitStartSeen){
        unitStartSeen = false;
        hasPacket = (idx == INVALID_TRACK_ID ? tsStream.hasPacket() : tsStream.hasPacket(pid));
      }
    }
    if (reader.isEOF()){
      if (!isFinished){
        assembler.assemble(tsStream, "", 0, true, readPos);
        tsStream.finish();
        isFinished = true;
      }
      hasPacket = (idx == INVALID_TRACK_ID ? tsStream.hasPacket() : tsStream.hasPacket(pid));
    }
    if (!hasPacket){return;}
    if (idx == INVALID_TRACK_ID){
      if (tsStream.hasPacket()){tsStream.getEarliestPacket(thisPacket);}
    }else{
      if (tsStream.hasPacket(pid)){tsStream.getPacket(pid, thisPacket);}
    }

    if (!thisPacket){
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Could not getNext TS packet!");
      return;
    }
    tsStream.initializeMetadata(meta);
    thisIdx = M.trackIDToIndex(thisPacket.getTrackId(), getpid());
    thisTime = thisPacket.getTime();
    if (thisIdx == INVALID_TRACK_ID){getNext(idx);}
  }

  /// Guarantees the PMT is read and we know about all tracks.
  void InputTS::postHeader(){
    if (!standAlone){return;}
    tsStream.clear();
    assembler.clear();
    reader.seek(0);
    readPos = reader.getPos();

    while (!tsStream.hasPacketOnEachTrack()){
      uint64_t prePos = readPos;
      reader.readSome(assembler.packetSize(), *this);
      if (reader.isEOF()) {
        assembler.assemble(tsStream, "", 0, true, readPos);
        tsStream.finish();
        break;
      }
      if (readPos == prePos) { Util::sleep(50); }
    }
  }

  /// Seeks to a specific time
  void InputTS::seek(uint64_t seekTime, size_t idx){
    uint64_t seekPos = 0xFFFFFFFFull;
    if (idx != INVALID_TRACK_ID){
      uint32_t keyNum = M.getKeyNumForTime(idx, seekTime);
      DTSC::Keys keys(M.keys(idx));
      seekPos = keys.getBpos(keyNum);
    }else{
      std::set<size_t> tracks = M.getValidTracks();
      for (std::set<size_t>::iterator it = tracks.begin(); it != tracks.end(); it++){
        uint32_t keyNum = M.getKeyNumForTime(*it, seekTime);
        DTSC::Keys keys(M.keys(*it));
        uint64_t thisBPos = keys.getBpos(keyNum);
        if (thisBPos < seekPos){seekPos = thisBPos;}
      }
    }
    isFinished = false;
    tsStream.partialClear();
    assembler.clear();
    reader.seek(assembler.packetBoundary(seekPos));
    readPos = reader.getPos();
  }

  bool InputTS::openStreamSource(){
    //Non-UDP mode inputs were already opened in preRun()
    if (!udpMode){return reader;}
    HTTP::URL input_url(config->getString("input"));
    udpCon.setBlocking(false);
    // The port comes from the source, so it must not take the datagrams of another program.
    udpCon.setPortExclusive(true);
    udpCon.bind(input_url.getPort(), input_url.host, input_url.path);
    // This line assures memory for destination address is allocated, so we can fill it during receive later
    udpCon.allocateDestination();
    return (udpCon.getSock() != -1);
  }

  /// The track threads parse and buffer what the main loop read only on their next pass, up to
  /// 100 ms later, so at the speed a pipe writer catches up at the buffered time trails the read one
  /// by seconds. While the thread of a track still has a whole PES to buffer, the newest PES the
  /// main loop read for it counts, shifted as the threads shift its packets. Once it buffered all
  /// it can, only what it buffered counts: a timestamp jump it has yet to compensate cannot hold
  /// the input while it waits for the next PES to complete the jumped one.
  uint64_t InputTS::feedTrackReadMs(size_t track) {
    const uint64_t bufferedMs = Input::feedTrackReadMs(track);
    const size_t tid = M.getID(track);
    if (!liveStream.hasPacket(tid)) { return bufferedMs; }
    const int64_t readMs = (int64_t)liveStream.newestAddedMs(tid) + timeStampOffset;
    return readMs > 0 && (uint64_t)readMs > bufferedMs ? (uint64_t)readMs : bufferedMs;
  }

  void InputTS::streamMainLoop(){
    Comms::Connections statComm;
    uint64_t startTime = Util::bootSecs();
    uint64_t noDataSince = Util::bootSecs();
    bool gettingData = false;
    bool hasStarted = false;
    cfgPointer = config;
    globalStreamName = streamName;
    unsigned long long threadCheckTimer = Util::bootSecs();
    bool wasHeld = false;
    // The buffer of a process-controlled stream takes the moment no source is connected to it any
    // more for the end of the source, and lets its processes finish then. A track thread stops
    // after THREAD_TIMEOUT without data, and a source that is only silent comes back on a new one,
    // so this loop stays connected as the source of each track the input registered for as long as
    // it reads the source.
    std::map<size_t, Comms::Users> sourceHolds;
    bool holdSourceTracks = false;
    if (!rawMode) {
      const std::string baseName = streamName.substr(0, streamName.find_first_of("+ "));
      char confPage[NAME_BUFFER_SIZE];
      snprintf(confPage, NAME_BUFFER_SIZE, SHM_STREAM_CONF, baseName.c_str());
      Util::DTSCShmReader configuration(confPage);
      holdSourceTracks = configuration.getScan().getMember("process_controlled_realtime").asBool();
    }
    while (config->is_active){
      bool held = false;
      if (sourceWaits) {
        std::lock_guard<std::mutex> guard(threadClaimMutex);
        held = sourceHeldByFeedPause();
        // The packets read after a hold arrive late by its length; the track threads buffer under
        // this lock, so the jitter measurement restarts before any of them.
        if (wasHeld && !held) { meta.restartJitter(); }
        // Where a hold starts, what was read and what was buffered of each source track show how far
        // the read ran ahead of the buffer when it stopped.
        if (held && !wasHeld) {
          for (const size_t track : M.getMySourceTracks(getpid())) {
            INFO_MSG("Holding the source: track %zu read up to %" PRIu64 "ms, buffered up to %" PRIu64 "ms, %" PRIu64 " bytes read",
                     track, feedTrackReadMs(track), M.getLastms(track), readPos);
          }
        }
        wasHeld = held;
        if (held) {
          // The track threads have nothing to parse until the source is read again; a held source is
          // not a source that went quiet.
          for (std::map<size_t, uint64_t>::iterator it = threadTimer.begin(); it != threadTimer.end(); ++it) {
            it->second = Util::bootSecs();
          }
        }
      }
      // The track threads buffer what this loop parsed. A source that waits is not read further while a
      // thread has more than PIPE_UNBUFFERED_MS of it left to buffer: a thread that fell behind
      // on a busy host would otherwise buffer seconds of source at once, and the readers of the
      // stream would see that as a jump instead of the pace the feed holds them to. While a feed
      // pause outlasts the hold of the source, the threads drop what they take instead, which
      // counts as handled: measured against what they buffered before, every read would wait for
      // the next pass of a thread, and the sender, left waiting on its full connection for seconds
      // at a time, would start the next hold with that much of its send timeout already gone.
      bool behind = false;
      if (sourceWaits && !held && M) {
        std::lock_guard<std::mutex> guard(threadClaimMutex);
        for (const size_t track : M.getMySourceTracks(getpid())) {
          if (!M.trackLoaded(track) || !M.trackValid(track)) { continue; }
          if (feedTrackReadMs(track) > feedTrackHandledMs(track) + PIPE_UNBUFFERED_MS) {
            behind = true;
            break;
          }
        }
        // A thread with nothing left waits for this loop, not for a source that went quiet.
        if (behind) {
          for (std::map<size_t, uint64_t>::iterator it = threadTimer.begin(); it != threadTimer.end(); ++it) {
            it->second = Util::bootSecs();
          }
        }
      }
      if (behind) {
        noDataSince = Util::bootSecs();
        Util::sleep(10);
      } else if (held) {
        if (!feedBufferRunning()) {
          config->is_active = false;
          Util::logExitReason(ER_SHM_LOST, "buffer gone while it paused the feed");
          return;
        }
        // The source stays unread while the feed is paused, so its writer waits on the full pipe or socket. The
        // pause is a flag on the stream state page that nothing signals, so it is polled at the
        // interval the realtime file input polls it at.
        noDataSince = Util::bootSecs();
        Util::sleep(10);
      } else if (!udpMode) {
        uint64_t prePos = readPos;
        reader.readSome(assembler.packetSize(), *this);
        if (readPos - prePos >= 1024 * 1024) {
          INFO_MSG("One read of the source brought %" PRIu64 " bytes", readPos - prePos);
        }
        if (readPos == prePos){
          Util::sleep(50);
        }else{
          while (liveReadBuffer.size() >= 188){
            while (liveReadBuffer[0] != 0x47 && liveReadBuffer.size() >= 188){
              liveReadBuffer.shift(1);
            }
            if (liveReadBuffer.size() >= 188 && liveReadBuffer[0] == 0x47){
              if (!gettingData){
                INFO_MSG("Now receiving data...");
                gettingData = true;
              }
              if (rawMode){
                keepAlive();
                if (liveReadBuffer.size() >= 1316 && (lastRawPacket == 0 || lastRawPacket != Util::bootMS())){
                  if (rawIdx == INVALID_TRACK_ID){
                    rawIdx = meta.addTrack();
                    meta.setType(rawIdx, "meta");
                    meta.setCodec(rawIdx, "rawts");
                    meta.setID(rawIdx, 1);
                    userSelect[rawIdx].reload(streamName, rawIdx, COMM_STATUS_ACTSOURCEDNT);
                  }
                  uint64_t packetTime = Util::bootMS();
                  uint64_t packetLen = (liveReadBuffer.size() / 188) * 188;
                  thisPacket.genericFill(packetTime, 0, 1, liveReadBuffer, packetLen, 0, 0);
                  bufferLivePacket(thisPacket);
                  lastRawPacket = packetTime;
                  liveReadBuffer.shift(packetLen);
                }
              }else {
                size_t shiftAmount = 0;
                for (size_t offset = 0; liveReadBuffer.size() >= offset + 188; offset += 188){
                  tsBuf.FromPointer(liveReadBuffer + offset);
                  liveStream.add(tsBuf);
                  if (!liveStream.isDataTrack(tsBuf.getPID())){liveStream.parse(tsBuf.getPID());}
                  shiftAmount += 188;
                }
                liveReadBuffer.shift(shiftAmount);
              }
            }
          }
          noDataSince = Util::bootSecs();
        }
        if (!reader){
          if (inputProcess) { Util::Procs::logSourceExit(inputProcess, inputProgram, &inputErrors); }
          // The last PES of each track ends only with the input. finish() completes one PES per
          // track, so the track threads first take every PES a later one completed, then the last
          // one, and buffer all of it before they stop with the input.
          const auto waitForTrackThreads = [&]() {
            while (true) {
              bool pending = false;
              {
                std::lock_guard<std::mutex> guard(threadClaimMutex);
                for (std::map<size_t, uint64_t>::iterator it = threadTimer.begin(); it != threadTimer.end(); ++it) {
                  if (liveStream.hasPacket(it->first)) { pending = true; }
                }
              }
              if (!pending) { return; }
              Util::sleep(10);
            }
          };
          waitForTrackThreads();
          liveStream.finish();
          waitForTrackThreads();
          config->is_active = false;
          Util::logExitReason(ER_CLEAN_EOF, "end of streamed input");
          return;
        }
      }else{
        bool received = false;
        while (udpCon.Receive()){
          readPos += udpCon.data.size();
          received = true;
          if (!gettingData){
            gettingData = true;
            INFO_MSG("Now receiving UDP data...");
          }
          if (rawMode){
            keepAlive();
            liveReadBuffer.append(udpCon.data, udpCon.data.size());
            if (liveReadBuffer.size() >= 1316 && (lastRawPacket == 0 || lastRawPacket != Util::bootMS())){
              if (rawIdx == INVALID_TRACK_ID){
                rawIdx = meta.addTrack();
                meta.setType(rawIdx, "meta");
                meta.setCodec(rawIdx, "rawts");
                meta.setID(rawIdx, 1);
                userSelect[rawIdx].reload(streamName, rawIdx, COMM_STATUS_ACTSOURCEDNT);
              }
              uint64_t packetTime = Util::bootMS();
              thisPacket.genericFill(packetTime, 0, 1, liveReadBuffer, liveReadBuffer.size(), 0, 0);
              bufferLivePacket(thisPacket);
              lastRawPacket = packetTime;
              liveReadBuffer.truncate(0);
            }
          }else{
            assembler.assemble(liveStream, udpCon.data, udpCon.data.size());
          }
        }
        if (!received){
          Util::sleep(100);
        }else{
          noDataSince = Util::bootSecs();
        }
      }
      if (gettingData && Util::bootSecs() - noDataSince > 1){
        gettingData = false;
        INFO_MSG("No longer receiving data.");
      }
      // Check for and spawn threads here.
      if (Util::bootSecs() - threadCheckTimer > 1){
        if (!statComm && gettingData){
          // Connect to stats for INPUT detection
          statComm.reload(streamName, getConnectedBinHost(), JSON::Value(getpid()).asString(), "INPUT:" + capa["name"].asStringRef(), "");
        }
        if (statComm){
          if (statComm.getStatus() & COMM_STATUS_REQDISCONNECT){
            config->is_active = false;
            Util::logExitReason(ER_CLEAN_CONTROLLER_REQ, "received shutdown request from controller");
            return;
          }
          uint64_t now = Util::bootSecs();
          statComm.setNow(now);
          statComm.setStream(streamName);
          statComm.setConnector("INPUT:" + capa["name"].asStringRef());
          statComm.setUp(0);
          statComm.setDown(readPos);
          statComm.setTime(now - startTime);
          statComm.setLastSecond(0);
        }

        std::set<size_t> activeTracks = liveStream.getActiveTracks();
        if (!rawMode){
          std::lock_guard<std::mutex> guard(threadClaimMutex);
          if (hasStarted && !threadTimer.size()){
            if (!isAlwaysOn()){
              config->is_active = false;
              Util::logExitReason(ER_CLEAN_INACTIVE, "no active threads and we had input in the past");
              return;
            }else{
              liveStream.clear();
              hasStarted = false;
            }
          }
          for (std::set<size_t>::iterator it = activeTracks.begin(); it != activeTracks.end(); it++){
            if (!liveStream.isDataTrack(*it)){continue;}
            if (threadTimer.count(*it) && ((Util::bootSecs() - threadTimer[*it]) > (2 * THREAD_TIMEOUT))){
              WARN_MSG("Thread for track %zu timed out %" PRIu64
                       " seconds ago without a clean shutdown.",
                       *it, Util::bootSecs() - threadTimer[*it]);
              threadTimer.erase(*it);
            }
            if (!hasStarted){hasStarted = true;}
            if (!threadTimer.count(*it)){

              // Add to list of unclaimed threads
              claimableThreads.insert(*it);

              // Spawn thread here.
              std::thread thisThread(parseThread, this);
              thisThread.detach();
            }
          }
          if (holdSourceTracks && meta) {
            for (const size_t idx : meta.getMySourceTracks(getpid())) {
              if (!sourceHolds.count(idx)) { sourceHolds[idx].reload(streamName, idx, COMM_STATUS_ACTSOURCEDNT); }
            }
            for (std::map<size_t, Comms::Users>::iterator it = sourceHolds.begin(); it != sourceHolds.end(); ++it) {
              if (it->second.getStatus() & COMM_STATUS_REQDISCONNECT) {
                config->is_active = false;
                Util::logExitReason(ER_CLEAN_LIVE_BUFFER_REQ, "buffer requested shutdown");
                return;
              }
            }
          }
        }
        threadCheckTimer = Util::bootSecs();
      }
      if (Util::bootSecs() - noDataSince > 20){
        if (!isAlwaysOn()){
          config->is_active = false;
          Util::logExitReason(ER_CLEAN_INACTIVE, "no packets received for 20 seconds");
          return;
        }else{
          noDataSince = Util::bootSecs();
        }
      }
    }
  }

  void InputTS::finish(){
    if (standAlone){
      Input::finish();
      return;
    }
    int threadCount = 0;
    do{
      {
        std::lock_guard<std::mutex> guard(threadClaimMutex);
        threadCount = threadTimer.size();
      }
      if (threadCount){Util::sleep(100);}
    }while (threadCount);
  }


}// namespace Mist
