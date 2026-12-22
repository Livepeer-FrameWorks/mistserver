#include "process_av.h"

#include "../../lib/av_codec_map.h"
#include "../input/input.h"
#include "../output/output.h"
#include "process.hpp"
#include "process_av_acceleration.h"
#include "process_av_audio.h"
#include "process_av_bitrate.h"
#include "process_av_decoder_policy.h"
#include "process_av_geometry.h"
#include "process_av_hardware.h"
#include "process_av_progress.h"
#include "process_av_rotation.h"
#include "process_av_videotoolbox.h"
#include "process_outputs.h"
#include "reader_keepalive.h"
#include "source_mask.h"

#include <mist/h264.h>
#include <mist/mp4_generic.h>
#include <mist/nal.h>
#include <mist/proc_stats.h>
#include <mist/procs.h>
#include <mist/shared_memory.h>
#include <mist/triggers.h>
#include <mist/util.h>

#include <algorithm>
#include <condition_variable>
#include <cstdarg> //for libav log handling
#include <cstring>
#include <exception>
#include <mutex>
#include <ostream>
#include <sys/stat.h> //for stat
#include <sys/types.h> //for stat
#include <thread>
#include <unistd.h> //for stat

// libav headers
extern "C" {
  #include "libavcodec/avcodec.h"
  #include "libavcodec/version.h"
  #include "libavutil/audio_fifo.h" ///< Audio resample buffer
  #include "libavutil/avutil.h"
  #include "libavutil/channel_layout.h" ///< Audio channels <> Speaker layouts
  #include "libavutil/imgutils.h" ///< Video frame operations
  #include "libavutil/pixdesc.h"
  #include "libswresample/swresample.h" ///< Audio resampling libs
  #include "libswscale/swscale.h" ///< Video scaling & converting pixel format
  // #include <libavfilter/buffersink.h>
  // #include <libavfilter/buffersrc.h>
}

#define printError(preamble, code)                   \
  {                                                  \
    char err[128];                                   \
    av_strerror(code, err, sizeof(err));             \
    ERROR_MSG("%s: `%s` (%i)", preamble, err, code); \
  }

bool allowHW = true;
bool allowSW = true;
bool autoUpdateFps = false;

Util::Config co;
Util::Config conf;
const AVCodec *codec_out = 0, *codec_in = 0;      ///< Decoding/encoding codecs for libav
bool skipPacket = false;
AVPacket* packet_out;                             ///< Buffer for encoded audio/video packets
AVFrame *frameConverted = 0;                      ///< Buffer for encoded audio/video frames
std::atomic<uint64_t> videoEncoderGeneration(0);
AVFrame *frameInHW = 0;                           ///< Buffer for frames when encoding hardware accelerated
AVFrame *frameDecodeHW = 0;                       ///< Buffer for frames when decoding hardware accelerated
AVAudioFifo *audioBuffer = 0;                     ///< Buffer for encoded audio samples
AVCodecContext *context_out = 0, *context_in = 0; ///< Decoding/encoding contexts
std::deque<uint64_t> frameTimes;                  ///< Frame timestamps
bool frameReady = false;
std::mutex avMutex;                       ///< Lock for reading/writing frameTimes/frameReady
std::condition_variable avCV; ///< Condition variable for reading/writing frameTimes/frameReady
int av_logLevel = AV_LOG_WARNING;
char * scaler = (char*)"None";
uint64_t resumeFrom = 0;
size_t sourceTrackIdx = INVALID_TRACK_ID;

//Stat related stuff
JSON::Value pStat;
JSON::Value & pData = pStat["proc_status_update"]["status"];
std::mutex statsMutex;

uint64_t statSinkMs = 0;
uint64_t statSourceMs = 0;
Mist::AVMediaProgress sourceProgress;
Mist::AVMediaProgress sinkProgress;
int64_t bootMsOffset = 0;
uint64_t inFpks = 0;                              ///< Framerate to set to the output video track
uint64_t outAudioRate = 0;                        ///< Audio sampling rate to set to the output
uint64_t outAudioChannels = 0;                    ///< Audio channel count to set to the output
uint32_t rawVideoWidth = 0, rawVideoHeight = 0; ///< Raw packet geometry, handed off under avMutex
uint64_t outAudioDepth = 0;                       ///< Audio bit depth to set to the output
std::string codecIn, codecOut;                    ///< If not raw pixels: names of encoding/decoding codecs
bool isVideo = true;                              ///< Transcoding in video or audio mode
bool hwEncodeActive = false; ///< True when video encode negotiated to a HW backend
uint64_t totalDecode = 0;
uint64_t totalSinkSleep = 0;
uint64_t totalTransform = 0;
uint64_t totalEncode = 0;
uint64_t totalSourceSleep = 0;
IPC::sharedPage procStatsPage;
ProcExitState procExit;

uint8_t sinkCommState = COMM_STATUS_ACTSOURCEDNT;

// Virtual segment trigger timing
uint64_t lastTriggerTime = 0;
uint64_t processStartTime = 0;

// Byte tracking for trigger
uint64_t totalInputBytes = 0;
uint64_t totalOutputBytes = 0;

// Previous values for delta calculation
uint64_t prevInputFrameCount = 0;
uint64_t prevOutputFrameCount = 0;
uint64_t prevInputBytes = 0;
uint64_t prevOutputBytes = 0;
uint64_t prevSourceProgress = 0;
uint64_t prevSinkProgress = 0;

char *inputFrameCount = 0;                        ///< Stats: frames/samples ingested
char *outputFrameCount = 0;                       ///< Stats: frames/samples outputted
Util::ResizeablePointer ptr;                      ///< Buffer for raw pixels / audio samples

// Forward declaration for virtual segment trigger
void fireVirtualSegmentTrigger(bool isFinal);

namespace Mist{

  /// The validity mask of the output track: the configured target_mask, or by default visible to
  /// viewers and to other processes for raw pixel and PCM output, and to viewers and pushes for
  /// encoded output.
  static uint8_t outputTrackMask() {
    if (opt.isMember("target_mask") && !opt["target_mask"].isNull() && opt["target_mask"].asString() != "") {
      return opt["target_mask"].asInt();
    }
    if (codecOut == "UYVY" || codecOut == "YUYV" || codecOut == "I420" || codecOut == "PCM" || codecOut == "NV12") {
      return TRACK_VALID_EXT_HUMAN | TRACK_VALID_INT_PROCESS;
    }
    return TRACK_VALID_EXT_HUMAN | TRACK_VALID_EXT_PUSH;
  }

  /// The output track as far as the configuration describes it.
  static DTSC::TrackMetadata outputTrackBase() {
    DTSC::TrackMetadata trkDta;
    trkDta.type = isVideo ? "video" : "audio";
    trkDta.output = trkDta.type;
    trkDta.codec = codecOut;
    trkDta.id = 1;
    return trkDta;
  }

  class ProcessSink : public Input{
  private:
    size_t trkIdx;
    Util::ResizeablePointer ppsInfo;
    Util::ResizeablePointer spsInfo;
    bool videoInitDirty = false;
    uint64_t encoderGeneration = 0;

  public:
    ProcessSink(Util::Config *cfg) : Input(cfg){
      trkIdx = INVALID_TRACK_ID;
      capa["name"] = "AV";
      streamName = opt["sink"].asString();
      if (!streamName.size()){streamName = opt["source"].asString();}
      Util::streamVariables(streamName, opt["source"].asString());
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        pStat["proc_status_update"]["sink"] = streamName;
        pStat["proc_status_update"]["source"] = opt["source"];
        if (streamName != opt["source"].asStringRef()) { sinkCommState = COMM_STATUS_ACTIVE | COMM_STATUS_SOURCE; }
      }
      Util::setStreamName(opt["source"].asString() + "→" + streamName);
      DTSC::trackValidDefault = outputTrackMask();
    };

    void parseH264(bool isKey){
      // Get buffer pointers
      const char* bufIt = (char*)packet_out->data;
      uint64_t bufSize = packet_out->size;
      const char *nextPtr;
      const char *pesEnd = (char*)packet_out->data + bufSize;
      uint32_t nalSize = 0;

      // Parse H264-specific data
      nextPtr = nalu::scanAnnexB(bufIt, bufSize);
      if (!nextPtr){
        WARN_MSG("Unable to find AnnexB data in the H264 buffer");
        return;
      }
      thisPacket.null();
      while (nextPtr < pesEnd){
        if (!nextPtr){nextPtr = pesEnd;}
        // Calculate size of NAL unit, removing null bytes from the end
        nalSize = nalu::nalEndPosition(bufIt, nextPtr - bufIt) - bufIt;
        if (nalSize){
          // If we don't have a packet yet, init an empty packet
          if (!thisPacket){
            thisPacket.genericFill(thisTime, 0, 1, 0, 0, 0, isKey);
          }
          // Set PPS/SPS info
          uint8_t typeNal = bufIt[0] & 0x1F;
          if (typeNal == 0x07){
            const std::string value(bufIt, nextPtr - bufIt);
            videoInitDirty = videoInitDirty || std::string(spsInfo, spsInfo.size()) != value;
            spsInfo.assign(value);
          } else if (typeNal == 0x08){
            const std::string value(bufIt, nextPtr - bufIt);
            videoInitDirty = videoInitDirty || std::string(ppsInfo, ppsInfo.size()) != value;
            ppsInfo.assign(value);
          }
          thisPacket.appendNal(bufIt, nalSize);
        }
        if (((nextPtr - bufIt) + 3) >= bufSize){break;}// end of the line
        bufSize -= ((nextPtr - bufIt) + 3); // decrease the total size
        bufIt = nextPtr + 3;
        nextPtr = nalu::scanAnnexB(bufIt, bufSize);
      }
    }

    void parseAV1(bool isKey){
      thisPacket.null();
      // Get buffer pointers
      const char* bufIt = (char*)packet_out->data;
      uint64_t bufSize = packet_out->size;
      thisPacket.genericFill(thisTime, 0, 1, bufIt, bufSize, 0, isKey);
    }

    void parseJPEG(){
      thisPacket.null();
      // Get buffer pointers
      const char* bufIt = (char*)packet_out->data;
      uint64_t bufSize = packet_out->size;
      thisPacket.genericFill(thisTime, 0, 1, bufIt, bufSize, 0, 1);
    }

    /// \brief Outputs buffer as video
    void bufferVideo(){
      // Read from encoded buffers if we have a target codec
      if (codec_out){
        bool isKey = packet_out->flags & AV_PKT_FLAG_KEY;
        if (isKey){
          MEDIUM_MSG("Buffering %iB keyframe @%" PRIu64 "ms", packet_out->size, thisTime);
        }else{
          VERYHIGH_MSG("Buffering %iB packet @%" PRIu64 "ms", packet_out->size, thisTime);
        }

        if (codecOut == "AV1"){
          parseAV1(isKey);
        }else if (codecOut == "H264"){
          parseH264(isKey);
        }else if (codecOut == "JPEG"){
          parseJPEG();
        }

        if (!thisPacket){return;}
        // Now that we have SPS and PPS info, init the video track
        setVideoInit();
        if (trkIdx == INVALID_TRACK_ID){return;}
        if (resumeFrom && thisTime <= resumeFrom) { return; }
        thisIdx = trkIdx;
        bufferLivePacket(thisPacket);
        totalOutputBytes += packet_out->size;
      }else{
        // Read from raw buffers if we have no target codec
        if (ptr.size()){
          VERYHIGH_MSG("Reading raw frame %" PRIu64 " of %zu bytes", (uint64_t)outputFrameCount, ptr.size());
          // Init video track
          setVideoInit();
          if (trkIdx == INVALID_TRACK_ID){return;}
          if (resumeFrom && thisTime <= resumeFrom) { return; }
          thisIdx = trkIdx;
          bufferLivePacket(thisTime, 0, thisIdx, ptr, ptr.size(), 0, true);
          totalOutputBytes += ptr.size();
        }
      }
      if (autoUpdateFps && trkIdx != INVALID_TRACK_ID) {
        if (inFpks != M.getFpks(trkIdx)) { meta.setFpks(trkIdx, inFpks); }
      }
    }

    /// \brief Outputs buffer as audio
    void bufferAudio(){
      // Init audio track
      setAudioInit();
      if (trkIdx == INVALID_TRACK_ID) { return; }
      VERYHIGH_MSG("Buffering %iB audio packet @%" PRIu64 "ms", packet_out->size, thisTime);
      // The init belongs to the output track. thisIdx is not that track until the
      // first packet is buffered, and may name a source track a republish removed.
      if (context_out->extradata_size && !M.getInit(trkIdx).size()) {
        meta.setInit(trkIdx, (char *)context_out->extradata, context_out->extradata_size);
      }
      // Get pointers to buffer
      const char* ptr = (char*)packet_out->data;
      uint64_t ptrSize = packet_out->size;
      // Buffer packet
      if (resumeFrom && thisTime <= resumeFrom) { return; }
      thisIdx = trkIdx;
      bufferLivePacket(thisTime, 0, thisIdx, ptr, ptrSize, 0, true);
      totalOutputBytes += ptrSize;
    }

