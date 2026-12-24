#include <cstdlib>
#include <fstream>
#include <map>
#include <mist/bitfields.h>
#include <mist/config.h>
#include <mist/defines.h>
#include <mist/dtsc.h>
#include <mist/json.h>
#include <mist/shared_memory.h>
#include <mist/timing.h>
#include <mist/url.h>
#include <set>

#ifdef SSL
#include <mist/encryption.h>
#endif

#include "../io.h"
#include "dtsh_freshness.h"

namespace Mist {

  struct trackKey{
    size_t track;
    size_t key;
    trackKey(){track = 0; key = 0;}
    trackKey(size_t t, size_t k){
      track = t;
      key = k;
    }
  };

  inline bool operator< (const trackKey a, const trackKey b){
    return a.track < b.track || (a.track == b.track && a.key < b.key);
  }

  class Input : public InOutBase{
  public:
    Input(Util::Config *cfg);
    virtual int run();
    virtual void onCrash(){}
    virtual int boot(int argc, char *argv[]);
    virtual ~Input(){};

    bool keepAlive();
    void reloadClientMeta();
    bool hasMeta() const;
    bool trackLoaded(size_t idx) const;
    static Util::Config *config;
    virtual bool needsLock(){return !config->getBool("realtime");}
    virtual bool publishesTracks(){return true;}

  protected:
    bool internalOnly;
    bool isBuffer;
    Comms::Connections statComm;
    uint64_t startTime;
    uint64_t lastStats;
    uint64_t inputTimeout;

    virtual bool checkArguments() = 0;
    virtual bool readHeader();
    virtual bool needHeader(){return !readExistingHeader();}
    virtual void postHeader(){};
    virtual bool preRun(){return true;}
    virtual bool isThread(){return false;}
    virtual bool isSingular(){return !config->getBool("realtime");}
    /// Whether the header lists every frame of the source (a finished file indexed completely),
    /// so a track without frames in it has none. Realtime feeders then register only tracks that
    /// will carry data.
    virtual bool headerIndexComplete() { return false; }
    /// The byte size of a source whose header does not index its keys; zero if it does or the size is unknown.
    virtual uint64_t unindexedSourceSize() { return 0; }
    virtual bool readExistingHeader();
    virtual bool atKeyFrame();
    virtual void getNext(size_t idx = INVALID_TRACK_ID){}
    virtual void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID){}
    virtual void finish();
    virtual bool keepRunning(bool updateActCtr = true);
    virtual bool openStreamSource(){return readHeader();}
    virtual void closeStreamSource(){}
    virtual void parseStreamHeader(){}
    virtual void checkHeaderTimes(const HTTP::URL & streamFile);
    virtual void removeUnused();
    virtual void convert();
    virtual void serve();
    virtual void inputServeStats();
    virtual void stream();
    virtual std::string getConnectedBinHost(){return std::string("\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\001", 16);}
    virtual size_t streamByteCount(){
      return 0;
    }; // For live streams: to update the stats with correct values.
    virtual void streamMainLoop();
    virtual void realtimeMainLoop();
  public:
    bool discardFeedPacket(uint64_t packTime, size_t track);

