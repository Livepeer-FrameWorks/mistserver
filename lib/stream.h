/// \file stream.h
/// Utilities for handling streams.

#pragma once
#include "dtsc.h"
#include "json.h"
#include "shared_memory.h"
#include "util.h"

#include <list>
#include <memory>
#include <string>

const JSON::Value empty;

namespace HTTP {
  class URL;
}
namespace Socket {
  class UDPConnection;
}

namespace Util{
  size_t streamCustomVariables(std::string &str);
  size_t streamVariables(std::string &str, const std::string &streamname, const std::string &source = "", uint8_t depth = 0);
  std::string getTmpFolder();
  /// The file in which the controller keeps the token that MistUtilCertbot sends with a
  /// certificate update over the UDP API. Only the controller's user (and root) can read it.
  std::string certbotTokenPath();
  /// The token in certbotTokenPath, or an empty string if it cannot be read or is malformed.
  std::string readCertbotToken();
  /// The file in which the controller keeps the token that Mist's own processes send with status
  /// updates and stream tags over the UDP API. Only the controller's user (and root) can read it.
  std::string processTokenPath();
  /// The token in processTokenPath, or an empty string if it cannot be read or is malformed.
  std::string readProcessToken();
  /// The alphanumeric token in the regular file at path, or an empty string if there is none.
  std::string readTokenFile(const std::string & path);
  void sanitizeName(std::string &streamname);
  /// Whether a command with variables stays the configured one for this stream: whoever opens a
  /// stream chooses the part of its name after the +, which must be at most one plain argument.
  bool nameFitsCommand(const std::string & streamname);
  bool streamAlive(std::string &streamname);
  bool streamPullAlive(const std::string & streamname);
  void replaceDrainedProcessingBuffer(const std::string & streamname);
  pid_t streamInputPid(const std::string & streamname);
  bool streamTags(const std::string & streamname, std::set<std::string> & tags);
  bool checkStreamKey(std::string & streamName);
  /// startInput override that lets the name of the started source resolve to a private address,
  /// where the stream's configuration otherwise refuses that (public_source_names).
  static const char *const PRIVATE_NAMES_OVERRIDE = "privateSourceNames";
  /// Whether this process was started with that override, for this stream.
  bool privateNamesApproved(const std::string & streamname);
  /// startInput override that uses the given source as it is, without replacing variables in it.
  static const char *const LITERAL_SOURCE_OVERRIDE = "literalSource";
  bool startInput(std::string streamname, std::string filename = "", bool forkFirst = true, bool isProvider = false,
                  const std::map<std::string, std::string> & overrides = std::map<std::string, std::string>(),
                  pid_t *spawn_pid = NULL, bool *outOffline = NULL);
  int startPush(const std::string & streamname, std::string & target, int debugLvl = -1, const JSON::Value & params = empty);
  JSON::Value getStreamConfig(const std::string &streamname);
  bool streamConfigWithdrawn(const std::string & streamname);
  JSON::Value getGlobalConfig(const std::string & optionName, bool waitForPage = true);
  JSON::Value getInputBySource(const std::string &filename, bool isProvider = false);
  void optionsToArguments(const JSON::Value conf, const JSON::Value & capa, std::deque<std::string> & args,
                          const std::map<std::string, std::string> & overrides = {});
  std::unique_ptr<Socket::UDPConnection> openUDPApiSocket(const HTTP::URL & udpApi);
  /// Sends cmd to the controller's UDP API, with the token of processTokenPath when it can be read.
  void sendUDPApi(JSON::Value & cmd);
  const IPC::sharedPage & streamStatePage(const std::string & streamname);
  uint8_t getStreamStatus(const std::string &streamname);
  uint8_t getStreamStatusPercentage(const std::string &streamname);
  uint16_t getStreamBootProgress(const std::string & streamname);
  void setStreamOffline(const std::string & streamname);
  void clearStreamOffline(const std::string & streamname);
  void reportAttemptOffline();
  bool streamMatches(const std::string & stream, const std::string & matchString, bool unknownTagMatches);
  bool checkException(const JSON::Value &ex, const std::string &useragent);
  bool carriesCodec(const JSON::Value & capa, const std::string & codec, const std::string & useragent);
  std::string codecString(const std::string & codec, const std::string & initData = "", bool webCodec = false);