    void streamMainLoop(){
      uint64_t statTimer = 0;
      uint64_t startTime = Util::bootSecs();
      Comms::Connections statComm;
      while (config->is_active){
        // Get current frame time
        {
          uint64_t sleepTime = Util::getMicros();
          // Wait for frame/samples to become available
          std::unique_lock<std::mutex> lk(avMutex);
          avCV.wait(lk,[](){return frameReady || !config->is_active;});
          totalSinkSleep += Util::getMicros(sleepTime);
          if (!config->is_active) {
            Util::logExitReason(ER_CLEAN_EOF, "source thread finished");
            return;
          }
          thisTime = frameTimes.front();
          frameTimes.pop_front();
          sinkProgress.observe(thisTime);
          if (thisTime >= statSinkMs){statSinkMs = thisTime;}
          if (meta && meta.getBootMsOffset() != bootMsOffset){meta.setBootMsOffset(bootMsOffset);}

          if (!skipPacket) {
            // Output current video/audio buffers
            if (isVideo) {
              bufferVideo();
            } else {
              bufferAudio();
            }
          } else {
            if (trkIdx != INVALID_TRACK_ID) { meta.setNowms(trkIdx, thisTime); }
          }

          // Notify input that we require another frame
          frameReady = false;
        }
        avCV.notify_all();

        if (!userSelect.count(thisIdx)) { userSelect[thisIdx].reload(streamName, thisIdx, sinkCommState); }
        if (userSelect[thisIdx].getStatus() & COMM_STATUS_REQDISCONNECT){
          Util::logExitReason(ER_CLEAN_LIVE_BUFFER_REQ, "buffer requested shutdown");
          break;
        }
        if (isSingular() && !bufferActive()){
          Util::logExitReason(ER_SHM_LOST, "Buffer shut down");
          return;
        }

        if (Util::bootSecs() - statTimer > 1){
          // Connect to stats for INPUT detection
          if (!statComm && !getenv("NOSESS")) {
            statComm.reload(streamName, getConnectedBinHost(), JSON::Value(getpid()).asString(),
                            "INPUT:" + capa["name"].asStringRef(), "");
          }
          if (statComm){
            if (!statComm){
              config->is_active = false;
              Util::logExitReason(ER_CLEAN_CONTROLLER_REQ, "received shutdown request from controller");
              return;
            }
            uint64_t now = Util::bootSecs();
            statComm.setNow(now);
            statComm.setStream(streamName);
            statComm.setTime(now - startTime);
            statComm.setLastSecond(0);
            connStats(statComm);
          }

          statTimer = Util::bootSecs();
          {
            std::lock_guard<std::mutex> guard(statsMutex);
            if (pData["sink_tracks"].size() != userSelect.size()){
              pData["sink_tracks"].null();
              for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
                pData["sink_tracks"].append((uint64_t)it->first);
              }
            }
          }
        }
      }
      // The source thread can end while this thread is between frames.
      Util::logExitReason(ER_CLEAN_EOF, "source thread finished");
    }

    /// \brief Sets init data based on the last loaded SPS and PPS data
    void setVideoInit(){
      const uint64_t generation = videoEncoderGeneration.load();
      if (trkIdx != INVALID_TRACK_ID && !videoInitDirty && encoderGeneration == generation) { return; }
      encoderGeneration = generation;
      // We're encoding to a target codec
      DTSC::TrackMetadata trkDta = outputTrackBase();
      // The source can already be resetting its next frame while this packet is buffered.
      trkDta.width = context_out ? context_out->width : rawVideoWidth;
      trkDta.height = context_out ? context_out->height : rawVideoHeight;
      if (context_out && context_out->extradata && context_out->extradata_size) {
        trkDta.init.assign((char *)context_out->extradata, context_out->extradata_size);
      }
      if (opt.isMember("framerate") && opt["framerate"].asDouble()) {
        trkDta.fpks = opt["framerate"].asDouble() * 1000;
      } else {
        trkDta.fpks = inFpks;
        autoUpdateFps = true;
      }
      if (codec_out){
        if (codecOut == "JPEG") {
          trkDta.fpks = 0;
          autoUpdateFps = false;
          trkDta.init.clear();
        } else if (codecOut == "H264") {
          if (!spsInfo.size() || !ppsInfo.size()){return;}
          // First generate needed data
          h264::sequenceParameterSet sps(spsInfo, spsInfo.size());

          MP4::AVCC avccBox;
          avccBox.setVersion(1);
          avccBox.setProfile(spsInfo[1]);
          avccBox.setCompatibleProfiles(spsInfo[2]);
          avccBox.setLevel(spsInfo[3]);
          avccBox.setSPSCount(1);
          avccBox.setSPS(spsInfo, spsInfo.size());
          avccBox.setPPSCount(1);
          avccBox.setPPS(ppsInfo, ppsInfo.size());

          if (avccBox.payloadSize()) { trkDta.init.assign(avccBox.payload(), avccBox.payloadSize()); }
          trkDta.width = sps.chars.width;
          trkDta.height = sps.chars.height;
        }
      }

      if (trkIdx != INVALID_TRACK_ID) {
        meta.setInit(trkIdx, trkDta.init);
        meta.setWidth(trkIdx, trkDta.width);
        meta.setHeight(trkIdx, trkDta.height);
        videoInitDirty = false;
        return;
      }
      videoInitDirty = false;
      // Add a single track and init some metadata
      meta.reInit(streamName, false);
      size_t lineage = INVALID_TRACK_ID;
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        if (pStat["proc_status_update"]["sink"] == pStat["proc_status_update"]["source"]) { lineage = sourceTrackIdx; }
      }
      trkIdx = meta.addOrResumeTrack(trkDta, lineage);
      if (trkIdx == INVALID_TRACK_ID) {
        FAIL_MSG("Could not add track to metadata");
        return;
      }
      if (!userSelect.count(trkIdx)) { userSelect[trkIdx].reload(streamName, trkIdx, sinkCommState); }
      INFO_MSG("%s track index is %zu", trkDta.codec.c_str(), trkIdx);
      resumeFrom = M.getLastms(trkIdx);
    }

    void setAudioInit(){
      if (trkIdx != INVALID_TRACK_ID){return;}

      DTSC::TrackMetadata trkDta = outputTrackBase();
      trkDta.rate = outAudioRate;
      trkDta.channels = outAudioChannels;
      trkDta.size = outAudioDepth;
      // An encoder that exports its configuration on open has it now; one that only has it after
      // its first packet registers without it, and the first packet sets it on a new track.
      if (context_out && context_out->extradata && context_out->extradata_size) {
        trkDta.init.assign((char *)context_out->extradata, context_out->extradata_size);
      }

      // Add a single track and init some metadata
      meta.reInit(streamName, false);
      size_t lineage = INVALID_TRACK_ID;
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        if (pStat["proc_status_update"]["sink"] == pStat["proc_status_update"]["source"]) { lineage = sourceTrackIdx; }
      }
      trkIdx = meta.addOrResumeTrack(trkDta, lineage);
      if (trkIdx == INVALID_TRACK_ID) {
        FAIL_MSG("Could not add track to metadata");
        return;
      }
      if (!userSelect.count(trkIdx)) { userSelect[trkIdx].reload(streamName, trkIdx, sinkCommState); }
      INFO_MSG("%s track index is %zu", codecOut.c_str(), trkIdx);
      resumeFrom = M.getLastms(trkIdx);
    }

    bool checkArguments(){return true;}
    bool needHeader(){return false;}
    bool readHeader(){return true;}
    bool openStreamSource(){return true;}
    void parseStreamHeader(){}
    bool needsLock(){return false;}
    bool isSingular(){return false;}
    virtual bool publishesTracks(){return false;}
    void connStats(Comms::Connections &statComm){}
  };

  ProcessSink * sinkClass = 0;

  class ProcessSource : public Output{
  protected:
    inline virtual bool keepGoing(){return config->is_active;}
    void determineExitReason() override {
      // A signal on another thread can end the loop before doStats observes
      // the session flag. Its reason is thread-local, so read this connection.
      if (statComm && (statComm.getStatus() & COMM_STATUS_SESSSTOP)) {
        if (!strcmp(Util::mRExitReason, ER_CLEAN_SIGNAL) || !strcmp(Util::mRExitReason, ER_CLEAN_EOF)) {
          Util::exitReason[0] = 0;
        }
        Util::logExitReason(ER_CLEAN_CONTROLLER_REQ, "shutdown due to session end");
      } else if (Util::Config::stopRequested()) {
        Util::logExitReason(ER_CLEAN_SIGNAL, "process stopped");
      }
    }

  private:
    SwrContext *resampleContext; ///< Resample audio formats
    AudioInputFormat resampleInputFormat;
    enum AVPixelFormat pixelFormat;
    enum AVPixelFormat softFormat;
    enum AVPixelFormat softDecodeFormat;
    VideoTransform videoTransform;
    uint16_t sourceRotation{0};
    bool sourceMirror{false};
    bool warnedFrameOrientation{false};
    uint32_t rawOutputWidth{0}, rawOutputHeight{0};
    AVFrame *frame_RAW;     ///< Hold decoded frames/samples
    int64_t pts;
    int resampledSampleCount;
    AVBufferRef *hw_decode_ctx;
    uint64_t skippedFrames; //< Amount of frames since last JPEG image
    uint64_t lastSendNextEnd; //< End timestamp of the previous source-side processing call
    bool hardwareFormatDeclined{false};
    AVPixelFormat requestedDecodeFormat{AV_PIX_FMT_NONE};
    std::vector<HardwareCodecCandidate> decoderCandidates;
    size_t nextDecoderCandidate{0};
    std::vector<HardwareCodecCandidate> encoderCandidates;
    size_t nextEncoderCandidate{0};
    bool decoderProducedFrame{false};
    std::vector<AVPacket *> decoderReplay;
    size_t decoderReplayBytes = 0;
    bool replayingDecoder = false, replayFailed = false, haveReplayKey = false, waitingDecoderKey = false;
    bool publishedVideoFrame = false;
    uint64_t lastPublishedVideoTime = 0;
    void clearDecoderReplay() {
      for (AVPacket *packet : decoderReplay) { av_packet_free(&packet); }
      decoderReplay.clear();
      decoderReplayBytes = 0;
      haveReplayKey = false;
    }
    DecoderErrorStreak decoderErrors;
    AVPixelFormat loggedDecodeFormat{AV_PIX_FMT_NONE};
    bool decodedFrameTimestamped; //< The decoder supplied a presentation timestamp for the current frame
    bool decodedFrameTimeOriginSet; //< Whether the decoded presentation clock has been anchored to the Mist timeline
    int64_t decodedFrameTimeOrigin; //< First decoded presentation timestamp in decoder time-base units

    // Filter vars
//    AVFilterContext *buffersink_ctx;
//    AVFilterContext *buffersrc_ctx;
//    AVFilterGraph *filter_graph;

  public:
    bool isRecording(){return false;}

    ProcessSource(Socket::Connection & c, Util::Config & _cfg, JSON::Value & _capa) : Output(c, _cfg, _capa) {
      meta.ignorePid(getpid());
      closeMyConn();

      restrictSourceSelection(targetParams);

      targetParams["keeptimes"] = true;
      realTime = 0;
      resampleContext = NULL;
      initialize();
      wantRequest = false;
      parseData = true;
      pixelFormat = AV_PIX_FMT_NONE;
      frame_RAW = NULL;
      pts = 0;
      resampledSampleCount = 0;
      softFormat = AV_PIX_FMT_NONE;
      softDecodeFormat = AV_PIX_FMT_NONE;
      hw_decode_ctx = 0;
      skippedFrames = 99999; //< Init high so that it does not skip the first keyframe
      lastSendNextEnd = 0;
      decodedFrameTimestamped = false;
      decodedFrameTimeOriginSet = false;
      decodedFrameTimeOrigin = 0;
    }

    /// Narrows the configured track selection to the one track of the configured kind this process
    /// transcodes. A maxbps video selection reads the transcode source (Util::transcodeSourceSelector).
    static void restrictSourceSelection(std::map<std::string, std::string> & params) {
      if (isVideo) {
        params["audio"] = "none";
        if (params.count("video") && params["video"].size()) {
          params["video"] = Util::transcodeSourceSelector(params["video"]) + ",|first";
        }
      } else {
        params["video"] = "none";
        if (params.count("audio") && params["audio"].size()) { params["audio"] += ",|first"; }
      }
      params["meta"] = "none";
      params["subtitle"] = "none";
    }

    ~ProcessSource(){
      clearDecoderReplay();

      if (resampleContext){
        swr_free(&resampleContext);
      }
      if (!isVideo) { av_frame_free(&frameConverted); }
      av_frame_free(&frame_RAW);
      av_frame_free(&frameDecodeHW);
      av_buffer_unref(&hw_decode_ctx);
    }

    static void init(Util::Config *cfg, JSON::Value & capa) {
      Output::init(cfg, capa);
      capa["name"] = "AV";
      // Track selection
      if (isVideo){
        capa["codecs"][0u][0u].append("YUYV");
        capa["codecs"][1u][0u].append("UYVY");
        capa["codecs"][2u][0u].append("NV12");
        capa["codecs"][3u][0u].append("I420");
        for (const std::string & codec : AVCodecMap::videoInputs()) { capa["codecs"][4u][0u].append(codec); }
      } else {
        for (const std::string & codec : AVCodecMap::audioInputs()) { capa["codecs"][0u][0u].append(codec); }
      }
      cfg->addOption("streamname", R"-({
        "arg":"string",
        "short":"s",
        "long":"stream",
        "help":"The name of the stream that this connector will transmit."
      })-");
      cfg->addBasicConnectorOptions(capa);
    }

    virtual bool onFinish(){
      if (opt.isMember("exit_unmask") && opt["exit_unmask"].asBool()){
        if (userSelect.size()){
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            INFO_MSG("Unmasking source track %zu" PRIu64, it->first);
            meta.validateTrack(it->first, TRACK_VALID_ALL);
          }
        }
      }
      return Output::onFinish();
    }

    virtual void dropTrack(size_t trackId, const std::string &reason, bool probablyBad = true){
      if (opt.isMember("exit_unmask") && opt["exit_unmask"].asBool()){
        INFO_MSG("Unmasking source track %zu" PRIu64, trackId);
        meta.validateTrack(trackId, TRACK_VALID_ALL);
      }
      Output::dropTrack(trackId, reason, probablyBad);
    }

    void sendHeader(){
      // Under mask_replaced_originals the buffer masks the source only when the ladder replaces it.
      if (!opt["mask_replaced_originals"].asBool()) { maskSourceTracks(meta, userSelect, opt); }
      realTime = 0;
      Output::sendHeader();
    };

    void connStats(uint64_t now, Comms::Connections &statComm){
      for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
        if (it->second){it->second.setStatus(COMM_STATUS_DONOTTRACK | it->second.getStatus());}
      }
    }

    /// \brief Tries to open a given encoder. On success immediately configures it
    bool tryEncoder(std::string encoder, AVHWDeviceType hwDev, AVPixelFormat pixFmt, AVPixelFormat softFmt,
                    const std::string & selector = "") {
      av_logLevel = AV_LOG_DEBUG;
      if (encoder.size()){
        codec_out = avcodec_find_encoder_by_name(encoder.c_str());
      }else{
        if (codecOut == "AV1"){
          codec_out = avcodec_find_encoder(AV_CODEC_ID_AV1);
        }else if (codecOut == "H264"){
          codec_out = avcodec_find_encoder(AV_CODEC_ID_H264);
        }else if (codecOut == "JPEG"){
          codec_out = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
        }
      }
      if (!codec_out) {
        FAIL_MSG("Could not find encoder: %s", encoder.size() ? encoder.c_str() : "H264 generic");
        return false;
      }
      AVCodecContext * tmpCtx = avcodec_alloc_context3(codec_out);
      if (!tmpCtx) {
        ERROR_MSG("Could not allocate %s %s encode context", encoder.c_str(), codecOut.c_str());
        av_logLevel = AV_LOG_WARNING;
        return false;
      }

      uint64_t targetFPKS = M.getFpks(getMainSelectedTrack());
      if (opt.isMember("framerate") && opt["framerate"].asDouble()) { targetFPKS = opt["framerate"].asDouble() * 1000; }
      if (!targetFPKS) {
        targetFPKS = M.getEfpks(getMainSelectedTrack());
        if (!targetFPKS) {
          WARN_MSG("No FPS set, assuming 60 FPS for the encoder.");
          targetFPKS = 60000;
        }
      }
      uint64_t reqWidth = M.getWidth(getMainSelectedTrack());
      uint64_t reqHeight = M.getHeight(getMainSelectedTrack());
      if (sourceRotation % 180) { std::swap(reqWidth, reqHeight); }
      applyRequestedResolution(opt, reqWidth, reqHeight, reqWidth, reqHeight);
      tmpCtx->bit_rate = Mist::opt["bitrate"].asInt();
      tmpCtx->rc_max_rate = Mist::opt["bitrate"].asInt();
      tmpCtx->rc_min_rate = 0;
      tmpCtx->rc_buffer_size = 2 * Mist::opt["bitrate"].asInt();
      tmpCtx->time_base.num = 1000;
      tmpCtx->time_base.den = targetFPKS;
      tmpCtx->codec_type = AVMEDIA_TYPE_VIDEO;
      tmpCtx->pix_fmt = pixFmt;
      tmpCtx->height = reqHeight;
      tmpCtx->width = reqWidth;
      tmpCtx->qmin = 20;
      tmpCtx->qmax = 51;
      tmpCtx->framerate = (AVRational){(int)targetFPKS, 1000};
      if (codecOut == "AV1"){
#if defined(LIBAVCODEC_VERSION_MAJOR) && LIBAVCODEC_VERSION_MAJOR >= 61
        tmpCtx->profile = AV_PROFILE_AV1_MAIN;
#elif defined(FF_PROFILE_AV1_MAIN)
        tmpCtx->profile = FF_PROFILE_AV1_MAIN;
#endif
      }else if (codecOut == "H264"){
#if defined(LIBAVCODEC_VERSION_MAJOR) && LIBAVCODEC_VERSION_MAJOR >= 61
        if (Mist::opt.isMember("profile")) {
          if (Mist::opt["profile"].asStringRef() == "main") { tmpCtx->profile = AV_PROFILE_H264_MAIN; }
          if (Mist::opt["profile"].asStringRef() == "baseline") { tmpCtx->profile = AV_PROFILE_H264_BASELINE; }
        }
#elif defined(FF_PROFILE_H264_HIGH)
        if (Mist::opt.isMember("profile")) {
          if (Mist::opt["profile"].asStringRef() == "main") { tmpCtx->profile = FF_PROFILE_H264_MAIN; }
          if (Mist::opt["profile"].asStringRef() == "baseline") { tmpCtx->profile = FF_PROFILE_H264_BASELINE; }
        }
#endif
      }
      tmpCtx->gop_size = Mist::opt["gopsize"].asInt();
      tmpCtx->max_b_frames = 0;
      tmpCtx->has_b_frames = false;
      tmpCtx->refs = 2;
      tmpCtx->slices = 0;
      tmpCtx->codec_id = codec_out->id;
      tmpCtx->compression_level = 4;
      tmpCtx->flags &= ~AV_CODEC_FLAG_CLOSED_GOP;

      AVBufferRef *hw_device_ctx = 0;
      if (hwDev != AV_HWDEVICE_TYPE_NONE){
        tmpCtx->refs = 0;
        createHardwareDevice(&hw_device_ctx, hwDev, selector);

        if (!hw_device_ctx){
          INFO_MSG("Could not open %s %s hardware acceleration", encoder.c_str(), codecOut.c_str());
          avcodec_free_context(&tmpCtx);
          av_logLevel = AV_LOG_WARNING;
          softFormat = AV_PIX_FMT_NONE;
          return false;
        }

        int framesResult = 0;
        tmpCtx->hw_device_ctx = av_buffer_ref(hw_device_ctx);
        if (!tmpCtx->hw_device_ctx) { framesResult = AVERROR(ENOMEM); }
        if (framesResult >= 0 && hardwarePixelFormat(pixFmt)) {
          framesResult = configureHardwareUploadPool(tmpCtx, hw_device_ctx, pixFmt, softFmt, reqWidth, reqHeight);
          if (framesResult >= 0) {
            frameInHW = av_frame_alloc();
            if (!frameInHW) { framesResult = AVERROR(ENOMEM); }
          }
        }
        av_buffer_unref(&hw_device_ctx);
        if (framesResult < 0) {
          av_frame_free(&frameInHW);
          avcodec_free_context(&tmpCtx);
          softFormat = AV_PIX_FMT_NONE;
          return false;
        }
        softFormat = hardwarePixelFormat(pixFmt) ? softFmt : AV_PIX_FMT_NONE;
      }
      if (codecOut == "JPEG") {
        tmpCtx->color_range = AVCOL_RANGE_JPEG;
        tmpCtx->flags |= AV_CODEC_FLAG_QSCALE;
        tmpCtx->global_quality = FF_QP2LAMBDA * Mist::opt["quality"].asInt();
      }

      INFO_MSG("Initing codec...");
      int ret;
      AVDictionary *avDict = 0;
      if (hwDev == AV_HWDEVICE_TYPE_CUDA){
        if (codecOut == "H264" && Mist::opt["tune"].asString() == "zerolatency"){
          av_dict_set(&avDict, "preset", "p4", 0);
          av_dict_set(&avDict, "tune", "ull", 0);
        }
        if (Mist::opt["tune"].asString() == "zerolatency-lq"){
          av_dict_set(&avDict, "preset", "p1", 0);
          av_dict_set(&avDict, "tune", "ull", 0);
        }
        if (Mist::opt["tune"].asString() == "zerolatency-hq"){
          av_dict_set(&avDict, "preset", "p7", 0);
          av_dict_set(&avDict, "tune", "ull", 0);
        }
        av_dict_set(&avDict, "rc", "cbr", 0);
        if (codecOut == "H264"){
#if defined(LIBAVCODEC_VERSION_MAJOR) && LIBAVCODEC_VERSION_MAJOR >= 61
          if (tmpCtx->profile == AV_PROFILE_H264_BASELINE) { av_dict_set(&avDict, "profile", "0", 0); }
          if (tmpCtx->profile == AV_PROFILE_H264_MAIN) { av_dict_set(&avDict, "profile", "1", 0); }
          if (tmpCtx->profile == AV_PROFILE_H264_HIGH) { av_dict_set(&avDict, "profile", "2", 0); }
#elif defined(FF_PROFILE_H264_BASELINE)
          if (tmpCtx->profile == FF_PROFILE_H264_BASELINE) { av_dict_set(&avDict, "profile", "0", 0); }
          if (tmpCtx->profile == FF_PROFILE_H264_MAIN) { av_dict_set(&avDict, "profile", "1", 0); }
          if (tmpCtx->profile == FF_PROFILE_H264_HIGH) { av_dict_set(&avDict, "profile", "2", 0); }
#endif
        }
        ret = avcodec_open2(tmpCtx, codec_out, &avDict);
      }else if (hwDev == AV_HWDEVICE_TYPE_QSV){
        if (codecOut == "H264"){
          av_dict_set(&avDict, "preset", "medium", 0);
#if defined(LIBAVCODEC_VERSION_MAJOR) && LIBAVCODEC_VERSION_MAJOR >= 61
          if (tmpCtx->profile == AV_PROFILE_H264_BASELINE) { av_dict_set(&avDict, "profile", "66", 0); }
          if (tmpCtx->profile == AV_PROFILE_H264_MAIN) { av_dict_set(&avDict, "profile", "77", 0); }
          if (tmpCtx->profile == AV_PROFILE_H264_HIGH) { av_dict_set(&avDict, "profile", "100", 0); }
#elif defined(FF_PROFILE_H264_BASELINE)
          if (tmpCtx->profile == FF_PROFILE_H264_BASELINE) { av_dict_set(&avDict, "profile", "66", 0); }
          if (tmpCtx->profile == FF_PROFILE_H264_MAIN) { av_dict_set(&avDict, "profile", "77", 0); }
          if (tmpCtx->profile == FF_PROFILE_H264_HIGH) { av_dict_set(&avDict, "profile", "100", 0); }
#endif
        }
        av_dict_set(&avDict, "look_ahead", "0", 0);
        ret = avcodec_open2(tmpCtx, codec_out, &avDict);
      }else{
        if (codecOut == "H264"){
          // x264 has basically 2 useful encode modes:
          // - average bit rate (default)
          // - constant quality (if crf is set greater than zero)
          // In both cases the max bit rate setting is obeyed
          if (Mist::opt.isMember("crf") && Mist::opt["crf"].asInt()) {
            av_dict_set(&avDict, "crf", std::to_string(Mist::opt["crf"].asInt()).c_str(), 0);
          }
          if (Mist::opt["tune"] == "zerolatency-lq"){Mist::opt["tune"] = "zerolatency";}
          if (Mist::opt["tune"] == "zerolatency-hq"){Mist::opt["tune"] = "zerolatency";}
          av_dict_set(&avDict, "tune", Mist::opt["tune"].asString().c_str(), 0);
          av_dict_set(&avDict, "preset", Mist::opt["preset"].asString().c_str(), 0);
        }else if (codecOut =="AV1"){
          tmpCtx->thread_count = 8;
          // A maximum rate equal to the bitrate makes SVT-AV1 run CBR, which it accepts only with its
          // low-delay structure and closed GOPs. That structure has no B-frames, as asked above, so
          // an open GOP has nothing to reference across a keyframe anyway.
          if (!strcmp(codec_out->name, "libsvtav1")) {
            av_dict_set(&avDict, "svtav1-params", "pred-struct=1", 0);
            tmpCtx->flags |= AV_CODEC_FLAG_CLOSED_GOP;
          }
          // libaom's defaults aim at offline quality and run far slower than real time.
          if (!strcmp(codec_out->name, "libaom-av1")) {
            av_dict_set(&avDict, "usage", "realtime", 0);
            av_dict_set(&avDict, "cpu-used", "8", 0);
            av_dict_set(&avDict, "row-mt", "1", 0);
          }
        }
        if (Mist::opt["encode_threads"].asInt() > 0) {
          tmpCtx->thread_count = std::min<int64_t>(64, Mist::opt["encode_threads"].asInt());
        }
        if (codecOut == "H264" && Mist::opt["tune"].asString().find("zerolatency") == std::string::npos &&
            Mist::opt.isMember("lookahead") && !Mist::opt["lookahead"].isNull()) {
          av_dict_set(&avDict, "rc-lookahead",
                      std::to_string(std::max<int64_t>(0, std::min<int64_t>(250, Mist::opt["lookahead"].asInt()))).c_str(), 0);
        }
        ret = avcodec_open2(tmpCtx, codec_out, &avDict);
      }

      av_dict_free(&avDict);

      if (ret < 0) {
        if (hw_device_ctx){av_buffer_unref(&hw_device_ctx);}
        if (frameInHW){av_frame_free(&frameInHW);}
        avcodec_free_context(&tmpCtx);
        printError("Could not open codec context", ret);
        av_logLevel = AV_LOG_WARNING;
        softFormat = AV_PIX_FMT_NONE;
        return false;
      }
      context_out = tmpCtx;
      ++videoEncoderGeneration;
      // Record whether the encode negotiated to HW; the ProcState publisher
      // switches its primary resource and measured feed contract accordingly.
      hwEncodeActive = (hwDev != AV_HWDEVICE_TYPE_NONE);
      INFO_MSG("Video encoder backend=%s", hwDev == AV_HWDEVICE_TYPE_NONE ? "software" : av_hwdevice_get_type_name(hwDev));

      av_logLevel = AV_LOG_WARNING;
      return true;
    }

    /// \brief Tries various encoders for video transcoding
    void allocateVideoEncoder(){
      // Prepare target codec encoder
      if (!context_out && (codecOut == "H264" || codecOut == "AV1" || codecOut == "JPEG")) {
        INFO_MSG("Initting %s encoder", codecOut.c_str());
        if (encoderCandidates.empty()) {
          encoderCandidates = videoCodecCandidates(AVCodecMap::codecID(codecOut), true, allowHW, allowSW);
        }
        while (nextEncoderCandidate < encoderCandidates.size()) {
          const HardwareCodecCandidate & candidate = encoderCandidates[nextEncoderCandidate++];
          INFO_MSG("Trying video encoder %s device=%s selector=%s", candidate.codec->name,
                   candidate.device == AV_HWDEVICE_TYPE_NONE ? (candidate.hardware ? "internal" : "software")
                                                             : av_hwdevice_get_type_name(candidate.device),
                   candidate.selector.empty() ? "default" : candidate.selector.c_str());
          if (tryEncoder(candidate.codec->name, candidate.device, candidate.format, candidate.software, candidate.selector)) {
            hwEncodeActive = candidate.hardware;
            break;
          }
        }
        if (!context_out) {
          procExit.log(ER_FORMAT_SPECIFIC, 2, "No available encoder accepts %s", codecOut.c_str());
          config->is_active = false;
          return;
        }
        INFO_MSG("%s encoder initted", codecOut.c_str());
      }

      if (!inFpks) {
        inFpks = M.getFpks(thisIdx);
        if (!inFpks) { inFpks = M.getEfpks(thisIdx); }
      }
    }

    /// An encoder that cannot open for this track will not open on a restart either,
    /// so the process reports an unrecoverable exit instead of crash-looping.
    void failAudioEncoder() {
      procExit.log(ER_FORMAT_SPECIFIC, 2, "Could not open a %s encoder for this audio track", codecOut.c_str());
      config->is_active = false;
    }

    /// Returns false when this configuration can never produce an audio encoder.
    bool allocateAudioEncoder() {
      if (codec_out && !context_out) {
        AVDictionary *avDict = NULL;
        INFO_MSG("Allocating %s encoder", codecOut.c_str());
        AVCodecContext * tmpCtx = avcodec_alloc_context3(codec_out);
        if (!tmpCtx) {
          ERROR_MSG("Could not allocate %s context", codecOut.c_str());
          exit(1);
        }

        tmpCtx->bit_rate = Mist::opt["bitrate"].asInt();
        tmpCtx->codec_type = AVMEDIA_TYPE_AUDIO;
        tmpCtx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;

        // Retrieve audio bit depth
        uint16_t depth = M.getSize(getMainSelectedTrack());
        if (depth == 16){
          tmpCtx->sample_fmt = AV_SAMPLE_FMT_S16;
        }else if (depth == 32){
          tmpCtx->sample_fmt = AV_SAMPLE_FMT_S32;
        }

        // Retrieve audio sample rate
        tmpCtx->sample_rate = frame_RAW && frame_RAW->sample_rate ? frame_RAW->sample_rate : M.getRate(getMainSelectedTrack());
        if (Mist::opt.isMember("sample_rate")) { tmpCtx->sample_rate = Mist::opt["sample_rate"].asInt(); }

#if LIBAVUTIL_VERSION_MAJOR >= 57
        const unsigned int decodedChannels = frame_RAW ? frame_RAW->ch_layout.nb_channels : 0;
#else
        const unsigned int decodedChannels = frame_RAW ? frame_RAW->channels : 0;
#endif
#if LIBAVUTIL_VERSION_MAJOR >= 57
        const bool sourceHasLFE =
          frame_RAW && av_channel_layout_index_from_channel(&frame_RAW->ch_layout, AV_CHAN_LOW_FREQUENCY) >= 0;
#else
        const bool sourceHasLFE = frame_RAW && (frame_RAW->channel_layout & AV_CH_LOW_FREQUENCY);
#endif
        const unsigned int channels =
          limitedAudioChannels(codecOut, decodedChannels ? decodedChannels : M.getChannels(getMainSelectedTrack()),
                               sourceHasLFE, std::max<int64_t>(0, Mist::opt["max_channels"].asInt()));
        if (!channels) {
          avcodec_free_context(&tmpCtx);
          ERROR_MSG("Cannot encode audio with no source channel count");
          return false;
        }
        setAudioChannelLayout(tmpCtx, channels, codecOut, &avDict);
        outAudioChannels = channels;

        // Codec-specific overrides
        if (codecOut == "AAC"){
          tmpCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
#if defined(LIBAVCODEC_VERSION_MAJOR) && LIBAVCODEC_VERSION_MAJOR >= 61
          tmpCtx->profile = AV_PROFILE_AAC_LOW;
          if (Mist::opt.isMember("profile")) {
            if (Mist::opt["profile"].asStringRef() == "main") { tmpCtx->profile = AV_PROFILE_AAC_MAIN; }
            if (Mist::opt["profile"].asStringRef() == "he") { tmpCtx->profile = AV_PROFILE_AAC_HE; }
          }
#elif defined(FF_PROFILE_AAC_MAIN)
          tmpCtx->profile = FF_PROFILE_AAC_LOW;
          if (Mist::opt.isMember("profile")) {
            if (Mist::opt["profile"].asStringRef() == "main") { tmpCtx->profile = FF_PROFILE_AAC_MAIN; }
            if (Mist::opt["profile"].asStringRef() == "he") { tmpCtx->profile = FF_PROFILE_AAC_HE; }
          }
#endif
          depth = 16;
        }else if (codecOut == "opus"){
          tmpCtx->sample_fmt = AV_SAMPLE_FMT_S16;
          tmpCtx->sample_rate = 48000;
          const int64_t clamped = opusBitrate(tmpCtx->bit_rate);
          if (clamped != tmpCtx->bit_rate) {
            WARN_MSG("Opus does not support a bitrate of %" PRId64 ", clipping to %" PRId64, (int64_t)tmpCtx->bit_rate, clamped);
            tmpCtx->bit_rate = clamped;
          }
          depth = 16;
        }else if (codecOut == "PCM"){
          tmpCtx->sample_fmt = AV_SAMPLE_FMT_S32;
          depth = 32;
        }else{
          avcodec_free_context(&tmpCtx);
          av_dict_free(&avDict);
          ERROR_MSG("Unsupported audio codec %s.", codecOut.c_str());
          return false;
        }

        // Timestamp base MUST match the FINAL output sample rate (set here, after all
        // sample_rate assignments/overrides). Otherwise output packet times at :1732 are
        // scaled by outRate/srcRate (e.g. 16000/44100), making the track look time-shifted.
        tmpCtx->time_base = (AVRational){1, (int)tmpCtx->sample_rate};

        // Set globals so the output can set meta track info correctly
        outAudioRate = tmpCtx->sample_rate;
        outAudioDepth = depth;

        int ret = avcodec_open2(tmpCtx, codec_out, &avDict);
        av_dict_free(&avDict);
        if (ret < 0) {
          avcodec_free_context(&tmpCtx);
          printError("Could not open codec context", ret);
          return false;
        }
        context_out = tmpCtx;
        INFO_MSG("%s encoder allocated", codecOut.c_str());
      }
      return context_out != 0;
      }

    /// \brief Tries to open a given encoder. On success immediately configures it
      bool tryDecoder(std::string decoder, AVHWDeviceType hwDev, AVPixelFormat pixFmt, AVPixelFormat softFmt,
                      const std::string & selector = "") {
        av_logLevel = AV_LOG_DEBUG;
        if (decoder.size()) {
          codec_in = avcodec_find_decoder_by_name(decoder.c_str());
        } else {
          const AVCodecID id = AVCodecMap::codecID(codecIn);
          codec_in = id == AV_CODEC_ID_NONE ? NULL : avcodec_find_decoder(id);
        }
        if (!codec_in) {
          ERROR_MSG("No decoder for input codec %s", codecIn.c_str());
          av_logLevel = AV_LOG_WARNING;
          return false;
        }
        AVCodecContext *tmpCtx = avcodec_alloc_context3(codec_in);
        if (!tmpCtx) {
          ERROR_MSG("Could not allocate %s %s decode context", decoder.c_str(), codecIn.c_str());
          av_logLevel = AV_LOG_WARNING;
          return false;
        }

        std::string init = M.getInit(thisIdx);
        if (init.size()) {
          tmpCtx->extradata = (unsigned char *)av_mallocz(init.size() + AV_INPUT_BUFFER_PADDING_SIZE);
          if (!tmpCtx->extradata) {
            avcodec_free_context(&tmpCtx);
            av_logLevel = AV_LOG_WARNING;
            return false;
          }
          tmpCtx->extradata_size = init.size();
          memcpy(tmpCtx->extradata, init.data(), init.size());
        }

        uint64_t h = M.getHeight(thisIdx);
        uint64_t w = M.getWidth(thisIdx);
        // get_format negotiates the hardware format after parsing the sequence header.
        tmpCtx->height = h;
        tmpCtx->width = w;
        tmpCtx->pkt_timebase = (AVRational){1, 1000};
        if (Mist::opt["decode_threads"].asInt() > 0) {
          tmpCtx->thread_count = std::min<int64_t>(64, Mist::opt["decode_threads"].asInt());
        }

        if (hwDev != AV_HWDEVICE_TYPE_NONE) {
          tmpCtx->refs = 0;
          createHardwareDevice(&hw_decode_ctx, hwDev, selector);

          if (!hw_decode_ctx) {
            INFO_MSG("Could not open %s %s hardware decode acceleration", decoder.c_str(), codecIn.c_str());
            avcodec_free_context(&tmpCtx);
            av_logLevel = AV_LOG_WARNING;
            softDecodeFormat = AV_PIX_FMT_NONE;
            return false;
          }

          // The decoder selects and owns the pool from the actual stream format.
          tmpCtx->hw_device_ctx = av_buffer_ref(hw_decode_ctx);
          frameDecodeHW = av_frame_alloc();
          if (!tmpCtx->hw_device_ctx || !frameDecodeHW) {
            av_frame_free(&frameDecodeHW);
            av_buffer_unref(&hw_decode_ctx);
            avcodec_free_context(&tmpCtx);
            return false;
          }
          softDecodeFormat = softFmt;
        }
        hardwareFormatDeclined = false;
        requestedDecodeFormat = hwDev == AV_HWDEVICE_TYPE_NONE ? AV_PIX_FMT_NONE : pixFmt;
        tmpCtx->opaque = this;
        tmpCtx->get_format = [](AVCodecContext *ctx, const AVPixelFormat *formats) {
          ProcessSource *owner = static_cast<ProcessSource *>(ctx->opaque);
          for (const AVPixelFormat *p = formats; *p != AV_PIX_FMT_NONE; ++p) {
            if (owner->requestedDecodeFormat == AV_PIX_FMT_NONE ? !hardwarePixelFormat(*p) : *p == owner->requestedDecodeFormat) {
              return *p;
            }
          }
          owner->hardwareFormatDeclined = owner->requestedDecodeFormat != AV_PIX_FMT_NONE;
          return AV_PIX_FMT_NONE;
        };

        INFO_MSG("Initing codec...");
        int ret = avcodec_open2(tmpCtx, codec_in, 0);

        if (ret < 0) {
          if (hw_decode_ctx) {
            av_buffer_unref(&hw_decode_ctx);
            hw_decode_ctx = NULL;
          }
          if (frameDecodeHW) { av_frame_free(&frameDecodeHW); }
          avcodec_free_context(&tmpCtx);
          printError("Could not open codec context", ret);
          av_logLevel = AV_LOG_WARNING;
          softDecodeFormat = AV_PIX_FMT_NONE;
          return false;
        }
        context_in = tmpCtx;
        INFO_MSG("Opened video decoder candidate=%s",
                 hwDev == AV_HWDEVICE_TYPE_NONE ? "software" : av_hwdevice_get_type_name(hwDev));

        av_logLevel = AV_LOG_WARNING;
        return true;
      }

    /// \brief Init some flags and variables based on the input track
    bool configVideoDecoder() {
      if (pixelFormat != AV_PIX_FMT_NONE || context_in) { return true; }
      codecIn = M.getCodec(thisIdx);
      if (!AVCodecMap::isVideoInput(codecIn) && codecIn != "YUYV" && codecIn != "UYVY" && codecIn != "NV12" && codecIn != "I420") {
        return false;
      }
      if (codecIn == "YUYV") {
        pixelFormat = AV_PIX_FMT_YUYV422;
        return true;
      }
      if (codecIn == "UYVY") {
        pixelFormat = AV_PIX_FMT_UYVY422;
        return true;
      }
      if (codecIn == "NV12") {
        pixelFormat = AV_PIX_FMT_NV12;
        return true;
      }
      if (codecIn == "I420") {
        pixelFormat = AV_PIX_FMT_YUV420P;
        return true;
      }
      if (decoderCandidates.empty()) {
        decoderCandidates = videoCodecCandidates(AVCodecMap::codecID(codecIn), false, allowHW, allowSW);
      }
      while (nextDecoderCandidate < decoderCandidates.size()) {
        const HardwareCodecCandidate & candidate = decoderCandidates[nextDecoderCandidate++];
        INFO_MSG("Trying video decoder %s device=%s selector=%s", candidate.codec->name,
                 candidate.device == AV_HWDEVICE_TYPE_NONE ? (candidate.hardware ? "internal" : "software")
                                                           : av_hwdevice_get_type_name(candidate.device),
                 candidate.selector.empty() ? "default" : candidate.selector.c_str());
        if (tryDecoder(candidate.codec->name, candidate.device, candidate.format, candidate.software, candidate.selector)) {
          return true;
        }
      }
      failVideoDecoder("No available decoder accepts the source", true);
      return false;
    }

    bool configAudioDecoder() {
      if (context_in) { return true; }
      codecIn = M.getCodec(thisIdx);
      if (!AVCodecMap::isAudioInput(codecIn)) { return false; }
      const AVCodecID id = AVCodecMap::codecID(codecIn, M.getSize(getMainSelectedTrack()));
      codec_in = id == AV_CODEC_ID_NONE ? NULL : avcodec_find_decoder(id);
      if (!codec_in) {
        ERROR_MSG("No decoder for audio codec %s", codecIn.c_str());
        return false;
      }
      AVCodecContext *tmpCtx = avcodec_alloc_context3(codec_in);
      if (!tmpCtx) { return false; }
      const unsigned int channels = M.getChannels(getMainSelectedTrack());
      if (channels) { setAudioChannelLayout(tmpCtx, channels); }
      tmpCtx->sample_rate = M.getRate(getMainSelectedTrack());
      tmpCtx->pkt_timebase = (AVRational){1, 1000};
      const std::string init = M.getInit(thisIdx);
      if (init.size()) {
        tmpCtx->extradata = (unsigned char *)av_mallocz(init.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!tmpCtx->extradata) {
          avcodec_free_context(&tmpCtx);
          return false;
        }
        tmpCtx->extradata_size = init.size();
        memcpy(tmpCtx->extradata, init.data(), init.size());
      }
      const int ret = avcodec_open2(tmpCtx, codec_in, NULL);
      if (ret < 0) {
        avcodec_free_context(&tmpCtx);
        printError("Could not open audio decoder", ret);
        return false;
      }
      context_in = tmpCtx;
      return true;
    }

    void failVideoDecoder(const char *reason, bool permanent = false) {
      procExit.log(ER_FORMAT_SPECIFIC, permanent ? 2 : 1, "%s (%s)", reason, codecIn.c_str());
      conf.is_active = false;
      co.is_active = false;
      config->is_active = false;
      avCV.notify_all();
    }

    bool publishDecodedVideo() {
      if (!transformVideoFrame()) { return false; }
      if (context_out) {
        encodeVideo();
      } else {
        sendRawVideo();
      }
      return true;
    }

    void releaseVideoDecoder() {
      videoTransform.reset();
      frameConverted = 0;
      if (frame_RAW) { av_frame_unref(frame_RAW); }
      av_frame_free(&frameDecodeHW);
      avcodec_free_context(&context_in);
      av_buffer_unref(&hw_decode_ctx);
      pixelFormat = softDecodeFormat = AV_PIX_FMT_NONE;
      loggedDecodeFormat = AV_PIX_FMT_NONE;
      decoderErrors = DecoderErrorStreak();
    }

    void recoverVideoDecoder() {
      if (replayingDecoder) {
        replayFailed = true;
        return;
      }
      do {
        WARN_MSG("Video decoder failed; trying the next available backend");
        releaseVideoDecoder();
        if (!configVideoDecoder()) { return; }
        replayFailed = false;
        waitingDecoderKey = decoderReplay.empty() && publishedVideoFrame;
        replayingDecoder = true;
        // Rebuild reference pictures from the last keyframe without publishing duplicates.
        for (AVPacket *packet : decoderReplay) {
          int result = avcodec_send_packet(context_in, packet);
          if (result < 0) {
            replayFailed = true;
            break;
          }
          while (receiveDecodedFrame()) {
            if (!publishedVideoFrame || thisTime > lastPublishedVideoTime) {
              if (!publishDecodedVideo()) {
                replayFailed = true;
                break;
              }
            }
          }
          if (replayFailed || !config->is_active) { break; }
        }
        replayingDecoder = false;
      } while (replayFailed && config->is_active);
    }

    void invalidDecodePacket() {
      if (decoderErrors.invalidPacket()) {
        procExit.log(ER_FORMAT_SPECIFIC, 1, "Decoder rejected 128 consecutive packets without a decoded frame (%s)",
                     codecIn.c_str());
        conf.is_active = false;
        co.is_active = false;
      }
    }

    bool receiveDecodedFrame() {
      int ret;
      decodedFrameTimestamped = false;
      AVFrame *decodedFrame = frame_RAW;
      if (frameDecodeHW){
        ret = avcodec_receive_frame(context_in, frameDecodeHW);
        if (hardwareFormatDeclined) {
          recoverVideoDecoder();
          return false;
        }
        if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
          if (ret == AVERROR_INVALIDDATA) {
            invalidDecodePacket();
            WARN_MSG("Dropping invalid compressed video input");
            return false;
          }
          const AVPixFmtDescriptor *format = av_pix_fmt_desc_get(context_in->pix_fmt);
          if (format && (format->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
            recoverVideoDecoder();
          } else {
            WARN_MSG("Video decoder rejected a frame (%d)", ret);
          }
          return false;
        }
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { return false; }
        if (!frameDecodeHW->width || !frameDecodeHW->height) {
          WARN_MSG("Dropping empty hardware decoder frame");
          return false;
        }
        pixelFormat = (AVPixelFormat)frameDecodeHW->format;
        decodedFrame = frameDecodeHW;
      }else{
        // Allocate RAW frame
        if (!frame_RAW){
          if (!(frame_RAW = av_frame_alloc())){
            ERROR_MSG("Unable to allocate raw frame");
            return false;
          }
        }
        ret = avcodec_receive_frame(context_in, frame_RAW);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { return false; }
        if (ret < 0) {
          if (ret == AVERROR_INVALIDDATA) { invalidDecodePacket(); }
          if (isVideo) {
            WARN_MSG("Video decoder rejected a frame (%d)", ret);
          } else {
            printError("Error during decoding", ret);
          }
          return false;
        }
        // Set the pixel format to whatever the decoder detected
        pixelFormat = (AVPixelFormat)frame_RAW->format;
        decodedFrame = frame_RAW;
      }
      decoderErrors.decodedFrame();
      if (isVideo && decodedFrame) {
        decoderProducedFrame = true;
        if (loggedDecodeFormat != (AVPixelFormat)decodedFrame->format) {
          const AVPixFmtDescriptor *description = av_pix_fmt_desc_get((AVPixelFormat)decodedFrame->format);
          const bool hardware = description && (description->flags & AV_PIX_FMT_FLAG_HWACCEL);
          INFO_MSG("Video decoder backend=%s", hardware ? description->name : "software");
          loggedDecodeFormat = (AVPixelFormat)decodedFrame->format;
        }
        int64_t decodedTime = decodedFrame->best_effort_timestamp;
        if (decodedTime == AV_NOPTS_VALUE) { decodedTime = decodedFrame->pts; }
        if (decodedTime != AV_NOPTS_VALUE && decodedTime >= 0) {
          if (!decodedFrameTimeOriginSet) {
            decodedFrameTimeOrigin = decodedTime;
            decodedFrameTimeOriginSet = true;
          }
          thisTime = sendPacketTime;
          if (decodedTime > decodedFrameTimeOrigin) { thisTime += (uint64_t)(decodedTime - decodedFrameTimeOrigin); }
          decodedFrameTimestamped = true;
        }
      }
      return true;
    }

    /// \brief Decode frame using the configured decoding context
    bool decodeFrame(char *dataPointer, size_t dataLen) {
      AVPacket *packet_in = av_packet_alloc();
      if (!packet_in || av_new_packet(packet_in, dataLen) < 0) {
        av_packet_free(&packet_in);
        if (isVideo) { failVideoDecoder("Could not allocate video decode packet"); }
        return false;
      }
      // Copy buffer to packet
      memcpy(packet_in->data, dataPointer, dataLen);
      packet_in->dts = (int64_t)thisTime;
      packet_in->pts = (int64_t)(thisTime + thisPacket.getInt("offset"));
      if (isVideo && !replayingDecoder) {
        if (thisPacket.getFlag("keyframe")) {
          clearDecoderReplay();
          haveReplayKey = true;
        }
        if (haveReplayKey && decoderReplay.size() < 2048 && decoderReplayBytes + dataLen <= 32 * 1024 * 1024) {
          AVPacket *copy = av_packet_clone(packet_in);
          if (copy) {
            decoderReplay.push_back(copy);
            decoderReplayBytes += dataLen;
          }
        } else {
          clearDecoderReplay();
        }
      }
      // Send packet to decoding context
      int ret = avcodec_send_packet(context_in, packet_in);
      av_packet_free(&packet_in);
      if (ret < 0) {
        if (ret == AVERROR_INVALIDDATA) { invalidDecodePacket(); }
        if (!isVideo) {
          printError("Error sending a packet for decoding", ret);
        } else if (hardwareFormatDeclined) {
          recoverVideoDecoder();
        } else if (ret != AVERROR(EAGAIN)) {
          const AVPixFmtDescriptor *format = av_pix_fmt_desc_get(context_in->pix_fmt);
          if (ret != AVERROR_INVALIDDATA && format && (format->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
            recoverVideoDecoder();
          } else {
            WARN_MSG("Dropping rejected compressed video packet (%d)", ret);
          }
        }
        return false;
      }
      // Retrieve RAW packet from decoding context
      return receiveDecodedFrame();
    }

    /// \brief Decode video frame, given packet data
    bool decodeVideoFrame(char *dataPointer, size_t dataLen){
      ++inputFrameCount;

      if (waitingDecoderKey) {
        if (!thisPacket.getFlag("keyframe")) { return false; }
        waitingDecoderKey = false;
      }
      // Generic case with a allocated decoding context
      if (context_in){
        if(decodeFrame(dataPointer, dataLen)){return true;}
        return false;
      }

      if (!context_out) {
        INFO_MSG("No output context yet!");
        return false;
      }

      // RAW input, we have to allocate and config the RAW frame manually
      if (!frame_RAW){
        if (!(frame_RAW = av_frame_alloc())){
          ERROR_MSG("Unable to open RAW frame");
          return false;
        }
        // Config based on the target codec.
        // NOTE: this assumes that we're transcoding from RAW->non-RAW
        // NOTE: this needs adjustment if we ever add a variable output resolution
        frame_RAW->width = M.getWidth(getMainSelectedTrack());
        frame_RAW->height = M.getHeight(getMainSelectedTrack());
        frame_RAW->format = pixelFormat;

        // Allocate buffer
        int ret = av_frame_get_buffer(frame_RAW, 0);
        if (ret < 0){
          av_frame_free(&frame_RAW);
          frame_RAW = 0;
          printError("Could not allocate RAW buffer", ret);
          return false;
        }
        av_image_fill_linesizes(frame_RAW->linesize, pixelFormat, frame_RAW->width);
        INFO_MSG("Raw video frame allocated!");
      }

      // The frame is used where it is, so the packet must hold all of it.
      const int frameSize = av_image_get_buffer_size(pixelFormat, frame_RAW->width, frame_RAW->height, 1);
      if (frameSize <= 0 || dataLen < (size_t)frameSize) {
        HIGH_MSG("Dropping incomplete raw video frame: %zu bytes, expected %d", dataLen, frameSize);
        return false;
      }

      // Load pixel data from DTSC packet into buffer
      av_image_fill_pointers(frame_RAW->data, pixelFormat, frame_RAW->height, (uint8_t *)dataPointer, frame_RAW->linesize);
      return true;
    }

    /// \brief Transforms the RAW video buffer to have required output properties
    bool transformVideoFrame(){

      AVPixelFormat convertToPixFmt = AV_PIX_FMT_NONE;
      if (codecOut == "H264"){
        if (softFormat == AV_PIX_FMT_NONE){
          convertToPixFmt = context_out->pix_fmt;
        }else{
          convertToPixFmt = softFormat;
        }
      }else if (codecOut == "AV1"){
        if (softFormat == AV_PIX_FMT_NONE){
          convertToPixFmt = context_out->pix_fmt;
        }else{
          convertToPixFmt = softFormat;
        }
      }else if (codecOut == "JPEG"){
        if (softFormat == AV_PIX_FMT_NONE){
          convertToPixFmt = context_out->pix_fmt;
        }else{
          convertToPixFmt = softFormat;
        }
      }else if (codecOut == "YUYV"){
        convertToPixFmt = AV_PIX_FMT_YUYV422;
      }else if (codecOut == "UYVY"){
        convertToPixFmt = AV_PIX_FMT_UYVY422;
      }else if (codecOut == "NV12"){
        convertToPixFmt = AV_PIX_FMT_NV12;
      }else if (codecOut == "I420"){
        convertToPixFmt = AV_PIX_FMT_YUV420P;
      }

      const AVFrame *decoded = frameDecodeHW ? frameDecodeHW : frame_RAW;
      const Orientation orientation(sourceRotation, sourceMirror);
      const AVFrameSideData *display = av_frame_get_side_data(decoded, AV_FRAME_DATA_DISPLAYMATRIX);
      if (!warnedFrameOrientation && display && display->size >= 9 * sizeof(int32_t)) {
        const int32_t *matrix = (const int32_t *)display->data;
        Orientation frameOrientation;
        if (!Orientation::fromMatrix(matrix[0], matrix[1], matrix[3], matrix[4], frameOrientation) || frameOrientation != orientation) {
          WARN_MSG("Decoded frame display matrix differs from track orientation; baking the static track orientation");
          warnedFrameOrientation = true;
        }
      }
      uint64_t width = decoded->width, height = decoded->height;
      if (sourceRotation % 180) { std::swap(width, height); }
      applyRequestedResolution(opt, width, height, width, height);
      if (context_out) {
        width = context_out->width;
        height = context_out->height;
      } else if (!codec_out) {
        // A raw track has fixed geometry and no per-packet dimensions or strides.
        if (!rawOutputWidth) {
          rawOutputWidth = width;
          rawOutputHeight = height;
        }
        width = rawOutputWidth;
        height = rawOutputHeight;
      }
      const bool unchanged =
        !sourceRotation && !sourceMirror && width == (uint64_t)decoded->width && height == (uint64_t)decoded->height;
      if (frameInHW && keepVideoOnDevice(decoded, context_out, unchanged)) {
        if (decoded->format == AV_PIX_FMT_CUDA) {
          // encodeVideo copies between distinct CUDA pools on the device before submission.
          frameConverted = const_cast<AVFrame *>(decoded);
          frameConverted->quality = FF_QP2LAMBDA * opt["quality"].asInt();
          return true;
        }
        convertToPixFmt = context_out->pix_fmt;
      }
      frameConverted = videoTransform.apply(decoded, convertToPixFmt, width, height, orientation);
      if (!frameConverted) {
        printError("Cannot transform decoded video frame", videoTransform.error);
        Util::logExitReason(ER_UNSUPPORTED, "Video filter graph failed");
        config->is_active = false;
        return false;
      }
      frameConverted->quality = FF_QP2LAMBDA * opt["quality"].asInt();
      return true;
    }

    /// \brief Transforms the RAW audio buffer to have required output properties
    bool transformAudioFrame(){
      if (resampleContext && !resampleInputFormat.matches(frame_RAW)) {
        INFO_MSG("Decoded audio format changed; draining and rebuilding the resampler");
        flushAudioResampler();
        swr_free(&resampleContext);
      }
      // Create context to resample audio
      // NOTE: this is done here, rather than in the allocate and config
      //        functions, as frame_RAW is initted during decoding 
      if (!resampleContext){
        INFO_MSG("Allocating resampling context...");
        #if (LIBAVUTIL_VERSION_MAJOR < 57 || (LIBAVUTIL_VERSION_MAJOR == 57 && LIBAVUTIL_VERSION_MINOR < 24))
          resampleContext = swr_alloc_set_opts(NULL,
                                              context_out->channel_layout,
                                              context_out->sample_fmt,
                                              context_out->sample_rate,
                                              frame_RAW->channel_layout,
                                              (AVSampleFormat)frame_RAW->format,
                                              frame_RAW->sample_rate,
                                              0, NULL);
        #else
          swr_alloc_set_opts2(&resampleContext,
                              &context_out->ch_layout,
                              context_out->sample_fmt,
                              context_out->sample_rate,
                              &frame_RAW->ch_layout,
                              (AVSampleFormat)frame_RAW->format,
                              frame_RAW->sample_rate,
                              0, NULL);
        #endif

        if (!resampleContext) {
          FAIL_MSG("Could not allocate resampling context");
          return false;
        }
        int ret = swr_init(resampleContext);
        if (ret < 0) { 
          FAIL_MSG("Could not open resample context");
          swr_free(&resampleContext);
          return false;
        }
        if (!resampleInputFormat.remember(frame_RAW)) {
          swr_free(&resampleContext);
          return false;
        }
        INFO_MSG("Allocated resampling context!");
      }

      int ret = prepareAudioResampleFrame(frameConverted, resampledSampleCount, context_out, resampleContext, frame_RAW->nb_samples);
      if (ret < 0) {
        printError("Could not allocate audio resampling frame", ret);
        return false;
      }

      // Resample audio
      int samplesConverted = swr_convert(resampleContext, frameConverted->extended_data, resampledSampleCount,
                                         (const uint8_t **)frame_RAW->extended_data, frame_RAW->nb_samples);
      if (samplesConverted < 0) {
        printError("Could not convert input samples", samplesConverted);
        return false;
      }

      // Allocate resampling audio buffer
      if (!audioBuffer){
        INFO_MSG("Allocating audio sample buffer...");
        #if (LIBAVUTIL_VERSION_MAJOR < 57 || (LIBAVUTIL_VERSION_MAJOR == 57 && LIBAVUTIL_VERSION_MINOR < 24))
          audioBuffer = av_audio_fifo_alloc(context_out->sample_fmt, context_out->channels, resampledSampleCount);
        #else
          audioBuffer = av_audio_fifo_alloc(context_out->sample_fmt, context_out->ch_layout.nb_channels, resampledSampleCount);
        #endif
        if (!audioBuffer){
          FAIL_MSG("Could not allocate audio buffer");
          return false;
        }
        INFO_MSG("Allocated audio buffer");
      }

      // Copy local buffer over to audio sample buffer
      const int written = av_audio_fifo_write(audioBuffer, (void **)frameConverted->extended_data, samplesConverted);
      if (written < samplesConverted) {
        printError("Could not write data to audio sample buffer", written < 0 ? written : AVERROR(EIO));
        return false;
      }
      return true;
    }

    /// Updates this reader's session while it waits for the sink to take a frame.
    void keepSession() {
      thisBootMs = Util::bootMS();
      stats();
    }

    /// @brief Takes raw video buffer and encode it to create an output packet
    bool waitForSinkPacketSlot() {
      uint64_t sleepTime = Util::getMicros();
      std::unique_lock<std::mutex> lk(avMutex);
      waitKeepingSession(lk, avCV, []() { return !frameReady || !conf.is_active || !co.is_active; },
                         [this]() { keepSession(); });
      totalSourceSleep += Util::getMicros(sleepTime);
      return conf.is_active && co.is_active;
    }

    void queueFrameTime(uint64_t frameTime) {
      std::lock_guard<std::mutex> lk(avMutex);
      frameTimes.push_back(frameTime);
    }

    int audioOutputChannels() {
      if (!context_out) { return 0; }
#if (LIBAVUTIL_VERSION_MAJOR < 57 || (LIBAVUTIL_VERSION_MAJOR == 57 && LIBAVUTIL_VERSION_MINOR < 24))
      return context_out->channels;
#else
        return context_out->ch_layout.nb_channels;
#endif
    }

    int audioEncoderFrameSize() {
      if (!context_out) { return 0; }
      if (context_out->frame_size) { return context_out->frame_size; }
      return context_out->time_base.den / 50;
    }

    bool audioEncoderAcceptsPartialFrame() {
      if (!codec_out) { return false; }
      uint32_t caps = codec_out->capabilities;
#ifdef AV_CODEC_CAP_VARIABLE_FRAME_SIZE
      if (caps & AV_CODEC_CAP_VARIABLE_FRAME_SIZE) { return true; }
#endif
#ifdef AV_CODEC_CAP_SMALL_LAST_FRAME
      if (caps & AV_CODEC_CAP_SMALL_LAST_FRAME) { return true; }
#endif
      return false;
    }

    void queueEncodedAudioPacket() {
      uint64_t outputTime = sendPacketTime;
      if (packet_out->pts != AV_NOPTS_VALUE) {
        int64_t offsetMs = (packet_out->pts * 1000 * context_out->time_base.num) / context_out->time_base.den;
        if (offsetMs < 0) {
          uint64_t negOffset = (uint64_t)(-offsetMs);
          outputTime = negOffset > sendPacketTime ? 0 : sendPacketTime - negOffset;
        } else {
          outputTime = sendPacketTime + (uint64_t)offsetMs;
        }
      }
      {
        std::lock_guard<std::mutex> lk(avMutex);
        frameTimes.push_back(outputTime);
        outputFrameCount = (char *)packet_out->pts;
        frameReady = true;
      }
      avCV.notify_all();
    }

    bool receiveEncodedAudioPackets() {
      while (conf.is_active && co.is_active) {
        if (!waitForSinkPacketSlot()) { return false; }
        int ret = avcodec_receive_packet(context_out, packet_out);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { return true; }
        if (ret < 0) {
          printError("Unable to receive encoded audio packet", ret);
          return false;
        }
        queueEncodedAudioPacket();
      }
      return false;
    }

    bool sendAudioFrameFromFifo(int samplesToRead, int frameSamples) {
      if (!audioBuffer || !frameConverted || !context_out || samplesToRead <= 0 || frameSamples <= 0) { return false; }
      int channels = audioOutputChannels();
      if (!channels) { return false; }
      int ret = av_frame_make_writable(frameConverted);
      if (ret < 0) {
        printError("Could not make audio frame writable", ret);
        return false;
      }
      frameConverted->nb_samples = frameSamples;
      if (av_audio_fifo_read(audioBuffer, (void **)frameConverted->data, samplesToRead) < samplesToRead) {
        FAIL_MSG("Could not read data from audio buffer");
        return false;
      }
      if (frameSamples > samplesToRead) {
        ret = av_samples_set_silence(frameConverted->data, samplesToRead, frameSamples - samplesToRead, channels,
                                     context_out->sample_fmt);
        if (ret < 0) {
          printError("Could not pad final audio frame", ret);
          return false;
        }
      }
      frameConverted->pts = pts;
      pts += samplesToRead;
      ret = avcodec_send_frame(context_out, frameConverted);
      if (ret < 0) {
        printError("Unable to send frame to the encoder", ret);
        return false;
      }
      return receiveEncodedAudioPackets();
    }

    bool receiveEncodedVideoPackets() {
      while (conf.is_active && co.is_active) {
        if (!waitForSinkPacketSlot()) { return false; }
        int ret = avcodec_receive_packet(context_out, packet_out);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) { return true; }
        if (ret < 0) {
          printError("Unable to receive encoded video packet", ret);
          return false;
        }
        {
          std::lock_guard<std::mutex> lk(avMutex);
          if (frameTimes.empty()) {
            uint64_t frameDuration = inFpks ? (1000000 / inFpks) : 0;
            frameTimes.push_back(statSinkMs + frameDuration);
          }
          ++outputFrameCount;
          frameReady = true;
        }
        avCV.notify_all();
      }
      return false;
    }

    void flushVideoEncoder() {
      if (!isVideo || !context_out || !codec_out) { return; }
      INFO_MSG("Flushing %s encoder", codecOut.c_str());
      int ret = avcodec_send_frame(context_out, NULL);
      if (ret == AVERROR_EOF) { return; }
      if (ret < 0 && ret != AVERROR(EAGAIN)) {
        printError("Unable to flush video encoder", ret);
        return;
      }
      receiveEncodedVideoPackets();
    }

    void flushVideoDecoder() {
      if (!isVideo || !context_in) { return; }
      INFO_MSG("Flushing %s decoder", codecIn.c_str());
      int ret = avcodec_send_packet(context_in, NULL);
      if (ret == AVERROR_EOF) { return; }
      if (ret < 0 && ret != AVERROR(EAGAIN)) {
        const AVPixFmtDescriptor *format = av_pix_fmt_desc_get(context_in->pix_fmt);
        if (format && (format->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
          recoverVideoDecoder();
        } else {
          failVideoDecoder("Could not flush video decoder");
        }
        return;
      }

      uint64_t frameDuration = inFpks ? (1000000 / inFpks) : 0;
      uint64_t flushTime = statSinkMs ? statSinkMs : statSourceMs;
      while (conf.is_active && co.is_active) {
        uint64_t decodeStart = Util::getMicros();
        if (!receiveDecodedFrame()) { break; }
        uint64_t transformStart = Util::getMicros();
        if (decodedFrameTimestamped) {
          flushTime = thisTime;
        } else {
          if (frameDuration) { flushTime += frameDuration; }
          thisTime = flushTime;
        }
        if (!transformVideoFrame()) { break; }
        uint64_t encodeStart = Util::getMicros();
        if (context_out) {
          encodeVideo();
        } else {
          sendRawVideo();
        }
        totalDecode += transformStart - decodeStart;
        totalTransform += encodeStart - transformStart;
        totalEncode += Util::getMicros(encodeStart);
      }
    }

    void flushAudioResampler() {
      if (isVideo || !resampleContext || !audioBuffer || !frameConverted || !context_out) { return; }
      INFO_MSG("Flushing audio resampler");
      while (conf.is_active && co.is_active) {
        int prepared = prepareAudioResampleFrame(frameConverted, resampledSampleCount, context_out, resampleContext, 0);
        if (prepared < 0) {
          printError("Could not allocate resampler tail buffer", prepared);
          return;
        }
        int samplesConverted = swr_convert(resampleContext, frameConverted->extended_data, resampledSampleCount, NULL, 0);
        if (samplesConverted == 0) { return; }
        if (samplesConverted < 0) {
          printError("Could not flush audio resampler", samplesConverted);
          return;
        }
        if (av_audio_fifo_write(audioBuffer, (void **)frameConverted->extended_data, samplesConverted) < samplesConverted) {
          FAIL_MSG("Could not write resampler tail to audio buffer");
          return;
        }
        encodeAudio();
      }
    }

    void flushAudioEncoder() {
      if (isVideo || !context_out || !codec_out || !audioBuffer || !frameConverted) { return; }
      int reqSize = audioEncoderFrameSize();
      if (reqSize <= 0) { return; }

      while (av_audio_fifo_size(audioBuffer) >= reqSize) {
        if (!sendAudioFrameFromFifo(reqSize, reqSize)) { return; }
      }

      int remaining = av_audio_fifo_size(audioBuffer);
      if (remaining > 0) {
        int frameSamples = remaining;
        if (!audioEncoderAcceptsPartialFrame() && remaining < reqSize) { frameSamples = reqSize; }
        if (!sendAudioFrameFromFifo(remaining, frameSamples)) { return; }
      }

      INFO_MSG("Flushing %s encoder", codecOut.c_str());
      int ret = avcodec_send_frame(context_out, NULL);
      if (ret == AVERROR_EOF) { return; }
      if (ret < 0 && ret != AVERROR(EAGAIN)) {
        printError("Unable to flush audio encoder", ret);
        return;
      }
      receiveEncodedAudioPackets();
    }

    void flushAudioDecoder() {
      if (isVideo || !context_in) { return; }
      INFO_MSG("Flushing %s decoder", codecIn.c_str());
      int ret = avcodec_send_packet(context_in, NULL);
      if (ret == AVERROR_EOF) { return; }
      if (ret < 0 && ret != AVERROR(EAGAIN)) {
        printError("Unable to flush audio decoder", ret);
        return;
      }

      while (conf.is_active && co.is_active) {
        uint64_t decodeStart = Util::getMicros();
        if (!receiveDecodedFrame()) { break; }
        inputFrameCount += frame_RAW->nb_samples;
        if (sourceTrackIdx != INVALID_TRACK_ID && M.getRate(sourceTrackIdx) &&
            sendPacketTime + (((size_t)inputFrameCount) * 1000) / M.getRate(sourceTrackIdx) < statSourceMs) {
          sendPacketTime += statSourceMs - (sendPacketTime + (((size_t)inputFrameCount) * 1000) / M.getRate(sourceTrackIdx));
        }
        uint64_t transformStart = Util::getMicros();
        if (!allocateAudioEncoder()) {
          failAudioEncoder();
          break;
        }
        if (!transformAudioFrame()) { break; }
        uint64_t encodeStart = Util::getMicros();
        encodeAudio();
        totalDecode += transformStart - decodeStart;
        totalTransform += encodeStart - transformStart;
        totalEncode += Util::getMicros(encodeStart);
      }
      flushAudioResampler();
    }

    void encodeVideo(){
      while (context_out && frameConverted) {
        frameConverted->pict_type = AV_PICTURE_TYPE_P;
        frameConverted->pts = pts;
        const AVFrame *prepared = frameConverted;
        int result = frameInHW ? prepareHardwareEncodeFrame(frameConverted, context_out, frameInHW, prepared) : 0;
        const bool uploadFailed = result < 0;
        if (result >= 0) { result = avcodec_send_frame(context_out, prepared); }
        if (result == AVERROR(EAGAIN)) {
          if (!receiveEncodedVideoPackets()) { return; }
          continue;
        }
        if (result >= 0) { break; }
        printError(uploadFailed ? "Unable to prepare encoder hardware frame" : "Unable to send frame to the encoder", result);
        if (nextEncoderCandidate >= encoderCandidates.size()) {
          config->is_active = false;
          Util::logExitReason(ER_PROCESS_SPECIFIC, uploadFailed ? "error preparing encoder hardware frame" : "error encoding frame");
          return;
        }
        AVFrame *retry = av_frame_clone(frameConverted);
        if (!retry) {
          failVideoDecoder("Could not retain video frame for encoder fallback");
          return;
        }
        if (!waitForSinkPacketSlot()) {
          av_frame_free(&retry);
          return;
        }
        // Finish queued packets before the sink observes the replacement encoder's headers.
        flushVideoEncoder();
        if (!waitForSinkPacketSlot()) {
          av_frame_free(&retry);
          return;
        }
        frameTimes.clear();
        av_frame_free(&frameInHW);
        avcodec_free_context(&context_out);
        softFormat = AV_PIX_FMT_NONE;
        allocateVideoEncoder();
        if (!context_out) {
          av_frame_free(&retry);
          return;
        }
        videoTransform.reset();
        frameConverted = videoTransform.apply(retry, softFormat == AV_PIX_FMT_NONE ? context_out->pix_fmt : softFormat,
                                              context_out->width, context_out->height, Orientation());
        av_frame_free(&retry);
        if (!frameConverted) {
          failVideoDecoder("Could not convert video frame for encoder fallback");
          return;
        }
        frameConverted->quality = FF_QP2LAMBDA * opt["quality"].asInt();
      }
      if (!context_out || !frameConverted) { return; }
      ++pts;
      queueFrameTime(thisTime);
      publishedVideoFrame = true;
      lastPublishedVideoTime = thisTime;
      receiveEncodedVideoPackets();
    }

    /// @brief Takes raw audio buffer and encode it to create an output packet
    void encodeAudio(){
      int reqSize = audioEncoderFrameSize();
      if (reqSize <= 0) { return; }
      // Check if we have enough samples to fill a frame
      if (av_audio_fifo_size(audioBuffer) < reqSize){
        HIGH_MSG("Encoder requires more audio samples...");
        return;
      }
      while (av_audio_fifo_size(audioBuffer) >= reqSize){
        if (!sendAudioFrameFromFifo(reqSize, reqSize)) { return; }
      }
    }

    /// @brief Sends RAW video frames to the output using `ptr` rather than going through LibAV's contexts
    void sendRawVideo(){
      // DTSC raw-video packets have no stride field, so emit canonical tightly packed planes
      // even when LibAV allocated aligned source rows.
      int sizeNeeded = av_image_get_buffer_size((AVPixelFormat)frameConverted->format, frameConverted->width, frameConverted->height, 1);
      int bytes = 0;
      {
        uint64_t sleepTime = Util::getMicros();
        std::unique_lock<std::mutex> lk(avMutex);
        // The sink thread buffers the previous frame straight from ptr: write the next one only
        // once it took that one.
        waitKeepingSession(lk, avCV, [this]() { return !frameReady || !config->is_active; }, [this]() { keepSession(); });
        totalSourceSleep += Util::getMicros(sleepTime);
        ptr.allocate(sizeNeeded);
        ptr.truncate(0);
        bytes = av_image_copy_to_buffer((uint8_t *)(char *)ptr, ptr.rsize(), frameConverted->data, frameConverted->linesize,
                                        (AVPixelFormat)frameConverted->format, frameConverted->width, frameConverted->height, 1);
        if (bytes > 0) {
          rawVideoWidth = frameConverted->width;
          rawVideoHeight = frameConverted->height;
          // Adjust ptr size to how many bytes were actually written
          ptr.append(0, bytes);
          frameTimes.push_back(thisTime);
          ++outputFrameCount;
          frameReady = true;
        }
      }
      if (bytes > 0) { avCV.notify_all(); }
    }

    void sendNext(){
      // Wait for the other side to process the last frame that was ready for buffering
      if (!config->is_active){return;}
      uint64_t callStart = Util::getMicros();
      if (lastSendNextEnd) { totalSourceSleep += callStart - lastSendNextEnd; }

      {
        std::lock_guard<std::mutex> guard(statsMutex);
        if (pData["source_tracks"].size() != userSelect.size()){
          pData["source_tracks"].null();
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            pData["source_tracks"].append((uint64_t)it->first);
          }
        }
        if (codecIn.size() && pData["source_codec"].asStringRef() != codecIn){pData["source_codec"] = codecIn;}
        sourceTrackIdx = thisIdx;
      }

      sourceProgress.observe(thisTime);
      if (thisTime > statSourceMs){statSourceMs = thisTime;}

      // Keyframe only mode for MJPEG output
      if (codecOut == "JPEG"){
        ++skippedFrames;
        if(!thisPacket.getFlag("keyframe") || skippedFrames < Mist::opt["gopsize"].asInt()){
          {
            uint64_t sleepTime = Util::getMicros();
            std::unique_lock<std::mutex> lk(avMutex);
            waitKeepingSession(lk, avCV, [this]() { return !frameReady || !config->is_active; },
                               [this]() { keepSession(); });
            totalSourceSleep += Util::getMicros(sleepTime);
            frameTimes.push_back(thisTime);
            skipPacket = true;
            ++outputFrameCount;
            frameReady = true;
          }
          avCV.notify_all();
          lastSendNextEnd = Util::getMicros();
          return;
        }
        skippedFrames = 0;
        skipPacket = false;
      }

      needsLookAhead = 0;
      maxSkipAhead = 0;
      realTime = 0;
      if (!sendFirst){
        sendPacketTime = thisTime;
        sendFirst = true;
      }
      // bootMsOffset may change; we should pull in those changes, too
      bootMsOffset = M.getBootMsOffset();

      // Retrieve packet buffer pointers
      size_t dataLen = 0;
      char *dataPointer = 0;
      thisPacket.getString("data", dataPointer, dataLen);
      totalInputBytes += dataLen;

      // Allocate encoding/decoding contexts and decode the input if not RAW
      if (isVideo) {
        // Draining the decoder outlives source selection, so queued frames use the last packet's orientation.
        sourceRotation = M.getRotation(thisIdx);
        sourceMirror = M.getMirror(thisIdx);
        allocateVideoEncoder();
        if (!configVideoDecoder()) {
          lastSendNextEnd = Util::getMicros();
          return;
        }
        uint64_t startTime = Util::getMicros();
        if (!decodeVideoFrame(thisData, thisDataLen)) {
          lastSendNextEnd = Util::getMicros();
          return;
        }
        uint64_t decodeTime = Util::getMicros();
        if (!transformVideoFrame()) {
          lastSendNextEnd = Util::getMicros();
          return;
        }
        uint64_t transformTime = Util::getMicros();
        totalDecode += decodeTime - startTime;
        totalTransform += transformTime - decodeTime;

        inFpks = M.getFpks(thisIdx);
        if (!inFpks) { inFpks = M.getEfpks(thisIdx); }
      } else {
        if (!configAudioDecoder()) {
          lastSendNextEnd = Util::getMicros();
          return;
        }
        // Since PCM has a 'codec' in LibAV, handle all decoding using the generic function
        if (!decodeFrame(thisData, thisDataLen)) {
          lastSendNextEnd = Util::getMicros();
          return;
        }
        do {
          inputFrameCount += frame_RAW->nb_samples;
          const unsigned int rate = frame_RAW->sample_rate ? frame_RAW->sample_rate : M.getRate(thisIdx);
          if (!rate) {
            ERROR_MSG("Decoded audio has no sample rate");
            break;
          }
          if (sendPacketTime + (((size_t)inputFrameCount) * 1000) / rate < thisTime) {
            sendPacketTime += thisTime - (sendPacketTime + (((size_t)inputFrameCount) * 1000) / rate);
          }
          if (!allocateAudioEncoder()) {
            failAudioEncoder();
            break;
          }
          if (!transformAudioFrame()) { break; }
          encodeAudio();
        } while (config->is_active && receiveDecodedFrame());
        lastSendNextEnd = Util::getMicros();
        return;
      }

      // If the output is RAW, immediately send it to the output using `ptr` rather than going through LibAV's contexts
      if (!context_out && isVideo){
        sendRawVideo();
        lastSendNextEnd = Util::getMicros();
        return;
      }

      // If the output was not RAW, encode the RAW buffers
      if (isVideo){
        uint64_t startTime = Util::getMicros();
        encodeVideo();
        totalEncode += Util::getMicros(startTime);
      }else{
        encodeAudio();
      }
      lastSendNextEnd = Util::getMicros();
    }
  };

  /// check source, sink, source_track, codec, bitrate, flags  and process options.
  bool ProcAV::CheckConfig(){
    // Check generic configuration variables
    if (!opt.isMember("source") || !opt["source"] || !opt["source"].isString()){
      FAIL_MSG("invalid source in config!");
      return false;
    }

    if (!opt.isMember("sink") || !opt["sink"] || !opt["sink"].isString()){
      INFO_MSG("No sink explicitly set, using source as sink");
    }

    return true;
  }

  void ProcAV::Run(){
    uint64_t lastProcUpdate = Util::bootSecs();
    {
      std::lock_guard<std::mutex> guard(statsMutex);
      pStat["proc_status_update"]["id"] = getpid();
      pStat["proc_status_update"]["proc"] = "AV";
    }
    uint64_t startTime = Util::bootSecs();
    processStartTime = startTime;
    uint64_t encPrevTime = 0;
    uint64_t encPrevCount = 0;
    // Previous-window snapshots for pressure derivation
    uint64_t prevWork = 0, prevSrcWait = 0;
    uint64_t prevSourceProgressForRate = 0, prevSinkProgressForRate = 0;
    uint64_t prevUpdateBootMs = Util::bootMS();
    uint32_t capacitySamples = 0;
    while (conf.is_active && co.is_active){
      Util::sleep(200);
      if (lastProcUpdate + 1 <= Util::bootSecs()) {
        std::lock_guard<std::mutex> guard(statsMutex);
        pData["active_seconds"] = (Util::bootSecs() - startTime);
        pData["ainfo"]["sourceTime"] = statSourceMs;
        pData["ainfo"]["sinkTime"] = statSinkMs;
        pData["ainfo"]["inFrames"] = (uint64_t)inputFrameCount;
        pData["ainfo"]["outFrames"] = (uint64_t)outputFrameCount;
        if ((uint64_t)inputFrameCount){
          pData["ainfo"]["decodeTime"] = totalDecode / (uint64_t)inputFrameCount / 1000;
          pData["ainfo"]["transformTime"] = totalTransform / (uint64_t)inputFrameCount / 1000;
          pData["ainfo"]["sinkSleepTime"] = totalSinkSleep / (uint64_t)inputFrameCount / 1000;
          pData["ainfo"]["sourceSleepTime"] = totalSourceSleep / (uint64_t)inputFrameCount / 1000;
        }
        if ((uint64_t)outputFrameCount > encPrevCount){
          pData["ainfo"]["encodeTime"] = (totalEncode - encPrevTime) / (((uint64_t)outputFrameCount)-encPrevCount) / 1000;
          encPrevTime = totalEncode;
          encPrevCount = (uint64_t)outputFrameCount;
        }
        if (codec_out){
          pData["ainfo"]["encoder"] = codec_out->long_name;
        }else{
          pData["ainfo"]["encoder"] = "None (raw)";
        }
        if (codec_in){
          pData["ainfo"]["decoder"] = codec_in->long_name;
        }else{
          pData["ainfo"]["decoder"] = "None (raw)";
        }
        pData["ainfo"]["scaler"] = scaler;
        Util::sendUDPApi(pStat);
        // Write timing stats + normalized pressure to shm for InputBuffer rate control
        if (procStatsPage.mapped && ProcState::isValid(procStatsPage)) {
          ProcState *s = (ProcState *)procStatsPage.mapped;
          uint64_t curWork = totalDecode + totalEncode + totalTransform;
          uint64_t curSrcWait = totalSourceSleep;
          uint64_t curSnkWait = totalSinkSleep;
          uint64_t nowBootMs = Util::bootMS();

          // Pressure: derived from processor work versus source-side waiting.
          // totalSinkSleep is the sink thread waiting for the encoder to hand
          // it a frame: that is idle time, not output backpressure, and must
          // not reduce the estimated processing capacity.
          uint8_t reason = PRC_REASON_UNKNOWN;
          uint16_t pressureQ = 0;
          uint64_t dWork = curWork - prevWork;
          uint64_t dSrc = curSrcWait - prevSrcWait;
          uint64_t dTotal = dWork + dSrc;
          if (dTotal > 0) {
            double srcRatio = (double)dSrc / (double)dTotal;
            double workRatio = (double)dWork / (double)dTotal;
            auto mapPressure = [](double ratio) -> double {
              if (ratio <= 0.5) return 0.0;
              double p = (ratio - 0.5) * 2.0; // linear: 0.5 -> 0, 1.0 -> 1.0
              if (p < 0.0) p = 0.0;
              if (p > 1.0) p = 1.0;
              return p;
            };
            // Pick the dominant bottleneck signal.
            if (workRatio > 0.5) {
              reason = PRC_REASON_CPU;
              pressureQ = (uint16_t)(mapPressure(workRatio) * 65535.0);
            } else if (srcRatio > 0.5) {
              reason = PRC_REASON_SOURCE_WAIT;
              pressureQ = 0;
            }
          }

          // Keep achieved input/output separate from capacity. Capacity uses
          // active processor work only and deliberately excludes both source
          // starvation and the sink thread's idle wait.
          uint32_t inputSpeedQ = 0, outputSpeedQ = 0, capacitySpeedQ = 0;
          uint64_t sourceTotal = sourceProgress.total();
          uint64_t sinkTotal = sinkProgress.total();
          uint64_t wallDeltaMs = (nowBootMs > prevUpdateBootMs) ? (nowBootMs - prevUpdateBootMs) : 0;
          if (wallDeltaMs > 0 && sourceTotal > prevSourceProgressForRate) {
            inputSpeedQ = ProcState::speedToQ16((double)(sourceTotal - prevSourceProgressForRate) / (double)wallDeltaMs);
          }
          if (wallDeltaMs > 0 && sinkTotal > prevSinkProgressForRate) {
            outputSpeedQ = ProcState::speedToQ16((double)(sinkTotal - prevSinkProgressForRate) / (double)wallDeltaMs);
            uint64_t activeUs = dWork;
            if (activeUs) {
              double capacity = (double)(sinkTotal - prevSinkProgressForRate) * 1000.0 / (double)activeUs;
              capacitySpeedQ = ProcState::speedToQ16(capacity);
            }
          }

          s->beginPublish();
          s->totalWork = curWork;
          s->totalSourceWait = curSrcWait;
          s->totalSinkWait = curSnkWait;
          s->totalExternalWait = 0;
          s->frameCount = (uint64_t)outputFrameCount;
          s->lastUpdateMs = nowBootMs;
          s->observedSpeedQ16_16 = outputSpeedQ;
          s->inputSpeedQ16_16 = inputSpeedQ;
          s->outputSpeedQ16_16 = outputSpeedQ;
          if (capacitySpeedQ) {
            ++capacitySamples;
            s->capacitySpeedQ16_16 = capacitySpeedQ;
            double capacity = (double)capacitySpeedQ / 65536.0;
            s->recommendedFeedQ16_16 = ProcState::speedToQ16(std::max(1.0, capacity * 0.85));
            s->flags |= PRC_FLAG_CAPACITY_VALID;
          }
          bool sourceLimited = (dTotal && dSrc * 2 > dTotal);
          bool processorLimited = pressureQ > (uint16_t)(0.7 * 65535.0);
          s->flags &= ~(PRC_FLAG_SOURCE_LIMITED | PRC_FLAG_PROCESSOR_LIMITED);
          if (sourceLimited) { s->flags |= PRC_FLAG_SOURCE_LIMITED; }
          if (processorLimited) { s->flags |= PRC_FLAG_PROCESSOR_LIMITED; }
          s->phase = capacitySamples >= 3 ? PRC_PHASE_READY : PRC_PHASE_MEASURING;
          s->confidenceQ0_16 = (uint16_t)std::min((uint32_t)65535, capacitySamples * 65535 / 3);
          s->pressureQ0_16 = pressureQ;
          s->canAcceptMore = 1;
          s->reasonCode = reason;
          s->queueDepth = 0;
          s->inflight = 0;
          s->retryCount = 0;
          s->primaryResource = isVideo && hwEncodeActive ? PRC_RESOURCE_GPU : PRC_RESOURCE_CPU;
          s->endPublish();

          prevWork = curWork;
          prevSrcWait = curSrcWait;
          prevSourceProgressForRate = sourceTotal;
          prevSinkProgressForRate = sinkTotal;
          prevUpdateBootMs = nowBootMs;
        }
        lastProcUpdate = Util::bootSecs();
        fireVirtualSegmentTrigger(false);
      }
    }
  }
}// namespace Mist

