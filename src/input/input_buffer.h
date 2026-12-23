#include "../process_graph.h"
#include "buffer_hold.h"
#include "buffer_pause.h"
#include "input.h"

#include <mist/dtsc.h>
#include <mist/proc_stats.h>
#include <mist/process_stream_state.h>
#include <mist/shared_memory.h>

#include <map>
#include <set>
#include <sys/types.h>

namespace Mist{
  class InputBuffer : public Input{
  public:
    InputBuffer(Util::Config *cfg);
    ~InputBuffer();
    void onCrash();
    void onDebug();

  private:
    void fillBufferDetails(JSON::Value &details) const;
    JSON::Value processOverride; /*LTS*/
    bool processOverrideResolved; /*LTS*/
    uint64_t processOverrideRetryAt{0};
    // The processes of the stream as last read from its resolved configuration, for the feed rate.
    bool processConfigResolved{false};
    size_t configuredProcessCount{0};
    // Every publisher left a live buffer; the next one re-resolves STREAM_PROCESS.
    bool publisherSessionEnded;
    uint64_t bufferTime;
    uint64_t idleTime;
    uint64_t cutTime;
    size_t segmentSize;  /*LTS*/
    uint64_t lastReTime; /*LTS*/
    uint64_t lastProcTime; /*LTS*/
    uint64_t firstProcTime; /*LTS*/
    uint64_t finalMillis;
    bool hasPush;//Is a push currently being received?
    bool everHadPush;//Was there ever a push received?
    bool allProcsRunning;
    bool resumeMode;
    bool processControlledRealtime;
    uint64_t maxKeepAway;
    BufferPauses pauses;

  protected:
    // Private Functions
    bool preRun();
    bool checkArguments(){return true;}
    void updateMeta();
    bool needHeader(){return false;}
    void getNext(size_t idx = INVALID_TRACK_ID){};
    void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID){};
    bool keepRunning(bool updateActCtr = true);

    void removeTrack(size_t tid);

    bool removeKey(size_t tid);
    void removeUnused();
    void retireReplacedOutputs();
    void updateResumeHolds();
    void reserveProcessOutputs(const std::string & config, const JSON::Value & args);
    void releaseRetiredReservations();
    void finish();

    void userLeadIn();
    void userOnActive(size_t id);
    void userOnDisconnect(size_t id);
    void userLeadOut();
    bool hasProcessDrainConsumers() const;
    bool hasActiveProcessProducers() const;
    bool publishedTracksHaveProducer() const;
    bool processingProcessRetired(const JSON::Value & proc) const;
    bool processWillProduce(const JSON::Value & proc) const;
    JSON::Value processDeclaration(const std::string & config, const JSON::Value & args);
    const ProcessGraph & resolveProcessGraph(const JSON::Value & procs);
    void resolveProcessGraphOnce(const JSON::Value & procs, const std::string & decisionKey);
    void publishProcessGraph(const ProcessGraph & graph, const std::set<size_t> & readyTracks);
    void publishFeedPaused();
    void updateBufferHolds();
    // This is used for an ugly fix to prevent metadata from disappearing in some cases.
    std::map<size_t, std::string> initData;

    uint64_t findTrack(const std::string &trackVal);
    void checkProcesses(const JSON::Value &procs); // LTS
    JSON::Value applyProcessReplacements(const JSON::Value & procs) const;
    void replaceFailedProcess(const std::string & config, const std::string & procType, int exitCode,
                              const std::string & shortReason, const std::string & longReason);
    void retryProcessReplacements(const JSON::Value & procs, uint64_t now);
    void acceptProcessReplacement(const std::string & config, const std::string & payload, const std::string & response, uint64_t now);
    virtual bool requestProcessReplacement(const std::string & payload, std::string & response);
    void updateProcessingRate();
    std::map<std::string, pid_t> runningProcs;     // LTS
    // Each process's --describe-outputs answer by configuration (null when it gave none); a
    // configuration never changes what it declares.
    std::map<std::string, JSON::Value> processDeclarations;
    // The graph of the effective process list, the nodes it was built from, and what it was built
    // from: it is rebuilt only when the process list, the stream's tracks (which carry data, and
    // their geometry), tags, a process's retirement or the inhibit and retain decisions change.
    ProcessGraph processGraph;
    std::map<std::string, ProcessGraphNode> processGraphNodes;
    std::string processGraphInputs;
    // Whether the source ended as of the last supervisor check: track_retain then decides on what
    // the original tracks report instead of waiting for their bitrate.
    bool sourceEndedAtCheck = false;
    // The rendition decision of each configuration (see RenditionDecision), made for the original
    // tracks in renditionDecisionTracks, which carry data since renditionDecisionSince (boot ms).
    std::map<std::string, RenditionDecision> renditionDecisions;
    std::string renditionDecisionTracks;
    uint64_t renditionDecisionSince = 0;
    // Original tracks masked because the ladder replaces them (see replacedOriginals), with the
    // validity they had before, restored once a new decision no longer replaces them.
    std::map<size_t, uint8_t> replacedOriginalValidity;
    std::string replacedOriginalDecision; ///< renditionDecisionTracks the masks were made under
    void applyReplacedOriginalMasks(const ProcessGraph & graph);
    IPC::sharedPage processGraphPage;
    std::string publishedProcessGraph;
    std::map<std::string, uint32_t> procBoots;
    std::map<std::string, uint32_t> procRestartBoots;
    std::map<std::string, uint64_t> procStartedAt;
    std::map<std::string, uint64_t> procNextBoot;
    std::set<std::string> procHardFailed; // configs that hit unrecoverable error
    std::set<std::string> procStopped; // configs whose process the controller stopped (its session)
    // Configs whose start already held the stream out of READY in this publisher session. Only the
    // first start holds: a restart follows an exit, and a process that keeps exiting would hold
    // READY, and every output waiting for it, for as long as it keeps failing.
    std::set<std::string> procHeldReady;
    // Replacement layer from PROCESS_REPLACE, applied on top of processOverride or the stream config:
    // keyed failed config -> the process configs that take its place.
    std::map<std::string, JSON::Value> processReplacements;
    // Keyed configs that may no longer fire PROCESS_REPLACE: every config that already fired it,
    // and every replacement config, so a failing replacement cannot start a replacement loop.
    std::set<std::string> replaceAttempted;
    struct DeferredProcessReplacement {
        std::string payload;
        std::string reason;
        uint64_t retryAt;
    };
    std::map<std::string, DeferredProcessReplacement> deferredProcessReplacements;
    bool wakeDeferredProcessReplacements();
    IPC::sharedPage processingCapacityPage;
    std::string processingCapacityPageName{SHM_PROCESSING_CAPACITY};
    uint64_t processingCapacityGeneration{0};