  std::set<size_t> getSupportedTracks(const DTSC::Meta &M, const JSON::Value &capa,
                                      const std::string &type = "", const std::string &UA = "");
  std::set<size_t> pickTracks(const DTSC::Meta &M, const std::set<size_t> trackList, const std::string &trackType, const std::string &trackVal);
  std::set<size_t> findTracks(const DTSC::Meta &M, const JSON::Value &capa, const std::string &trackType, const std::string &trackVal, const std::string &UA = "");
  std::set<size_t> wouldSelect(const DTSC::Meta &M, const std::string &trackSelector = "",
                               const JSON::Value &capa = empty, const std::string &UA = "");
  std::set<size_t> wouldSelect(const DTSC::Meta &M, const std::map<std::string, std::string> &targetParams,
                               const JSON::Value &capa = empty, const std::string &UA = "", uint64_t seekTarget = 0);
  bool inhibitorMatchesSource(const DTSC::Meta & M, const std::string & inhibit, const std::set<size_t> & sources);
  bool inhibitorMatchesSource(const DTSC::Meta & M, const std::string & inhibit, size_t source);
  extern const char *TRANSCODE_SOURCE_SELECTOR;
  std::string transcodeSourceSelector(const std::string & videoSelector);
  bool isImageCodec(const std::string & codec);
  bool retentionPending(const DTSC::Meta & M, size_t *pendingTrack = 0);
  size_t retainedTrack(const DTSC::Meta & M, const std::string & retain, uint64_t bitrate);

  enum trackSortOrder {
    TRKSORT_DEFAULT = 0,
    TRKSORT_BPS_LTH,
    TRKSORT_BPS_HTL,
    TRKSORT_ID_LTH,
    TRKSORT_ID_HTL,
    TRKSORT_RES_LTH,
    TRKSORT_RES_HTL,
    TRKSORT_OPTIMAL
  };
  extern trackSortOrder defaultTrackSortOrder;
  void sortTracks(std::set<size_t> & validTracks, const DTSC::Meta & M, trackSortOrder sorting, std::list<size_t> & srtTrks);

  /// This struct keeps packet information sorted in playback order. Every field starts out defined:
  /// callers fill in only what their kind of track uses.
  struct sortedPageInfo{
    bool operator<(const sortedPageInfo &rhs) const{
      if (time < rhs.time){return true;}
      return (time == rhs.time && tid < rhs.tid);
    }
    size_t tid = 0;
    uint64_t time = 0;
    uint64_t offset = 0;
    size_t partIndex = 0;
    bool ghostPacket = false;
    bool unavailable = false;
  };

  /// Packet sorter used to determine which packet should be output next
  class packetSorter{
    public:
      packetSorter();
      size_t size() const;
      void clear();
      const sortedPageInfo * begin() const;
      uint64_t nonGhost() const;
      void insert(const sortedPageInfo &pInfo);
      void dropTrack(size_t tid);
      void replaceFirst(const sortedPageInfo &pInfo);
      void moveFirstToEnd();
      bool hasEntry(size_t tid) const;
      void getTrackList(std::set<size_t> &toFill) const;
      void getTrackList(std::map<size_t, uint64_t> &toFill) const;
      void setSyncMode(bool synced);
      bool getSyncMode() const;
    private:
      bool dequeMode;
      std::deque<sortedPageInfo> dequeBuffer;
      std::set<sortedPageInfo> setBuffer;
  };


  class DTSCShmReader{
  public:
    DTSCShmReader(const std::string &pageName);
    DTSC::Scan getMember(const std::string &indice);
    DTSC::Scan getScan();

  private:
    IPC::sharedPage rPage;
    Util::RelAccX rAcc;
  };

}// namespace Util