  protected:
    /// Whether the sender of this live input's source waits while the input does not read it: a
    /// pipe (a command it started, standard input, a passed descriptor or a named pipe) blocks its
    /// writer while it is full, and a TCP connection, such as an HTTP pull, its sender. Such a
    /// source can wait out a processing feed pause without losing data.
    bool sourceWaits = false;
    /// Whether the sender of a source that waits drops a connection it cannot send on for a while,
    /// as HTTP servers and CDNs do after 15 to 60 s: such a source is held for at most
    /// limitedHoldMs of one feed pause (see sourceHeldByFeedPause).
    bool sourceHoldLimited = false;
    /// How long one feed pause leaves a source whose sender drops it (sourceHoldLimited) unread, in
    /// milliseconds, before the input reads on and drops what it reads until the pause ends.
    static const uint64_t limitedHoldMs = 20000;
    uint64_t feedPausedSinceMs = 0; ///< when the current feed pause began, 0 outside one
    uint64_t feedDiscardSinceMs = 0; ///< when this input began dropping its source, 0 while it buffers
    uint64_t feedDiscardFrames = 0; ///< frames dropped since feedDiscardSinceMs
    uint64_t feedDiscardFirstMs = 0; ///< time of the first of them
    uint64_t feedDiscardLastMs = 0; ///< time of the newest of them
    std::map<size_t, uint64_t> feedDiscardTrackMs; ///< per track, the newest time dropped since feedDiscardSinceMs
    bool sourceHeldByFeedPause();
    bool feedPaused();
    void endFeedDiscard();
    virtual uint64_t feedTrackReadMs(size_t track);
    uint64_t feedTrackHandledMs(size_t track);
    bool feedBufferRunning();
    pid_t feedBufferPid = 0; ///< the stream's buffer, from its input PID page
    void releaseDrainingBuffer();
    bool processControlledStream();
    bool processControlledLast = false; ///< What the last configuration page read said, see processControlledStream()
    bool isAlwaysOn();

    virtual void userLeadIn();
    virtual void userOnActive(size_t id);
    virtual void userOnDisconnect(size_t id);
    virtual void userLeadOut();
    void reportLiveTracks(const std::set<size_t> & validTracks);
    std::set<size_t> reportedLiveTracks;
    virtual void connStats(Comms::Connections & statComm);
    virtual void parseHeader();
    virtual JSON::Value enumerateSources(const std::string &){ return JSON::Value(); };
    virtual JSON::Value getSourceCapa(const std::string &){ return JSON::Value(); };
    /// False when this input cannot run on this host (a runtime library it loads is missing), in
    /// which case it reports no capabilities.
    virtual bool capabilitiesAvailable() { return true; }

    virtual uint64_t getSettingUInt64(const DTSC::Scan & streamCfg, const std::string & setting, const std::string & option = "");

    bool bufferFrame(size_t track, uint32_t keyNum);
    bool unloadPageBelow(uint64_t priority);
    void doInputAbortTrigger(pid_t pid, char *mRExitReason, char *exitReason);
    bool exitAndLogReason();
    bool canCancelUnload;

    uint64_t activityCounter;

    JSON::Value capa;

    std::map<size_t, std::set<uint64_t> > keyTimes;
    std::map<trackKey, uint64_t> keyLoadPriority;

    // Create server for user pages
    Comms::Users users;
    size_t connectedUsers;

#ifdef SSL
    Encryption::AES aesCipher;
#endif

    IPC::sharedPage streamStatus;
    void noteBootActivity();

    std::map<size_t, std::map<uint32_t, uint64_t> > pageCounter;

    // Consecutive load failures per (track, page). A page that keeps failing
    // its part-table sanity checks must not retry forever: with a disk-loaded
    // header we regenerate the header once (restart); with a self-generated
    // header the page is blacklisted and served around.
    std::map<size_t, std::map<uint32_t, uint32_t>> pageLoadFails;
    bool headerFromDisk = false; ///< Whether meta came from a .dtsh / existing page rather than this boot's own parse.
    bool regenerateCachedHeader = false; ///< Whether this input ends so the next one regenerates a cached header it cannot remove.
    DtshSourceFile headerSource; ///< The local source file, as it was when this boot checked its header file.
    int64_t headerFileMtime = 0; ///< Modification time of the source's header file when this boot checked it.

    static Input *singleton;

    bool hasSrt;
    std::ifstream srtSource;
    unsigned int srtTrack;

    void readSrtHeader();
    void getNextSrt(bool smart = true);
    DTSC::Packet srtPack;

    uint64_t simStartTime;

    IPC::sharedPage pidPage; ///Stores responsible input process PID
    bool bufferActive(); ///< Returns true if the buffer process for this stream input is alive.
    pid_t bufferPid;
    uint64_t lastBufferCheck;///< Time of last buffer liveness check.

    void handleBuyDRM();
  };
} // namespace Mist