/// Fires PROCESS_AV_VIRTUAL_SEGMENT_COMPLETE trigger
void fireVirtualSegmentTrigger(bool isFinal) {
  std::string sinkName = pStat["proc_status_update"]["sink"].asString();
  if (!Triggers::shouldTrigger("PROCESS_AV_VIRTUAL_SEGMENT_COMPLETE", sinkName)) { return; }

  uint64_t deltaSecs = lastTriggerTime ? (Util::bootSecs() - lastTriggerTime) : (Util::bootSecs() - processStartTime);
  uint64_t decodeAvg = (uint64_t)inputFrameCount ? (totalDecode / (uint64_t)inputFrameCount) : 0;
  uint64_t transformAvg = (uint64_t)inputFrameCount ? (totalTransform / (uint64_t)inputFrameCount) : 0;
  uint64_t encodeAvg = (uint64_t)outputFrameCount ? (totalEncode / (uint64_t)outputFrameCount) : 0;

  // Calculate deltas for this trigger window
  uint64_t inFramesDelta = (uint64_t)inputFrameCount - prevInputFrameCount;
  uint64_t outFramesDelta = (uint64_t)outputFrameCount - prevOutputFrameCount;
  uint64_t inBytesDelta = totalInputBytes - prevInputBytes;
  uint64_t outBytesDelta = totalOutputBytes - prevOutputBytes;
  uint64_t sourceTotal = sourceProgress.total();
  uint64_t sinkTotal = sinkProgress.total();
  uint64_t sourceAdvancedMs = sourceTotal - prevSourceProgress;
  uint64_t sinkAdvancedMs = sinkTotal - prevSinkProgress;

  // Real-time factors (1.0 = real-time, 2.0 = 2x faster than real-time)
  double rtfIn = deltaSecs > 0 ? (double)sourceAdvancedMs / (deltaSecs * 1000.0) : 0;
  double rtfOut = deltaSecs > 0 ? (double)sinkAdvancedMs / (deltaSecs * 1000.0) : 0;
  int64_t pipelineLagMs = (int64_t)statSourceMs - (int64_t)statSinkMs;

  // Determine track type (audio vs video)
  bool audioTrack = context_out && context_out->sample_rate > 0;
  const char *trackType = audioTrack ? "audio" : "video";

  // Resolution (0 if not applicable)
  int inWidth = context_in ? context_in->width : 0;
  int inHeight = context_in ? context_in->height : 0;
  int outWidth = context_out ? context_out->width : 0;
  int outHeight = context_out ? context_out->height : 0;

  // FPS
  double outFpsMeasured = (deltaSecs > 0 && outFramesDelta > 0) ? (double)outFramesDelta / deltaSecs : 0;

  // Audio info (0 if not audio)
  int sampleRate = (context_out && context_out->sample_rate > 0) ? context_out->sample_rate : 0;
  int channels = 0;
  if (context_out && context_out->sample_rate > 0) {
#if (LIBAVUTIL_VERSION_MAJOR < 57 || (LIBAVUTIL_VERSION_MAJOR == 57 && LIBAVUTIL_VERSION_MINOR < 24))
    channels = context_out->channels;
#else
    channels = context_out->ch_layout.nb_channels;
#endif
  }

  // Measured output bitrate
  uint64_t outBitrateBps = deltaSecs > 0 ? (outBytesDelta * 8) / deltaSecs : 0;

  std::string payload = sinkName + "\n" + // 1. stream name
    std::string(trackType) + "\n" + // 2. track type (audio/video)
    JSON::Value(deltaSecs).asString() + "\n" + // 3. seconds since last trigger
    JSON::Value((uint64_t)inputFrameCount).asString() + "\n" + // 4. input frame count (cumulative)
    JSON::Value((uint64_t)outputFrameCount).asString() + "\n" + // 5. output frame count (cumulative)
    JSON::Value(inFramesDelta).asString() + "\n" + // 6. input frames this window
    JSON::Value(outFramesDelta).asString() + "\n" + // 7. output frames this window
    JSON::Value(inBytesDelta).asString() + "\n" + // 8. input bytes this window
    JSON::Value(outBytesDelta).asString() + "\n" + // 9. output bytes this window
    JSON::Value(decodeAvg).asString() + "\n" + // 10. decode µs/frame
    JSON::Value(transformAvg).asString() + "\n" + // 11. transform µs/frame
    JSON::Value(encodeAvg).asString() + "\n" + // 12. encode µs/frame
    std::string(codec_in ? codec_in->name : "none") + "\n" + // 13. input codec (short)
    std::string(codec_out ? codec_out->name : "none") + "\n" + // 14. output codec (short)
    JSON::Value(inWidth).asString() + "\n" + // 15. input width
    JSON::Value(inHeight).asString() + "\n" + // 16. input height
    JSON::Value(outWidth).asString() + "\n" + // 17. output width
    JSON::Value(outHeight).asString() + "\n" + // 18. output height
    JSON::Value(inFpks).asString() + "\n" + // 19. input fpks (frames per 1000s)
    JSON::Value(outFpsMeasured).asString() + "\n" + // 20. output fps measured
    JSON::Value(sampleRate).asString() + "\n" + // 21. sample rate (audio)
    JSON::Value(channels).asString() + "\n" + // 22. channels (audio)
    JSON::Value(statSourceMs).asString() + "\n" + // 23. source timestamp ms
    JSON::Value(statSinkMs).asString() + "\n" + // 24. sink timestamp ms
    JSON::Value(sourceAdvancedMs).asString() + "\n" + // 25. source advanced ms
    JSON::Value(sinkAdvancedMs).asString() + "\n" + // 26. sink advanced ms
    JSON::Value(rtfIn).asString() + "\n" + // 27. real-time factor in
    JSON::Value(rtfOut).asString() + "\n" + // 28. real-time factor out
    JSON::Value(pipelineLagMs).asString() + "\n" + // 29. pipeline lag ms
    JSON::Value(outBitrateBps).asString() + "\n" + // 30. output bitrate bps
    (isFinal ? "1" : "0"); // 31. is_final

  Triggers::doTrigger("PROCESS_AV_VIRTUAL_SEGMENT_COMPLETE", payload, sinkName);

  // Store current values for next delta calculation
  prevInputFrameCount = (uint64_t)inputFrameCount;
  prevOutputFrameCount = (uint64_t)outputFrameCount;
  prevInputBytes = totalInputBytes;
  prevOutputBytes = totalOutputBytes;
  prevSourceProgress = sourceTotal;
  prevSinkProgress = sinkTotal;
  lastTriggerTime = Util::bootSecs();
}