    // Generic proc-authored rate state (ProcState).
    uint64_t effectiveSpeed;
    bool startupSeedApplied;
    uint64_t lastRateUpdateMs;
    uint32_t rateJitterMs;
    uint32_t rampLockoutTicks; ///< # ticks remaining before speed-up allowed
    // Node-wide CPU pressure page the rate controller reads; the Controller publishes it.
    std::string nodePressurePage;
    // Highest ProcState.lastUpdateMs we've already acted on, per pid. Procs
    // publish about every second, independently of the jittered consumer tick.
    // Without this gate, the same publish could drive repeated ramp bumps. We only
    // run per-proc decision logic when lastUpdateMs has advanced.
    std::map<pid_t, uint64_t> lastConsumedUpdateMs;
    // Required procs whose latest fresh sample explicitly allowed speed-up.
    // Cleared after each ramp; this lets offset publishers vote over
    // multiple ticks without allowing one proc to ramp repeatedly by itself.
    std::set<pid_t> procsReadyForSpeedUp;

    // Per-job speed/verdict aggregates. Written to the stream-state SHM page
    // (STRMSTATE_SPEED_* offsets) every controller tick so recording outputs
    // can attach them to RECORDING_END.
    ProcessStreamState speedStats;

    // Process-controlled streams only: recorders mark their reads HOLDBUFFER and
    // the readers of consequential processes hold the same way; eviction stops
    // at their lowest unconsumed key, and the feed pauses while it leads them by
    // nearly the whole buffer window.
    BufferHoldTracker bufferHolds;
    ConsumerLagHold consumerLag;
    FeedHolds feedStops; ///< where the writers of the feed stop reading their source
    // The pids of the running processes that are not inconsequential, rebuilt every user scan.
    std::set<pid_t> consequentialProcessPids;
    // Whether each configured process (its runningProcs key) is inconsequential.
    std::map<std::string, bool> processInconsequential;
    // The lastUpdateMs of the latest ProcState snapshot read per process pid.
    std::map<pid_t, uint64_t> procStateUpdateMs;

    std::set<size_t> generatePids;
    std::map<size_t, size_t> sourceUsers;
    // Tracks kept after their publisher disconnected, dropped once a new
    // publisher session registers (see retainedSourceTrackGoesStale).
    std::set<size_t> retainedSourceTracks;
    std::map<size_t, size_t> processUsers;
    std::set<pid_t> processPidsWithUsers;
    // The process that produced each output track. Kept after the process
    // releases its claim on the track, which its input side does when it
    // finishes while the process itself is still running.
    std::map<size_t, pid_t> processTrackProducers;
    // The configured process (its runningProcs key) behind each process identity, so an output
    // track's key leads to the process that produces it.
    std::map<std::string, std::string> configuredProcessIdentities;
    // Output tracks that lost their producer while it is being restarted, and until when (boot ms)
    // they are kept for it.
    std::map<size_t, uint64_t> producerHoldUntil;
    size_t drainConsumerUsers;
    size_t waitingReaderUsers{0};
    size_t lastBPS; ///< Used for STREAM_BANDWIDTH trigger
  };
}// namespace Mist

typedef Mist::InputBuffer mistIn;
