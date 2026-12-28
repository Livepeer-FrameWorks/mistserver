#pragma once
#include "../io.h"
#include "../lookahead_wait_diagnostics.h"
#include "../processing_lifecycle.h"
#include "output_start_policy.h"

#include <mist/comms.h>
#include <mist/config.h>
#include <mist/dtsc.h>
#include <mist/ev.h>
#include <mist/flv_tag.h>
#include <mist/json.h>
#include <mist/process_stream_state.h>
#include <mist/shared_memory.h>
#include <mist/socket.h>
#include <mist/stream.h>
#include <mist/timing.h>
#include <mist/url.h>

#include <cstdlib>
#include <map>
#include <memory>
#include <set>

namespace Mist{

  /// The output class is intended to be inherited by MistOut process classes.
  /// It contains all generic code and logic, while the child classes implement
  /// anything specific to particular protocols or containers.
  /// It contains several virtual functions, that may be overridden to "hook" into
  /// the streaming process at those particular points, simplifying child class
  /// logic and implementation details.
  class Output : public InOutBase{
  public:
    // constructor and destructor
    Output(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
    // static members for initialization and capabilities
    static void init(Util::Config *cfg, JSON::Value & capa);
    JSON::Value & capa;
    /*LTS-START*/
    std::string reqUrl;
    /*LTS-END*/
    // non-virtual generic functions
    virtual int run();
    virtual void stats(bool force = false);
    bool seek(uint64_t pos, bool toKey = false);
    /// With resumeAfterSent, pos follows the last packet this output sent of a live track: when the
    /// track's data ends before pos, the reader waits at its end for the next packet instead of
    /// taking the last one, which it already sent.
    bool seek(size_t tid, uint64_t pos, bool getNextKey, bool resumeAfterSent = false);
    uint64_t recordingTrackStart(size_t tid, uint64_t pos);
    uint64_t gopStart(size_t tid, uint64_t pos) const;
    /// Whether the last seek of a track started at the first packet the track ever had, so the
    /// output has, for example, the priming its codec delay (DTSC::Meta::getCodecDelay) covers.
    bool startsAtFirstPacket(size_t tid) const { return fromFirstPacket.count(tid); }
    bool includesFirstPacket(size_t tid) const;
    void applyRangeLimiter(uint64_t start, uint64_t stop, bool requestedStart);
    uint64_t rangeShift() const;
    bool rangeSourceStalled();
    uint64_t rangeNowMs = 0;
    uint64_t rangeProgressBootMs = 0;
    void seekKeyframesIn(unsigned long long pos, unsigned long long maxDelta);
    void stop();
    uint64_t currentTime();
    uint64_t startTime();
    uint64_t endTime();
    uint64_t targetTime();
    void setBlocking(bool blocking);
    virtual bool selectDefaultTracks();
    static bool listenMode(Util::Config *config) { return true; }
    uint32_t currTrackCount() const;
    virtual bool isReadyForPlay();
    virtual bool reachedPlannedStop();
    // virtuals. The optional virtuals have default implementations that do as little as possible.
    /// This function is called whenever a packet is ready for sending.
    /// Inside it, thisPacket is guaranteed to contain a valid packet.
    virtual void sendNext(){}// REQUIRED! Others are optional.
    virtual bool dropPushTrack(uint32_t trackId, const std::string &dropReason);
    bool getKeyFrame();
    virtual void invalidateDataPage(size_t trackId);
    virtual void invalidateTrackPage(size_t trackId);
    size_t prepareNext();
    virtual void dropTrack(size_t trackId, const std::string &reason, bool probablyBad = true);
    virtual void onRequest();
    static void listener(Util::Config & conf, std::function<void(Socket::Connection &, Socket::Server &)> callback);
    virtual uint64_t getInitialSeekPosition();
    virtual void initialSeek(bool dryRun = false);
    uint64_t getMinKeepAway();
    virtual bool liveSeek(bool rateOnly = false);
    virtual bool onFinish(){return false;}
    void reconnect();
    /// Reads the stream as it is now on a connection that outlives one request: replaced metadata
    /// pages are loaded, and once the buffer this connection read has ended, the metadata of the
    /// buffer that runs the stream now, if one does. False while no buffer runs the stream.
    bool reattachMeta();
    void disconnect(bool leaving = false);
    virtual void initialize();
    virtual void sendHeader();
    virtual void onFail(const std::string &msg, bool critical = false);
    virtual void requestHandler(bool readable);
    virtual void atLivePoint() {}
    virtual void atDeadPoint() { stop(); }
    Util::Config *config;
    void playbackSleep(uint64_t millis);

    void selectAllTracks();
    bool processingControlledRealtime() const;
    bool processingFeedPaused() const;
    bool pushHeldByFeedPause();
    virtual bool pushBackpressure();
    bool pushFeedPauseLogged = false; ///< This push logged that it cannot follow the current feed pause.
    bool pushCatchingUp = false; ///< This push was held by a feed pause and still has data from then to read.
    bool pushInputPending = false; ///< This push stopped at the feed limit with received data left to handle.
    bool pushRepliesDeferred();
    mutable IPC::sharedPage streamConfPage; ///< the configuration page processingControlledRealtime read
    mutable Util::RelAccX streamConf;
    mutable std::string streamConfName;
    mutable uint64_t streamConfMissingMs = 0; ///< when the configuration page was last found missing
    mutable bool streamConfProcessControlled = false;
    mutable uint64_t streamConfCheckedMs = 0; ///< when the configuration page was last seen still linked
    void markBufferHold(size_t trackIdx);
    bool processingControlledRealtimeSelectionEnded(ProcessingBufferState bufferState);
    bool processingControlledRealtimeSelectionEnded() {
      return processingControlledRealtimeSelectionEnded(processingBuffer());
    }
    ProcessingBufferState processingBuffer();
    bool processingRecordingTracksReady();

    /// Accessors for buffer SyncMode.
    void setSyncMode(bool synced){buffer.setSyncMode(synced);}
    bool getSyncMode() { return buffer.getSyncMode(); }

  private: // these *should* not be messed with in child classes.
    std::unique_ptr<Comms::Users> vodInputLease;
    bool retryingIdleInput = false;
    bool joinedRunningInput = false; ///< The last start attempt found an input already running.
    bool inputBootStalled = false; ///< The input was still starting when this output gave up on it.
    bool inputBootWaitFailed = false; ///< The viewer left, or the wait was given up: never start the input again.
    bool waitForInputBoot();
    void waitForClosingInput();
    std::map<size_t, uint32_t> currentPage;
    void loadPageForKey(size_t trackId, size_t keyNum);
    bool waitForTrackLoaded(size_t trackId);
    uint64_t pageNumForKey(size_t trackId, size_t keyNum);
    uint64_t pageNumMax(size_t trackId);
    void filePagesForTime(size_t trackId, uint64_t time, size_t & currPage, size_t & nextPage);
    size_t filePageForKey(size_t trackId, size_t keyNum);
    bool pageHoldsMoreParts(size_t trackId, uint64_t readEnd);
    /// Per track: the page offset it waits at for the rest of a page being written, and since when.
    std::map<size_t, std::pair<uint64_t, uint64_t>> pageFillWait;
    bool isRecordingToFile;
    // A file holds one track set: a selected track that leaves the stream and
    // a new track of the same type taking its place (a publisher that resumed
    // with different settings) end the recording instead of joining it.
    std::set<std::string> lostSelectedTypes; ///< types of selected tracks that left the stream
    bool selectedTrackReplaced; ///< set once a new track would replace a lost selected track
    uint64_t nextReplacementCheckMs; ///< bootMS of the next replacement check while a loss is pending
    void noteSelectedTrackLost(size_t trackIdx);
    bool replacesLostSelectedTrack(size_t trackIdx) const;
    PlayRewriteGate playRewriteGate;
    std::string playRewriteSource;
    ProcessingRecordingWaitLog recordingHeaderWaitLog;
    uint64_t lastStats; ///< Time of last sending of stats.
    void reinitPlaylist(std::string &playlistBuffer, uint64_t &maxAge, uint64_t &maxEntries,
                        uint64_t &segmentCount, uint64_t &segmentsRemoved, uint64_t &curTime,
                        std::string targetDuration, HTTP::URL &playlistLocation);

    Util::packetSorter buffer; ///< A sorted list of next-to-be-loaded packets.
    bool sought; ///< If a seek has been done, this is set to true. Used for seeking on
                 ///< prepareNext().
    std::string prevHost; ///< Old value for getConnectedBinHost, for caching
    uint64_t lastReceive;
    bool waitedOnFeedPause = false; ///< The last wait for data saw the buffer pause its feed.
    uint64_t feedPauseWaitMs = 0; ///< bootMS() of the last wait during, or first wait after, a feed pause.
    bool recursingSync;
    uint32_t seekCount;
    bool firstData;
    uint64_t lastPushUpdate;
    uint64_t outputStartMs; ///< bootMS() at time of output start (unrelated to media start)
    uint64_t lastSeekPos; ///< Last seek target position
    uint64_t totalPlaytime; ///< Appended to with current playback time every seek
    bool newUA;
    size_t maxWait; /// Maximum wait in milliseconds (scheduled next packet timing)
    bool lastReadAttemptWasAtLivePoint;
    bool waitedForSource = false; ///< whether the last prepareNext() found no packet because its source has none yet

  protected:              // these are to be messed with by child classes
    /// Milliseconds since this output started (unrelated to media time).
    uint64_t outputAgeMs() const { return Util::bootMS() - outputStartMs; }
    virtual bool recordingHeaderContainsTrack(size_t) const { return false; }
    PlayRewriteOutcome applyPlayRewrite(const char *requestType);
    bool playRewriteUnavailable() const { return playRewriteGate.unavailable(); }
    /// True if a failed request may succeed when it is retried.
    bool failureIsRetryable() const { return playRewriteUnavailable() || inputBootStalled; }
    std::string currentTarget;
    virtual bool inlineRestartCapable() const{
      return false;
    }///< True if the output is capable of restarting mid-stream. This is used for swapping recording files
    /// True if the format announces a track that joins a live stream with a header sent mid-stream
    /// (sendHeader), and carries each track on its own clock. Such an output then adds a new live
    /// track between two packets, from the keyframe it is at, instead of in the middle of a GOP.
    virtual bool addsLiveTracksMidStream() const { return false; }
    uint64_t liveTracksCheckedMs = 0; ///< Boot ms of the last check for live tracks to add.
    /// Per track, the time of the last packet prepareNext returned since the last explicit seek. A
    /// reselection that seeks the tracks again resumes after it; an explicit seek starts a new pass,
    /// which may play these packets again.
    std::map<size_t, uint64_t> lastSentMs;
    void closeMyConn();
    bool pushing;
    std::map<std::string, std::string> targetParams; /*LTS*/
    uint64_t restreamSelectionStartedMs = 0;
    uint64_t restreamSelectionCheckedMs = 0;
    uint64_t restreamSingleTrackStartedMs = 0;
    uint64_t recordingReselectMs = 0; ///< Boot ms of a written processing recording's last reselection.
    bool recordingSourceWasLive; ///< True when a file recording started from a live source before limiters.
    std::string UA;                                  ///< User Agent string, if known.
    uint64_t uaDelay;                                ///< Seconds to wait before setting the UA.
    uint64_t lastRecv;
    uint64_t dataWaitTimeout; ///< How long to wait for new packets before dropping a track, in milliseconds.

    // Processing-recording diagnostics: name the track gating the lookahead
    // wait, and measure the drain tail after the process-controlled source ends.
    LookaheadWaitDiagnostics lookaheadWait;
    uint64_t procSourceEndedSinceMs; ///< bootMS when the buffer first reported producer EOF
    ProcessStreamState processStreamState; ///< last complete snapshot, retained after SHM teardown
    std::set<size_t> vodDrainedTracks; ///< non-live tracks consumed to EOF during the current playback
    std::set<size_t> fromFirstPacket; ///< tracks whose last seek started at their first packet ever
    std::set<size_t> processingDrainedTracks; ///< tracks fully consumed after their producer ended
    std::set<size_t> liveEndedTracks; ///< live tracks played out after no producer wrote to the stream any more
    std::set<size_t> skippedLateOriginalTracks; ///< original tracks left out because they got data after the header
    // A recording's exit summary describes the tracks it wrote. Tracks leave
    // the selection before exit (drained, end of VoD track, producer ended)
    // and the buffer may have torn their metadata down by then, so each one
    // is remembered, with its metadata, at the moment it is dropped.
    std::set<size_t> recordedTracks; ///< every track this recording selected and wrote
    std::map<size_t, JSON::Value> recordedTrackDetails; ///< metadata snapshot per recorded track, taken when it was dropped
    /// First and last timestamp this recording wrote per track. The buffer's
    /// firstms moves on as it evicts, so only these say what the file holds.
    std::map<size_t, std::pair<uint64_t, uint64_t>> writtenSpans;
    /// Source identifier of each derived track, taken when its first packet
    /// was written: by exit the buffer may have torn the source down.
    std::map<size_t, std::string> writtenSources;
    /// Source track index of each derived track this recording wrote, and the furthest its source
    /// was seen to reach while recording: by exit the source may no longer be readable here.
    std::map<size_t, size_t> writtenSourceTracks;
    std::map<size_t, uint64_t> writtenSourceEnds;
    uint64_t writtenSourceEndsCheckedMs = 0;
    /// Last written keyframe time and the longest interval between written keyframes per track.
    std::map<size_t, std::pair<uint64_t, uint64_t>> writtenKeyIntervals;
    void noteWrittenSourceEnds();
    void rememberRecordedTrack(size_t trackIdx);
    void refreshProcessStreamState();
    bool failForRefusedFrame();
    void collectRecordingGaps();
    void logRefusedFrame(uint8_t refused);
    RecordingGaps recordingGaps; ///< the runs of frames the stream lost while this recording ran
    bool failForTrackCutShort();
    bool reachedEnd = false; ///< playback stopped at the end of the stream or at its planned stop point
    bool bufferEndedOutput();
    bool sessionGaveUp = false; ///< the session ended without being told to stop, and ended this output
    bool sessionEndedOutput();
    bool leavingSession = false; ///< the connection moves on to a request of another session
    bool streamInputAlive();
    pid_t streamInputPid = 0; ///< the stream's input process, from its input PID page
    uint64_t streamInputPidReadMs = 0; ///< when the input PID page was last looked for
    uint64_t streamInputAliveMs = 0; ///< when the input process was last seen alive

    // Playback timing related
    uint64_t timingBootMs; ///< System boot time of the last playback speed change.
    uint64_t timingMdiaMs; ///< Media time of the last playback speed change.
    uint64_t realTime; ///< Playback speed in ms of wallclock time per data-second. (0 is uncapped)
    uint64_t maxSkipAhead; ///< Maximum ms that we will go ahead of the intended timestamps.
    uint64_t needsLookAhead; ///< Amount of millis we need to be able to look ahead in the metadata
    void resetTiming(uint64_t currTime);

    virtual std::string getConnectedHost();
    virtual std::string getConnectedBinHost();
    virtual std::string getStatsName();
    virtual void determineExitReason() {}

    virtual bool keepStatsActive() { return true; }
    virtual void connStats(uint64_t now, Comms::Connections &statComm);

    std::set<size_t> getSupportedTracks(const std::string &type = "") const;
    virtual bool trackReadyForOutput(size_t track) const { return true; }

    inline virtual bool keepGoing() { return Util::Config::is_active && myConn; }
    /// For waits that do not read the connection: true if the remote end closed it and this output
    /// ends with it. Outputs that outlive it, such as WHEP after its answer, decide in keepGoing().
    bool viewerLeft() { return myConn.peerClosed() && !keepGoing(); }

    Comms::Connections statComm;
    bool isBlocking; ///< If true, indicates that myConn is blocking.
    std::string tkn;    ///< Random identifier used to split connections into sessions
    std::string viewerOrigin; ///< Origin header of the viewer's request, for USER_NEW
    std::string viewerReferer; ///< Referer header of the viewer's request, for USER_NEW
    uint64_t nextKeyTime();

    // Read/write status variables
    Socket::Connection &myConn; ///< Connection to the client.

    bool wantRequest; ///< If true, waits for a request.
    bool parseData; ///< If true, triggers initalization if not already done, sending of header, sending of packets.
    bool isInitialized; ///< If false, triggers initialization if parseData is true.
    bool sentHeader;    ///< If false, triggers sendHeader if parseData is true.
    bool outputFailed; ///< True after an unclean onFail(), used by direct file-output callers.

    virtual bool isRecording();
    virtual bool isFileTarget();
    virtual bool isPushing(){return pushing;};
    virtual void serveOfflineResponse();
    std::string getExitTriggerPayload(bool includeTrackSummary = false);
    void discardFailedRecording();
    void recEndTrigger();
    void outputEndTrigger();
    bool allowPush(const std::string &passwd);
    bool checkStreamKey();
    void waitForStreamPushReady();

    uint64_t firstPacketTime;
    uint64_t lastPacketTime;
    uint64_t lastPacketBootMs;
    uint64_t interPacketTimes[10]; ///< Needed to calculate avgBetweenPackets
    uint64_t avgBetweenPackets; ///< Used to determine an appropriate wait time when unknown waiting is required.
    uint64_t packetCounter;
    uint64_t thisBootMs;

    std::map<size_t, IPC::sharedPage> curPage; ///< For each track, holds the page that is currently being written.
    
    bool liveSeekDisabled;

    Event::Loop evLp;

  };

}// namespace Mist