/// An exception escaping a worker thread terminates the process on SIGABRT without
/// a reason, and the buffer restarts it into the same failure. It is reported as
/// an unrecoverable exit instead, so the buffer stops restarting this process.
static void logThreadException(const char *thread, const std::exception & e) {
  FAIL_MSG("%s thread failed: %s", thread, e.what());
  procExit.log(ER_INTERNAL_ERROR, 2, "%s thread failed: %s", thread, e.what());
}

void sinkThread(){
  Util::nameThread("sinkThread");
  Mist::ProcessSink in(&co);
  Mist::sinkClass = &in;
  co.getOption("output", true).append("-");
  MEDIUM_MSG("Running sink thread...");
  int rc;
  try {
    rc = in.run();
  } catch (const std::exception & e) {
    logThreadException("Sink", e);
    rc = 2;
  }
  if (rc == 0) {
    procExit.logThreadFinished("Sink thread finished");
  } else {
    procExit.log(Util::mRExitReason ? Util::mRExitReason : ER_UNKNOWN, rc, "%s",
                 Util::exitReason[0] ? Util::exitReason : "Sink thread failed");
  }
  INFO_MSG("Stop sink thread");
  conf.is_active = false;
  avCV.notify_all();
}

namespace Mist {
  /// The input selection and output track of this configuration (see process_outputs.h).
  JSON::Value processDeclaration() {
    std::map<std::string, std::string> params;
    if (opt.isMember("track_select")) { params = selectionQuery(opt["track_select"].asString()); }
    ProcessSource::restrictSourceSelection(params);
    Util::Config scratch;
    JSON::Value sourceCapa;
    ProcessSource::init(&scratch, sourceCapa);
    JSON::Value declaration;
    declaration["select"] = declaredSelection(params, sourceCapa);
    declaration["outputs"].append(declaredOutput(outputTrackBase(), outputTrackMask()));
    return declaration;
  }
} // namespace Mist

void sourceThread(){
  Util::nameThread("sourceThread");
  JSON::Value capa;
  Mist::ProcessSource::init(&conf, capa);
  conf.getOption("streamname", true).append(Mist::opt["source"].c_str());
  JSON::Value opt;
  opt["arg"] = "string";
  opt["default"] = "";
  opt["arg_num"] = 1;
  conf.addOption("target", opt);
  conf.getOption("target", true).append("-");
  if (Mist::opt.isMember("track_select")) {
    conf.getOption("target", true).append("-?" + Mist::opt["track_select"].asString());
  }
  Socket::Connection S;
  Mist::ProcessSource out(S, conf, capa);
  MEDIUM_MSG("Running source thread...");
  int rc;
  try {
    rc = out.run();
    out.flushVideoDecoder();
    out.flushVideoEncoder();
    out.flushAudioDecoder();
    out.flushAudioEncoder();
    // Raw output has no encoder receive loop to wait for the final buffered frame.
    out.waitForSinkPacketSlot();
  } catch (const std::exception & e) {
    logThreadException("Source", e);
    rc = 2;
  }
  if (rc == 0) {
    procExit.logThreadFinished("Source thread finished");
  } else {
    procExit.log(Util::mRExitReason ? Util::mRExitReason : ER_UNKNOWN, rc, "%s",
                 Util::exitReason[0] ? Util::exitReason : "Source thread failed");
  }
  INFO_MSG("Stop source thread");
  co.is_active = false;
  avCV.notify_all();
}

/// \brief Custom log function for LibAV-related messages
/// \param level: Log level according to LibAV. Does not print if higher than global `av_logLevel`
void logcallback(void *ptr, int level, const char *fmt, va_list vl){
  if (level > av_logLevel){return;}
  static int print_prefix = 1;
  char line[1024];
  av_log_format_line(ptr, level, fmt, vl, line, sizeof(line), &print_prefix);
  std::string ll(line);
  if (ll.find("specified frame type") != std::string::npos || ll.find("rc buffer underflow") != std::string::npos ||
      ll.find("Loaded sym:") != std::string::npos || ll.find("Loaded lib:") != std::string::npos) {
    HIGH_MSG("LibAV: %s", line);
  } else {
    INFO_MSG("LibAV: %s", line);
  }
}

int main(int argc, char *argv[]){
  DTSC::trackValidMask = TRACK_VALID_INT_PROCESS;
  Util::Config config(argv[0]);
  Util::Config::binaryType = Util::PROCESS;

  // Initialize SHM early so exit reasons are available even for config errors.
  {
    char shmName[NAME_BUFFER_SIZE];
    snprintf(shmName, NAME_BUFFER_SIZE, SHM_PROC_STATE, getpid());
    procStatsPage.init(shmName, sizeof(ProcState), true, false);
    ProcState::initPage(procStatsPage);
  }

  JSON::Value capa;
  context_out = NULL;
  av_log_set_callback(logcallback);
  config.activate();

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
    opt["value"].append(0);
    config.addOption("json", opt);
    Mist::addDescribeOutputsOption(config);
  }

  capa["codecs"][0u][0u].append("YUYV");
  capa["codecs"][0u][0u].append("NV12");
  capa["codecs"][0u][0u].append("UYVY");
  capa["codecs"][0u][0u].append("I420");
  for (const std::string & codec : AVCodecMap::videoInputs()) { capa["codecs"][0u][0u].append(codec); }
  for (const std::string & codec : AVCodecMap::audioInputs()) { capa["codecs"][0u][0u].append(codec); }

  capa["ainfo"]["sinkTime"]["name"] = "Sink timestamp";
  capa["ainfo"]["sourceTime"]["name"] = "Source timestamp";
  capa["ainfo"]["child_pid"]["name"] = "Child process PID";
  capa["ainfo"]["cmd"]["name"] = "Child process command";
  capa["ainfo"]["inFrames"]["name"] = "Frames ingested";
  capa["ainfo"]["outFrames"]["name"] = "Frames outputted";
  capa["ainfo"]["decodeTime"]["name"] = "Decode time";
  capa["ainfo"]["sinkSleepTime"]["name"] = "Sink sleep time";
  capa["ainfo"]["sourceSleepTime"]["name"] = "Source sleep time";
  capa["ainfo"]["transformTime"]["name"] = "Transform time";
  capa["ainfo"]["encodeTime"]["name"] = "Encode time";
  capa["ainfo"]["decodeTime"]["unit"] = "ms / frame";
  capa["ainfo"]["transformTime"]["unit"] = "ms / frame";
  capa["ainfo"]["encodeTime"]["unit"] = "ms / frame";
  capa["ainfo"]["sourceSleepTime"]["unit"] = "ms / frame";
  capa["ainfo"]["sinkSleepTime"]["unit"] = "ms / frame";
  capa["ainfo"]["decoder"]["name"] = "Decoder";
  capa["ainfo"]["encoder"]["name"] = "Encoder";
  capa["ainfo"]["scaler"]["name"] = "Scaler";

  if (!(config.parseArgs(argc, argv))) {
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Failed to parse command-line arguments");
    return procExit.flush(procStatsPage);
  }
  if (config.getBool("json")){

    capa["name"] = "AV";
    capa["hrn"] = "Encoder: libav (ffmpeg library)";
    capa["desc"] = "Generic video encoder that directly integrates with the ffmpeg library rather than calling a binary and transmuxing twice";
    addGenericProcessOptions(capa);
    {
      JSON::Value & genopts = capa["optional"]["general_process_options"]["options"];

      genopts["track_select"]["name"] = "Source selector(s)";
      genopts["track_select"]["help"] = "What tracks to select for the input. Defaults to audio=all&video=all.";
      genopts["track_select"]["type"] = "string";
      genopts["track_select"]["validate"][0u] = "track_selector";
      genopts["track_select"]["default"] = "audio=all&video=all";
      genopts["track_select"]["sort"] = "a";
      genopts["track_select"]["display"] = "always";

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

    capa["required"]["x-LSP-kind"]["name"] = "Input type"; // human readable name of option
    capa["required"]["x-LSP-kind"]["help"] = "The type of input to use"; // extra information
    capa["required"]["x-LSP-kind"]["type"] = "select"; // type of input field to use
    capa["required"]["x-LSP-kind"]["select"][0u][0u] = "video"; // value of first select field
    capa["required"]["x-LSP-kind"]["select"][0u][1u] = "Video"; // label of first select field
    capa["required"]["x-LSP-kind"]["select"][1u][0u] = "audio";
    capa["required"]["x-LSP-kind"]["select"][1u][1u] = "Audio";
    capa["required"]["x-LSP-kind"]["sort"] = "a"; // sorting index
    capa["required"]["x-LSP-kind"]["influences"].append("codec"); // if this field changes, also update this field
    capa["required"]["x-LSP-kind"]["influences"].append("accel");
    capa["required"]["x-LSP-kind"]["influences"].append("quality");
    capa["required"]["x-LSP-kind"]["value"] = "video"; // preselect this value

    // use an array for this parameter, because there are two input field variations
    capa["required"]["codec"][0u]["name"] = "Target codec";
    capa["required"]["codec"][0u]["help"] = "Which codec to encode to";
    capa["required"]["codec"][0u]["type"] = "select";
    capa["required"]["codec"][0u]["select"][0u] = "AV1";
    capa["required"]["codec"][0u]["select"][1u] = "H264";
    capa["required"]["codec"][0u]["select"][2u] = "JPEG";
    capa["required"]["codec"][0u]["select"][3u][0u] = "UYVY";
    capa["required"]["codec"][0u]["select"][3u][1u] = "UYVY: Raw YUV 4:2:2 pixels";
    capa["required"]["codec"][0u]["select"][4u][0u] = "NV12";
    capa["required"]["codec"][0u]["select"][4u][1u] = "NV12: Raw YUV 4:2:0 pixels (recommended for ONNX)";
    capa["required"]["codec"][0u]["select"][5u][0u] = "I420";
    capa["required"]["codec"][0u]["select"][5u][1u] = "I420: Raw planar YUV 4:2:0 pixels";
    capa["required"]["codec"][0u]["select"][6u][0u] = "YUYV";
    capa["required"]["codec"][0u]["select"][6u][1u] = "YUYV: Raw YUV 4:2:2 pixels";
    capa["required"]["codec"][0u]["sort"] = "b";
    capa["required"]["codec"][0u]["value"] = "H264";
    capa["required"]["codec"][0u]["dependent"]["x-LSP-kind"] = "video"; // this field is only shown if x-LSP-kind is set to "video"
    capa["required"]["codec"][0u]["influences"].append("profile");
    capa["required"]["codec"][0u]["influences"].append("gopsize");

    capa["required"]["codec"][1u] = capa["required"]["codec"][0u];
    capa["required"]["codec"][1u]["select"].shrink(0); // empty the array
    capa["required"]["codec"][1u]["select"][0u] = "AAC";
    capa["required"]["codec"][1u]["select"][1u][0u] = "opus";
    capa["required"]["codec"][1u]["select"][1u][1u] = "Opus";
    capa["required"]["codec"][1u]["select"][2u] = "PCM";
    capa["required"]["codec"][1u]["value"] = "opus";
    capa["required"]["codec"][1u]["dependent"]["x-LSP-kind"] = "audio";
    capa["required"]["codec"][1u]["influences"].append("tune");

    for (const char *key : {"decode_threads", "encode_threads", "lookahead"}) {
      capa["optional"][key]["name"] = key;
      capa["optional"][key]["help"] = "Codec resources selected by VOD memory admission";
      capa["optional"][key]["type"] = "uint";
      capa["optional"][key]["min"] = std::string(key) == "lookahead" ? 0 : 1;
      capa["optional"][key]["max"] = std::string(key) == "lookahead" ? 250 : 64;
      capa["optional"][key]["display"] = "hidden";
    }

    capa["optional"]["accel"]["name"] = "Hardware acceleration";
    capa["optional"]["accel"]["help"] = "Control whether hardware acceleration is used or not";
    capa["optional"]["accel"]["type"] = "select";
    capa["optional"]["accel"]["select"][0u][0u] = "hw";
    capa["optional"]["accel"]["select"][0u][1u] = "Force enabled: abort if acceleration fails";
    capa["optional"]["accel"]["select"][1u][0u] = "sw";
    capa["optional"]["accel"]["select"][1u][1u] = "Software-only: do not attempt acceleration";
    capa["optional"]["accel"]["default"] = "Automatic: attempt acceleration, fallback to software";
    capa["optional"]["accel"]["sort"] = "a";
    capa["optional"]["accel"]["dependent"]["x-LSP-kind"] = "video"; // this field is only shown if x-LSP-kind is set to "video"

    capa["optional"]["bitrate"][0u]["name"] = "Bitrate";
    capa["optional"]["bitrate"][0u]["help"] = "Set the target bitrate in bits per second";
    capa["optional"]["bitrate"][0u]["type"] = "uint";
    capa["optional"]["bitrate"][0u]["default"] = 2000000;
    capa["optional"]["bitrate"][0u]["value"] = 8000000; // for EFG
    capa["optional"]["bitrate"][0u]["unit"][0u][0u] = "1";
    capa["optional"]["bitrate"][0u]["unit"][0u][1u] = "bit/s";
    capa["optional"]["bitrate"][0u]["unit"][1u][0u] = "1000";
    capa["optional"]["bitrate"][0u]["unit"][1u][1u] = "kbit/s";
    capa["optional"]["bitrate"][0u]["unit"][2u][0u] = "1000000";
    capa["optional"]["bitrate"][0u]["unit"][2u][1u] = "Mbit/s";
    capa["optional"]["bitrate"][0u]["unit"][3u][0u] = "1000000000";
    capa["optional"]["bitrate"][0u]["unit"][3u][1u] = "Gbit/s";
    capa["optional"]["bitrate"][0u]["sort"] = "b";
    capa["optional"]["bitrate"][0u]["dependent"]["x-LSP-kind"] = "video"; // this field is only shown if x-LSP-kind is set to "video"
    capa["optional"]["bitrate"][0u]["dependent_not"]["codec"].append("JPEG"); // this field should not be shown if codec is set to "JPEG"
    capa["optional"]["bitrate"][0u]["dependent_not"]["codec"].append("UYVY"); // this field should not be shown if codec is set to "UYVY"
    capa["optional"]["bitrate"][0u]["dependent_not"]["codec"].append("YUYV");
    capa["optional"]["bitrate"][0u]["dependent_not"]["codec"].append("NV12");
    capa["optional"]["bitrate"][0u]["dependent_not"]["codec"].append("I420");
    capa["optional"]["bitrate"][0u]["display"] = "always";

    capa["optional"]["bitrate"][1u] = capa["optional"]["bitrate"][0u];
    capa["optional"]["bitrate"][1u]["value"] = 128000;
    capa["optional"]["bitrate"][1u]["unit"].truncate(2); // keep only bit/s and kbit/s
    capa["optional"]["bitrate"][1u]["dependent"]["x-LSP-kind"] = "audio"; // this field is only shown if x-LSP-kind is set to "audio"
    capa["optional"]["bitrate"][1u]["dependent_not"]["codec"] = "PCM"; // do not show this field if the codec is PCM
    capa["optional"]["bitrate"][1u]["display"] = "always";

    capa["optional"]["resolution"]["name"] = "resolution";
    capa["optional"]["resolution"]["help"] = "Resolution of the output stream, e.g. 1920x1080";
    capa["optional"]["resolution"]["type"] = "str";
    capa["optional"]["resolution"]["default"] = "keep source resolution";
    capa["optional"]["resolution"]["sort"] = "c";
    capa["optional"]["resolution"]["dependent"]["x-LSP-kind"] = "video";
    capa["optional"]["resolution"]["display"] = "always";

    capa["optional"]["framerate"]["name"] = "Frame rate";
    capa["optional"]["framerate"]["help"] = "Declared frame rate of target stream, copy input frame rate if unset";
    capa["optional"]["framerate"]["type"] = "str";
    capa["optional"]["framerate"]["default"] = "";
    capa["optional"]["framerate"]["sort"] = "ca";
    capa["optional"]["framerate"]["dependent"]["x-LSP-kind"] = "video";
    capa["optional"]["framerate"]["display"] = "always";

    /* gopsize field for any video codec: */
    capa["optional"]["gopsize"][0u]["name"] = "GOP Size";
    capa["optional"]["gopsize"][0u]["help"] = "Amount of frames before a new keyframe is sent.";
    capa["optional"]["gopsize"][0u]["type"] = "uint";
    capa["optional"]["gopsize"][0u]["default"] = 40;
    capa["optional"]["gopsize"][0u]["value"] = 30; // for EFG
    capa["optional"]["gopsize"][0u]["sort"] = "d";
    capa["optional"]["gopsize"][0u]["dependent"]["x-LSP-kind"] = "video"; // show this field when the input type is video
    capa["optional"]["gopsize"][0u]["dependent_not"]["codec"] = "JPEG"; // do not show this field if the codec is JPEG
    /* gopsize for jpeg */
    capa["optional"]["gopsize"][1u] = capa["optional"]["gopsize"][0u];
    capa["optional"]["gopsize"][1u]["help"] = "The minimum amount of frames between images.";
    capa["optional"]["gopsize"][1u].removeMember("dependent_not");
    capa["optional"]["gopsize"][1u]["dependent"]["codec"] = "JPEG"; //*do* show this field if the codec is jpeg

    capa["optional"]["preset"]["name"] = "Encode preset";
    capa["optional"]["preset"]["help"] = "Preset for encoding speed and compression ratio";
    capa["optional"]["preset"]["type"] = "select";
    capa["optional"]["preset"]["select"][0u][0u] = "ultrafast";
    capa["optional"]["preset"]["select"][0u][1u] = "ultrafast";
    capa["optional"]["preset"]["select"][1u][0u] = "superfast";
    capa["optional"]["preset"]["select"][1u][1u] = "superfast";
    capa["optional"]["preset"]["select"][2u][0u] = "veryfast";
    capa["optional"]["preset"]["select"][2u][1u] = "veryfast";
    capa["optional"]["preset"]["select"][3u][0u] = "faster";
    capa["optional"]["preset"]["select"][3u][1u] = "faster";
    capa["optional"]["preset"]["select"][4u][0u] = "fast";
    capa["optional"]["preset"]["select"][4u][1u] = "fast";
    capa["optional"]["preset"]["select"][5u][0u] = "medium";
    capa["optional"]["preset"]["select"][5u][1u] = "medium";
    capa["optional"]["preset"]["select"][6u][0u] = "slow";
    capa["optional"]["preset"]["select"][6u][1u] = "slow";
    capa["optional"]["preset"]["select"][7u][0u] = "slower";
    capa["optional"]["preset"]["select"][7u][1u] = "slower";
    capa["optional"]["preset"]["select"][8u][0u] = "veryslow";
    capa["optional"]["preset"]["select"][8u][1u] = "veryslow";
    capa["optional"]["preset"]["default"] = "faster";
    capa["optional"]["preset"]["sort"] = "e";
    capa["optional"]["preset"]["dependent"]["codec"] = "H264";

    capa["optional"]["profile"][0u]["name"] = "Encode profile";
    capa["optional"]["profile"][0u]["help"] = "Select encoding profile";
    capa["optional"]["profile"][0u]["type"] = "select";
    capa["optional"]["profile"][0u]["select"][0u][0u] = "main";
    capa["optional"]["profile"][0u]["select"][0u][1u] = "Main";
    capa["optional"]["profile"][0u]["select"][1u][0u] = "baseline";
    capa["optional"]["profile"][0u]["select"][1u][1u] = "Baseline";
    capa["optional"]["profile"][0u]["select"][2u][0u] = "high";
    capa["optional"]["profile"][0u]["select"][2u][1u] = "High";
    capa["optional"]["profile"][0u]["default"] = "high";
    capa["optional"]["profile"][0u]["sort"] = "f";
    capa["optional"]["profile"][0u]["dependent"]["codec"] = "H264";

    capa["optional"]["profile"][1u] = capa["optional"]["profile"][0u];
    capa["optional"]["profile"][1u]["select"].shrink(0);
    capa["optional"]["profile"][1u]["select"][0u][0u] = "low";
    capa["optional"]["profile"][1u]["select"][0u][1u] = "Low complexity";
    capa["optional"]["profile"][1u]["select"][1u][0u] = "main";
    capa["optional"]["profile"][1u]["select"][1u][1u] = "Main";
    capa["optional"]["profile"][1u]["select"][2u][0u] = "he";
    capa["optional"]["profile"][1u]["select"][2u][1u] = "High efficiency";
    capa["optional"]["profile"][1u]["default"] = "low";
    capa["optional"]["profile"][1u]["dependent"]["codec"] = "AAC";

    capa["optional"]["tune"]["name"] = "Encode tuning";
    capa["optional"]["tune"]["help"] = "Set the encode tuning";
    capa["optional"]["tune"]["type"] = "select";
    capa["optional"]["tune"]["select"][0u][0u] = "zerolatency";
    capa["optional"]["tune"]["select"][0u][1u] = "Low latency (balanced performance/quality)";
    capa["optional"]["tune"]["select"][1u][0u] = "zerolatency-lq";
    capa["optional"]["tune"]["select"][1u][1u] = "Low latency (focus on performance)";
    capa["optional"]["tune"]["select"][2u][0u] = "zerolatency-hq";
    capa["optional"]["tune"]["select"][2u][1u] = "Low latency (focus on quality)";
    capa["optional"]["tune"]["select"][3u][0u] = "animation";
    capa["optional"]["tune"]["select"][3u][1u] = "Cartoon-like content";
    capa["optional"]["tune"]["select"][4u][0u] = "film";
    capa["optional"]["tune"]["select"][4u][1u] = "Movie-like content";
    capa["optional"]["tune"]["default"] = "No tuning (generic)";
    capa["optional"]["tune"]["value"] = "zerolatency-lq"; // for EFG
    capa["optional"]["tune"]["sort"] = "g";
    capa["optional"]["tune"]["dependent"]["codec"] = "H264";

    capa["optional"]["max_channels"]["name"] = "Maximum audio channels";
    capa["optional"]["max_channels"]["help"] =
      "Downmix audio with more channels than this limit; zero preserves the source layout";
    capa["optional"]["max_channels"]["type"] = "uint";
    capa["optional"]["max_channels"]["min"] = 0;
    capa["optional"]["max_channels"]["max"] = 16;
    capa["optional"]["max_channels"]["dependent"]["x-LSP-kind"] = "audio";

    capa["optional"]["sample_rate"][0u]["name"] = "Sample rate";
    capa["optional"]["sample_rate"][0u]["help"] = "Output sample rate in Hz (by default copies input rate if possible)";
    capa["optional"]["sample_rate"][0u]["type"] = "uint";

    capa["optional"]["sample_rate"][0u]["min"] = 0;
    capa["optional"]["sample_rate"][0u]["unit"][0u][0u] = "1";
    capa["optional"]["sample_rate"][0u]["unit"][0u][1u] = "Hz";
    capa["optional"]["sample_rate"][0u]["unit"][1u][0u] = "1000";
    capa["optional"]["sample_rate"][0u]["unit"][1u][1u] = "kHz";
    capa["optional"]["sample_rate"][0u]["dependent"]["codec"] = "AAC";

    capa["optional"]["sample_rate"][1u] = capa["optional"]["sample_rate"][0u];
    capa["optional"]["sample_rate"][1u]["value"] = 48000;
    capa["optional"]["sample_rate"][1u]["dependent"]["codec"] = "PCM";
    capa["optional"]["sample_rate"][0u]["placeholder"] = "Keep sample rate of source track"; // AAC only
    capa["optional"]["sample_rate"][0u]["max"] = 96000; // AAC only

    capa["optional"]["quality"]["name"] = "Quality";
    capa["optional"]["quality"]["help"] = "Similar to the `qscale` option in FFMPEG. Must be a value between 1 and 31. "
                                          "A lower value provides a better quality output.";
    capa["optional"]["quality"]["type"] = "int";
    capa["optional"]["quality"]["default"] = 20;
    capa["optional"]["quality"]["min"] = 1;
    capa["optional"]["quality"]["max"] = 31;
    capa["optional"]["quality"]["dependent"]["codec"] = "JPEG";

    capa["optional"]["crf"]["name"] = "Constant Rate Factor (software only)";
    capa["optional"]["crf"]["help"] =
      "Similar to the `crf` option in FFMPEG. Must be a value between 0 and 51. You will want to use a value between "
      "17 and 28. A lower value provides a better quality output, 17 should be visually lossless.<br>This only applies "
      "to software encoding. If set, the 'Bitrate'-setting will be used as a maximum allowed bitrate.";
    capa["optional"]["crf"]["type"] = "int";
    capa["optional"]["crf"]["default"] = 23;
    capa["optional"]["crf"]["min"] = 1;
    capa["optional"]["crf"]["max"] = 51;
    capa["optional"]["crf"]["dependent"]["codec"] = "H264";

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
    INFO_MSG("Reading configuration from standard input");
    std::string json;
    std::string line;
    while (std::getline(std::cin, line)) { json.append(line); }
    Mist::opt = JSON::fromString(json.c_str());
  }

  if (!Mist::opt.isMember("gopsize") || !Mist::opt["gopsize"].asInt()){
    Mist::opt["gopsize"] = 40;
  }

  if (!Mist::opt.isMember("quality") || !Mist::opt["quality"].asInt()){
    Mist::opt["quality"] = 20;
  }

  if (Mist::opt.isMember("accel") && Mist::opt["accel"].isString()){
    if (Mist::opt["accel"].asStringRef() == "hw"){
      allowSW = false;
    }
    if (Mist::opt["accel"].asStringRef() == "sw"){
      allowHW = false;
    }
  }

  if (!Mist::opt.isMember("codec") || !Mist::opt["codec"] || !Mist::opt["codec"].isString() || Mist::opt["codec"].asStringRef() == "H264"){
    isVideo = true;
    codecOut = "H264";
    codec_out = 0;
  }else if (Mist::opt["codec"].asStringRef() == "AV1"){
    isVideo = true;
    codecOut = "AV1";
    codec_out = 0;
  }else if (Mist::opt["codec"].asStringRef() == "JPEG"){
    isVideo = true;
    codecOut = "JPEG";
    codec_out = 0;
  }else if (Mist::opt["codec"].asStringRef() == "YUYV"){
    isVideo = true;
    codecOut = "YUYV";
    codec_out = 0;
  }else if (Mist::opt["codec"].asStringRef() == "UYVY"){
    isVideo = true;
    codecOut = "UYVY";
    codec_out = 0;
  }else if (Mist::opt["codec"].asStringRef() == "NV12"){
    isVideo = true;
    codecOut = "NV12";
    codec_out = 0;
  }else if (Mist::opt["codec"].asStringRef() == "I420"){
    isVideo = true;
    codecOut = "I420";
    codec_out = 0;
  }else if (Mist::opt["codec"].asStringRef() == "PCM"){
    isVideo = false;
    codecOut = "PCM";
    codec_out = avcodec_find_encoder(AV_CODEC_ID_PCM_S32BE);
  }else if (Mist::opt["codec"].asStringRef() == "opus"){
    isVideo = false;
    codecOut = "opus";
    codec_out = avcodec_find_encoder(AV_CODEC_ID_OPUS);
  }else if (Mist::opt["codec"].asStringRef() == "AAC"){
    isVideo = false;
    codecOut = "AAC";
    codec_out = avcodec_find_encoder(AV_CODEC_ID_AAC);
  }else{
    FAIL_MSG("Unknown codec: %s", Mist::opt["codec"].asStringRef().c_str());
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Unknown codec: %s", Mist::opt["codec"].asStringRef().c_str());
    return procExit.flush(procStatsPage);
  }

  if (!Mist::opt.isMember("bitrate") || !Mist::opt["bitrate"].asInt()) {
    Mist::opt["bitrate"] = Mist::defaultAVBitrate(isVideo);
  }

  if (Mist::describeOrDeclare(config, Mist::processDeclaration())) { return 0; }

  // The proc owns its bootstrap recommendation. Publish it immediately after
  // parsing configuration, before connecting to streams or initializing the
  // encoder. Automatic video starts conservatively until HW negotiation.
  if (isVideo) {
    ProcState::publishStartup(procStatsPage, (!allowSW && allowHW) ? 4.0 : 1.0,
                              (!allowSW && allowHW) ? PRC_RESOURCE_GPU : PRC_RESOURCE_CPU);
  } else {
    ProcState::publishStartup(procStatsPage, 6.0, PRC_RESOURCE_CPU);
  }

  // check config for generic options
  Mist::ProcAV Enc;
  if (!Enc.CheckConfig()){
    FAIL_MSG("Error config syntax error!");
    procExit.log(ER_FORMAT_SPECIFIC, 2, "Invalid process configuration");
    return procExit.flush(procStatsPage);
  }

  // Allocate packet
  packet_out = av_packet_alloc();

  co.is_active = true;
  conf.is_active = true;

  // stream which connects to input
  std::thread source(sourceThread);

  // needs to pass through encoder to outputEBML
  std::thread sink(sinkThread);

  // run process
  Enc.Run();

  co.is_active = false;
  conf.is_active = false;
  avCV.notify_all();

  source.join();
  HIGH_MSG("source thread joined");

  sink.join();
  HIGH_MSG("sink thread joined");
  fireVirtualSegmentTrigger(true);
  avcodec_free_context(&context_in);

  if (context_out){avcodec_free_context(&context_out);}
  av_packet_free(&packet_out);
  av_frame_free(&frameInHW);

  return procExit.flush(procStatsPage);
}
