/// \file stream.cpp
/// Utilities for handling streams.

#include "stream.h"

#include "config.h"
#include "defines.h"
#include "dtsc.h"
#include "h264.h"
#include "h265.h"
#include "http_parser.h"
#include "json.h"
#include "langcodes.h"
#include "mp4_generic.h"
#include "offline_attempt.h"
#include "procs.h"
#include "shared_memory.h"
#include "socket.h"
#include "timing.h"
#include "triggers.h"
#include "url.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fcntl.h>
#include <semaphore.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

enum Util::trackSortOrder Util::defaultTrackSortOrder = TRKSORT_DEFAULT;

/// Calls strftime using the current local time, returning empty string on any error.
static std::string strftime_now(const std::string &format){
  time_t rawtime;
  char buffer[80];
  time(&rawtime);
  struct tm timebuf;
  struct tm *timeinfo = localtime_r(&rawtime, &timebuf);
  if (!timeinfo || !strftime(buffer, 80, format.c_str(), timeinfo)){return "";}
  return buffer;
}

std::string Util::codecString(const std::string & codec, const std::string & initData, bool webCodec) {
  if (codec == "H264"){
    std::stringstream r;
    r << "avc1";
    if (initData.size() >= 4){
      r << ".";
      r << std::hex << std::setw(2) << std::setfill('0') << (int)initData[1] << std::dec;
      r << std::hex << std::setw(2) << std::setfill('0') << (int)initData[2] << std::dec;
      r << std::hex << std::setw(2) << std::setfill('0') << (int)initData[3] << std::dec;
    }
    return r.str();
  }
  if (codec == "HEVC"){
    std::stringstream r;
    r << "hev1";
    if (!initData.size()){return r.str();}
    h265::initData init(initData);
    h265::metaInfo mInfo = init.getMeta();
    r << ".";
    switch (mInfo.general_profile_space){
    case 0: break;
    case 1: r << 'A'; break;
    case 2: r << 'B'; break;
    case 3: r << 'C'; break;
    }
    r << (unsigned long)mInfo.general_profile_idc << '.';
    uint32_t mappedFlags = 0;
    if (mInfo.general_profile_compatflags & 0x00000001ul){mappedFlags += 0x80000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000002ul){mappedFlags += 0x40000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000004ul){mappedFlags += 0x20000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000008ul){mappedFlags += 0x10000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000010ul){mappedFlags += 0x08000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000020ul){mappedFlags += 0x04000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000040ul){mappedFlags += 0x02000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000080ul){mappedFlags += 0x01000000ul;}
    if (mInfo.general_profile_compatflags & 0x00000100ul){mappedFlags += 0x00800000ul;}
    if (mInfo.general_profile_compatflags & 0x00000200ul){mappedFlags += 0x00400000ul;}
    if (mInfo.general_profile_compatflags & 0x00000400ul){mappedFlags += 0x00200000ul;}
    if (mInfo.general_profile_compatflags & 0x00000800ul){mappedFlags += 0x00100000ul;}
    if (mInfo.general_profile_compatflags & 0x00001000ul){mappedFlags += 0x00080000ul;}
    if (mInfo.general_profile_compatflags & 0x00002000ul){mappedFlags += 0x00040000ul;}
    if (mInfo.general_profile_compatflags & 0x00004000ul){mappedFlags += 0x00020000ul;}
    if (mInfo.general_profile_compatflags & 0x00008000ul){mappedFlags += 0x00010000ul;}
    if (mInfo.general_profile_compatflags & 0x00010000ul){mappedFlags += 0x00008000ul;}
    if (mInfo.general_profile_compatflags & 0x00020000ul){mappedFlags += 0x00004000ul;}
    if (mInfo.general_profile_compatflags & 0x00040000ul){mappedFlags += 0x00002000ul;}
    if (mInfo.general_profile_compatflags & 0x00080000ul){mappedFlags += 0x00001000ul;}
    if (mInfo.general_profile_compatflags & 0x00100000ul){mappedFlags += 0x00000800ul;}
    if (mInfo.general_profile_compatflags & 0x00200000ul){mappedFlags += 0x00000400ul;}
    if (mInfo.general_profile_compatflags & 0x00400000ul){mappedFlags += 0x00000200ul;}
    if (mInfo.general_profile_compatflags & 0x00800000ul){mappedFlags += 0x00000100ul;}
    if (mInfo.general_profile_compatflags & 0x01000000ul){mappedFlags += 0x00000080ul;}
    if (mInfo.general_profile_compatflags & 0x02000000ul){mappedFlags += 0x00000040ul;}
    if (mInfo.general_profile_compatflags & 0x04000000ul){mappedFlags += 0x00000020ul;}
    if (mInfo.general_profile_compatflags & 0x08000000ul){mappedFlags += 0x00000010ul;}
    if (mInfo.general_profile_compatflags & 0x10000000ul){mappedFlags += 0x00000008ul;}
    if (mInfo.general_profile_compatflags & 0x20000000ul){mappedFlags += 0x00000004ul;}
    if (mInfo.general_profile_compatflags & 0x40000000ul){mappedFlags += 0x00000002ul;}
    if (mInfo.general_profile_compatflags & 0x80000000ul){mappedFlags += 0x00000001ul;}
    r << std::hex << (unsigned long)mappedFlags << std::dec << '.';
    if (mInfo.general_tier_flag){
      r << 'H';
    }else{
      r << 'L';
    }
    r << (unsigned long)mInfo.general_level_idc;
    if (mInfo.constraint_flags[0]){
      r << '.' << std::hex << (unsigned long)mInfo.constraint_flags[0] << std::dec;
    }
    return r.str();
  }
  if (codec == "AAC"){return "mp4a.40.2";}
  if (codec == "MP3") { return webCodec ? "mp3" : "mp4a.40.34"; }
  if (codec == "AC3"){return "mp4a.a5";}
  if (codec == "EAC-3") { return "ec-3"; }
  if (codec == "AV1"){
    if (initData.size() < 4){return "av01";}// Can't determine properties. :-(
    std::stringstream r;
    r << "av01.";
    r << (int)((initData[1] & 0b11100000) >> 5); //profile
    r << ".";
    r << std::setw(2) << std::setfill('0') << (int)(initData[1] & 0b00011111); //level
    r << ((initData[2] & 0b10000000)?"H":"M"); //tier
    r << ".";
    switch (initData[2] & 0b01100000){
      case 0b00000000: r << "08"; break;
      case 0b01000000: r << "10"; break;
      case 0b01100000: r << "12"; break;
      case 0b00100000: r << "??"; break;
    }
    /// \TODO Implement the full descriptor as in https://aomediacodec.github.io/av1-isobmff/#codecsparam
    /// Init data follows this format:
    /// https://aomediacodec.github.io/av1-isobmff/#av1codecconfigurationbox-syntax
    return r.str();
  }
  if (codec == "opus") { return "opus"; }
  if (codec == "VP8") { return "vp8"; }
  if (codec == "ULAW") { return "ulaw"; }
  if (codec == "ALAW") { return "alaw"; }
  if (codec == "VP9") { return "vp09.00.10.08"; }
  return "";
}

/// Local-only helper function that replaces a variable and returns the amount of replacements done
size_t replaceVar(std::string & input, const std::string & var, const std::string & rep){
  size_t count = 0;
  const std::string withBraces = "${"+var+"}";
  const std::string noBraces = "$"+var;
  count += Util::replace(input, withBraces, rep);
  count += Util::replace(input, noBraces, rep);
  return count;
}

size_t Util::streamCustomVariables(std::string &str){
  size_t count = 0;
  // Read shared memory page containing custom variables
  static IPC::sharedPage variablePage(SHM_CUSTOM_VARIABLES, 0, false, false);
  // Check if the page needs to be reopened
  if (variablePage.mapped){
    Util::RelAccX varAccX(variablePage.mapped, false);
    if (varAccX.isReload()){variablePage.close();}
  }
  // Reopen memory page if it has been closed
  if (!variablePage.mapped){
    variablePage.init(SHM_CUSTOM_VARIABLES, 0, false, false);
    if(!variablePage.mapped){
      ERROR_MSG("Unable to substitute custom variables, as memory page %s failed to open", SHM_CUSTOM_VARIABLES);
      return 0;
    }
  }
  // Extract variables
  Util::RelAccX varAccX(variablePage.mapped, false);
  for (size_t i = 0; i < varAccX.getEndPos(); i++){
    if (varAccX.getPointer("name", i)){
      count += replaceVar(str, varAccX.getPointer("name", i), varAccX.getPointer("lastVal", i));
    }
  }
  return count;
}

/// Replaces all stream-related variables in the given 'str' with their values.
size_t Util::streamVariables(std::string &str, const std::string &streamname, const std::string &source, uint8_t depth){
  size_t replaced = 0;
  if (depth > 9){
    WARN_MSG("Reached a depth of %u when replacing stream variables", depth);
    return 0;
  }
  // If there are no variables, abort
  if (str.find('$') == std::string::npos){return 0;}
  // Find and replace any custom variables
  replaced += streamCustomVariables(str);
  replaced += replaceVar(str, "source", source);
  replaced += replaceVar(str, "datetime", "$year.$month.$day.$hour.$minute.$second");
  replaced += replaceVar(str, "day", strftime_now("%d"));
  replaced += replaceVar(str, "month", strftime_now("%m"));
  replaced += replaceVar(str, "year", strftime_now("%Y"));
  replaced += replaceVar(str, "hour", strftime_now("%H"));
  replaced += replaceVar(str, "minute", strftime_now("%M"));
  replaced += replaceVar(str, "second", strftime_now("%S"));
  replaced += replaceVar(str, "wday", strftime_now("%u")); // weekday, 1-7, monday=1
  replaced += replaceVar(str, "yday", strftime_now("%j")); // yearday, 001-366
  replaced += replaceVar(str, "week", strftime_now("%V")); // week number, 01-53
  replaced += replaceVar(str, "stream", streamname);
  if (streamname.find('+') != std::string::npos){
    std::string strbase = streamname.substr(0, streamname.find('+'));
    std::string strext = streamname.substr(streamname.find('+') + 1);
    replaced += replaceVar(str, "basename", strbase);
    replaced += replaceVar(str, "wildcard", strext);
    if (strext.size()){
      replaced += replaceVar(str, "pluswildcard", "+" + strext);
    }else{
      replaced += replaceVar(str, "pluswildcard", "");
    }
  }else{
    replaced += replaceVar(str, "basename", streamname);
    replaced += replaceVar(str, "wildcard", "");
    replaced += replaceVar(str, "pluswildcard", "");
  }
  // Continue recursively if we've replaced a variable which exposed another variable to be replaced
  if (replaced && str.find('$') != std::string::npos){replaced += streamVariables(str, streamName, source, ++depth);}
  return replaced;
}

std::string Util::getTmpFolder(){
  std::string dir;
  char *tmp_char = 0;
  if (!tmp_char){tmp_char = getenv("TMP");}
  if (!tmp_char){tmp_char = getenv("TEMP");}
  if (!tmp_char){tmp_char = getenv("TMPDIR");}
  if (tmp_char){
    dir = tmp_char;
    dir += "/mist";
  }else{
#if defined(_WIN32) || defined(_CYGWIN_)
    dir = "C:/tmp/mist";
#else
    dir = "/tmp/mist";
#endif
  }
  if (access(dir.c_str(), 0) != 0){
    mkdir(dir.c_str(),
          S_IRWXU | S_IRWXG | S_IRWXO); // attempt to create mist folder - ignore failures
  }
  return dir + "/";
}

std::string Util::certbotTokenPath() {
  return getTmpFolder() + "certbot.token";
}

std::string Util::processTokenPath() {
  return getTmpFolder() + "process.token";
}

std::string Util::readCertbotToken() {
  return readTokenFile(certbotTokenPath());
}

std::string Util::readProcessToken() {
  return readTokenFile(processTokenPath());
}

std::string Util::readTokenFile(const std::string & path) {
  // The folder is writable by everyone, so a link or another kind of file there is not the token,
  // and opening it must not wait for a writer as a pipe would.
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) { return ""; }
  char buffer[65];
  ssize_t got = -1;
  struct stat st;
  if (!fstat(fd, &st) && S_ISREG(st.st_mode)) { got = read(fd, buffer, sizeof(buffer)); }
  close(fd);
  if (got <= 0 || got >= (ssize_t)sizeof(buffer)) { return ""; }
  const std::string token(buffer, got);
  for (const char c : token) {
    if (!isalnum((unsigned char)c)) { return ""; }
  }
  return token;
}

/// Filters the streamname, removing invalid characters and converting all
/// letters to lowercase. If a '?' character is found, everything following
/// that character is deleted. The original string is modified. If a '+' or space
/// exists, then only the part before that is sanitized.
void Util::sanitizeName(std::string &streamname){
  if (!streamname.size()) { return; }
  // strip anything that isn't numbers, digits or underscores
  size_t index = streamname.find_first_of("+ ");
  if (index != std::string::npos){
    std::string preplus = streamname.substr(0, index);
    sanitizeName(preplus);
    std::string postplus = streamname.substr(index + 1);
    if (postplus.find('?') != std::string::npos){
      postplus = postplus.substr(0, (postplus.find('?')));
    }
    // This part can be a path, but no line break and no way out of the folder it is used in.
    postplus = Triggers::payloadLine(postplus);
    for (size_t pos = 0; pos <= postplus.size();) {
      const size_t end = std::min(postplus.find('/', pos), postplus.size());
      if (postplus.compare(pos, end - pos, "..") == 0) {
        postplus.erase(pos, end - pos + 1);
      } else {
        pos = end + 1;
      }
    }
    streamname = preplus + "+" + postplus;
    return;
  }
  for (std::string::iterator i = streamname.end() - 1; i >= streamname.begin(); --i){
    if (*i == '?'){
      streamname.erase(i, streamname.end());
      break;
    }
    if (!isalpha(*i) && !isdigit(*i) && *i != '_' && *i != '.' && *i != '-'){
      streamname.erase(i);
    }else{
      *i = tolower(*i);
    }
  }
}

bool Util::nameFitsCommand(const std::string & streamname) {
  const size_t plus = streamname.find('+');
  if (plus == std::string::npos) { return true; }
  const std::string chosen = streamname.substr(plus + 1);
  return chosen.find_first_of(" '\"\\$") == std::string::npos && chosen.compare(0, 1, "-");
}

/// Whether a source or target is a command with variables that this stream's name does not fit.
static bool nameBreaksCommand(const std::string & command, const std::string & streamname) {
  const size_t scheme = command.find("-exec:");
  return scheme != std::string::npos && command.find('$') != std::string::npos &&
    command.find_first_of(":/ ") == scheme + 5 && !Util::nameFitsCommand(streamname);
}

/// Initalizes the packetSorter in sync mode.
Util::packetSorter::packetSorter(){
  dequeMode = false;
}

/// Sets sync mode on if true (sync), off if false (async).
void Util::packetSorter::setSyncMode(bool synced){
  if (dequeMode != !synced){
    dequeMode = !synced;
    if (!dequeMode){
      //we've switched away from deque
      for (std::deque<Util::sortedPageInfo>::iterator it = dequeBuffer.begin(); it != dequeBuffer.end(); ++it){
        insert(*it);
      }
      dequeBuffer.clear();
    }else{
      //we've switched away from set
      for (std::set<Util::sortedPageInfo>::iterator it = setBuffer.begin(); it != setBuffer.end(); ++it){
        insert(*it);
      }
      setBuffer.clear();
    }
  }
}

/// Returns true if we're synced, false if async.
bool Util::packetSorter::getSyncMode() const{return !dequeMode;}

/// Returns the amount of packets currently in the sorter.
size_t Util::packetSorter::size() const{
  if (dequeMode){return dequeBuffer.size();}else{return setBuffer.size();}
}

/// Clears all packets from the sorter; does not reset mode.
void Util::packetSorter::clear(){
  dequeBuffer.clear();
  setBuffer.clear();
}

/// Returns a pointer to the first packet in the sorter.
const Util::sortedPageInfo * Util::packetSorter::begin() const{
  if (dequeMode){
    return &*dequeBuffer.begin();
  }else{
    return &*setBuffer.begin();
  }
}

/// Returns the time of the first non-ghost packet in the sorter, or zero if none available.
uint64_t Util::packetSorter::nonGhost() const{
  if (dequeMode){
    for (std::deque<sortedPageInfo>::const_iterator it = dequeBuffer.begin(); it != dequeBuffer.end(); ++it){
      if (!it->ghostPacket && !it->unavailable){return it->time;}
    }
    return 0;
  }else{
    for (std::set<sortedPageInfo>::const_iterator it = setBuffer.begin(); it != setBuffer.end(); ++it){
      if (!it->ghostPacket && !it->unavailable){return it->time;}
    }
    return 0;
  }
}

/// Inserts a new packet in the sorter.
void Util::packetSorter::insert(const sortedPageInfo &pInfo){
  if (dequeMode){
    dequeBuffer.push_back(pInfo);
  }else{
    setBuffer.insert(pInfo);
  }
}

/// Removes the given track ID packet from the sorter. Removes at most one packet, make sure to prevent duplicates elsewhere!
void Util::packetSorter::dropTrack(size_t tid){
  if (dequeMode){
    for (std::deque<Util::sortedPageInfo>::iterator it = dequeBuffer.begin(); it != dequeBuffer.end(); ++it){
      if (it->tid == tid){
        dequeBuffer.erase(it);
        return;
      }
    }
  }else{
    for (std::set<Util::sortedPageInfo>::iterator it = setBuffer.begin(); it != setBuffer.end(); ++it){
      if (it->tid == tid){
        setBuffer.erase(it);
        return;
      }
    }
  }
}

/// Removes the first packet from the sorter and inserts the given packet.
void Util::packetSorter::replaceFirst(const sortedPageInfo &pInfo){
  if (dequeMode){
    //in deque mode, insertion of the new packet is at the back
    //this works, as a failure to retrieve a packet will swap the front entry to the back as well
    dequeBuffer.pop_front();
    dequeBuffer.push_back(pInfo);
  }else{
    setBuffer.erase(setBuffer.begin());
    setBuffer.insert(pInfo);
  }
}

/// Removes the first packet from the sorter and inserts it back at the end. No-op for sync mode.
void Util::packetSorter::moveFirstToEnd(){
  if (dequeMode){
    Util::sortedPageInfo & ntry = dequeBuffer.front();
    ntry.unavailable = true;
    dequeBuffer.push_back(ntry);
    dequeBuffer.pop_front();
  }
}

/// Returns true if there is an entry in the sorter for the given track ID.
bool Util::packetSorter::hasEntry(size_t tid) const{
  if (dequeMode){
    for (std::deque<Util::sortedPageInfo>::const_iterator it = dequeBuffer.begin(); it != dequeBuffer.end(); ++it){
      if (it->tid == tid){return true;}
    }
  }else{
    for (std::set<Util::sortedPageInfo>::const_iterator it = setBuffer.begin(); it != setBuffer.end(); ++it){
      if (it->tid == tid){return true;}
    }
  }
  return false;
}

/// Fills toFill with track IDs of tracks that are in the sorter.
void Util::packetSorter::getTrackList(std::set<size_t> &toFill) const{
  toFill.clear();
  if (dequeMode){
    for (std::deque<Util::sortedPageInfo>::const_iterator it = dequeBuffer.begin(); it != dequeBuffer.end(); ++it){
      toFill.insert(it->tid);
    }
  }else{
    for (std::set<Util::sortedPageInfo>::const_iterator it = setBuffer.begin(); it != setBuffer.end(); ++it){
      toFill.insert(it->tid);
    }
  }
}

/// Fills toFill with track IDs and current playback position of tracks that are in the sorter.
void Util::packetSorter::getTrackList(std::map<size_t, uint64_t> &toFill) const{
  toFill.clear();
  if (dequeMode){
    for (std::deque<Util::sortedPageInfo>::const_iterator it = dequeBuffer.begin(); it != dequeBuffer.end(); ++it){
      toFill[it->tid] = it->time;
    }
  }else{
    for (std::set<Util::sortedPageInfo>::const_iterator it = setBuffer.begin(); it != setBuffer.end(); ++it){
      toFill[it->tid] = it->time;
    }
  }
}

JSON::Value Util::getStreamConfig(const std::string &streamname){
  JSON::Value result;
  if (streamname.size() > 100){
    FAIL_MSG("Stream opening denied: %s is longer than 100 characters (%zu).", streamname.c_str(),
             streamname.size());
    return result;
  }
  std::string smp = streamname.substr(0, streamname.find_first_of("+ "));

  char tmpBuf[NAME_BUFFER_SIZE];
  snprintf(tmpBuf, NAME_BUFFER_SIZE, SHM_STREAM_CONF, smp.c_str());
  Util::DTSCShmReader rStrmConf(tmpBuf);
  DTSC::Scan stream_cfg = rStrmConf.getScan();
  if (!stream_cfg){
    // This only picks the message, so it does not wait for a page that no controller may create.
    if (!Util::getGlobalConfig("defaultStream", false)) {
      WARN_MSG("Could not get stream '%s' config!", smp.c_str());
    } else {
      INFO_MSG("Could not get stream '%s' config, not emitting WARN message because fallback is "
               "configured",
               smp.c_str());
    }
    return result;
  }
  return stream_cfg.asJSON();
}

/// Whether the controller withdrew the configuration page of this stream: the stream is configured,
/// but its page could not be written and was removed. Without a controller, or with one that does
/// not publish this, no stream reads as withdrawn.
bool Util::streamConfigWithdrawn(const std::string & streamname) {
  const std::string base = streamname.substr(0, streamname.find_first_of("+ "));
  IPC::sharedPage globCfg(SHM_GLOBAL_CONF, 0, false, false);
  if (!globCfg.mapped) { return false; }
  Util::RelAccX cfgData(globCfg.mapped);
  if (!cfgData.isReady()) { return false; }
  const Util::RelAccXFieldData field = cfgData.getFieldData(GLOBAL_CONF_WITHDRAWN);
  if ((field.type & 0xF0) != RAX_STRING) { return false; }
  const char *list = cfgData.getPointer(field);
  const std::string names(list, strnlen(list, field.size));
  if (names == "*") { return true; }
  size_t start = 0;
  while (start < names.size()) {
    size_t end = names.find(' ', start);
    if (end == std::string::npos) { end = names.size(); }
    if (names.compare(start, end - start, base) == 0) { return true; }
    start = end + 1;
  }
  return false;
}

JSON::Value Util::getGlobalConfig(const std::string & optionName, bool waitForPage) {
  IPC::sharedPage globCfg(SHM_GLOBAL_CONF, 0, false, waitForPage);
  if (!globCfg.mapped){
    if (waitForPage) {
      FAIL_MSG("Could not open global configuration options to read setting for '%s'", optionName.c_str());
    }
    return JSON::Value();
  }
  Util::RelAccX cfgData(globCfg.mapped);
  if (!cfgData.isReady()){
    if (waitForPage) {
      FAIL_MSG("Global configuration options not ready; cannot read setting for '%s'", optionName.c_str());
    }
    return JSON::Value();
  }
  Util::RelAccXFieldData dataField = cfgData.getFieldData(optionName);
  switch (dataField.type & 0xF0){
  case RAX_INT:
  case RAX_UINT:
    // Integer types, return JSON::Value integer
    return JSON::Value(cfgData.getInt(dataField));
  case RAX_RAW:
  case RAX_STRING:
    // String types, return JSON::Value string
    return JSON::Value(std::string(cfgData.getPointer(dataField), cfgData.getSize(optionName)));
  default:
    // Unimplemented types
    FAIL_MSG("Global configuration setting for '%s' is not an implemented datatype!", optionName.c_str());
    return JSON::Value();
  }
}

/// Checks if the given streamname has an active input serving it. Returns true if this is the case.
/// Assumes the streamname has already been through sanitizeName()!
bool Util::streamAlive(std::string &streamname){
  char semName[NAME_BUFFER_SIZE];
  snprintf(semName, NAME_BUFFER_SIZE, SEM_INPUT, streamname.c_str());
  IPC::semaphore playerLock(semName, O_RDWR, ACCESSPERMS, 0, true);
  if (!playerLock){return false;}
  if (!playerLock.tryWait()){
    playerLock.close();
    return true;
  }else{
    playerLock.post();
    playerLock.close();
    return false;
  }
}

/// Checks if a singular pull input (for example an always-on SRT listener) holds the pull lock of
/// the given streamname. Such an input does not hold SEM_INPUT and may not have a stream state page
/// until data arrives, so streamAlive() alone cannot see it.
/// Assumes the streamname has already been through sanitizeName()!
bool Util::streamPullAlive(const std::string & streamname) {
  std::string semName = "/MstSemPull_" + streamname;
  IPC::semaphore pullLock(semName.c_str(), O_RDWR, ACCESSPERMS, 0, true);
  if (!pullLock) { return false; }
  if (!pullLock.tryWait()) {
    pullLock.close();
    return true;
  }
  pullLock.post();
  pullLock.close();
  return false;
}

/// Makes way for a new source of a process-controlled stream whose previous source ended. The
/// buffer that source left plays out to its processes and readers, and once none is left it
/// signals drain (SHUTDOWN) and stays for a late reader until its inactivity timeout, refusing or
/// delaying any new source meanwhile. This asks that buffer to stop as soon as nothing reads it
/// any more, and waits until it is gone: at once when it already drained, after its last reader
/// when one still plays it out. A buffer whose source came back, and any other stream, stay.
void Util::replaceDrainedProcessingBuffer(const std::string & streamname) {
  std::string name = streamname;
  if (!streamAlive(name)) { return; }
  char pageName[NAME_BUFFER_SIZE];
  snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_STATE, streamname.c_str());
  IPC::sharedPage state(pageName, STRMSTATE_PAGE_LEN, false, false);
  if (!state || state.len <= STRMSTATE_PROCESS_SOURCE_EOF_OFFSET) { return; }
  const auto sourceEnded = [&]() {
    return state.mapped[STRMSTATE_PROCESS_SOURCE_EOF_OFFSET] &&
      (state.mapped[0] == STRMSTAT_SHUTDOWN || state.mapped[0] == STRMSTAT_WAIT);
  };
  if (!sourceEnded()) { return; }
  INFO_MSG("Asking the buffer %s left after its source ended to stop once nothing reads it", streamname.c_str());
  state.mapped[STRMSTATE_PROCESS_REPLACE_OFFSET] = 1;
  // The buffer looks once per serve loop. Its own inactivity timeout ends it when a reader stops
  // making progress, so this wait ends with it. A stopping buffer marks itself off before it
  // releases the stream, so off still means it is on its way out.
  const auto leaving = [&]() { return sourceEnded() || state.mapped[0] == STRMSTAT_OFF; };
  while (streamAlive(name) && leaving() && !Util::Config::stopRequested()) { Util::sleep(50); }
}

/// Returns the PID an active input or pull process published for the given streamname,
/// preferring the input PID over the pull PID. Returns 0 when neither page exists or the
/// published process is no longer running.
pid_t Util::streamInputPid(const std::string & streamname) {
  const char *pages[] = {SHM_STREAM_IPID, SHM_STREAM_PPID};
  for (size_t i = 0; i < sizeof(pages) / sizeof(*pages); ++i) {
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, pages[i], streamname.c_str());
    IPC::sharedPage pidPage(pageName, 8, false, false);
    if (!pidPage) { continue; }
    const uint64_t pid = *(uint64_t *)(pidPage.mapped);
    if (pid > 1 && pid <= INT32_MAX && Util::Procs::isRunning((pid_t)pid)) { return (pid_t)pid; }
  }
  return 0;
}

/// Reads the active tags of an exact-matching (already sanitized) streamname into tags: those the
/// controller lists for it, or else those configured for it. Returns false, with tags empty, when
/// neither can be read: the tags are unknown then, which is not the same as having none.
bool Util::streamTags(const std::string & streamname, std::set<std::string> & tags) {
  tags.clear();
  IPC::sharedPage shmStreams(SHM_STATE_STREAMS, 0, false, false);
  Util::RelAccX rlxStreams(shmStreams ? shmStreams.mapped : 0);
  if (shmStreams && rlxStreams.isReady()) {
    uint64_t startPos = rlxStreams.getDeleted();
    uint64_t endPos = rlxStreams.getEndPos();
    for (uint64_t cPos = startPos; cPos < endPos; ++cPos) {
      const std::string & strm = rlxStreams.getPointer("stream", cPos);
      if (strm != streamname) { continue; }

      // Found it! Fill and return, since only one match can exist.
      std::string list = rlxStreams.getPointer("tags", cPos);
      while (list.size()) {
        size_t endPos = list.find(' ');
        if (!endPos) {
          // extra space, ignore
          list.erase(0, 1);
          continue;
        }
        if (endPos == std::string::npos) { endPos = list.size(); }
        tags.insert(list.substr(0, endPos));
        if (endPos == list.size()) { break; }
        list.erase(0, endPos + 1);
      }
      return true;
    }
  }
  // Not listed, or no list: the tags configured for it.
  const JSON::Value stream_cfg = getStreamConfig(streamname);
  if (!stream_cfg) { return false; }
  if (stream_cfg.isMember("tags")) {
    jsonForEachConst (stream_cfg["tags"], it) { tags.insert(it->asStringRef()); }
  }
  return true;
}

/// Checks if the given stream is matched by the given matchString.
/// Currently checks:
/// - exact matches
/// - wildcard matching when ending in '+'
/// - wildcard matching when containing a single '*'
/// - tag matches (when starting with '#')
/// A tag match of a stream whose tags cannot be read gives unknownTagMatches: true where matching
/// leads to a check (a trigger whose handler decides), false where it grants something (a token
/// limited to the tag).
bool Util::streamMatches(const std::string & stream, const std::string & matchString, bool unknownTagMatches) {
  // Exact match check
  if (stream == matchString) { return true; }

  // Wildcard match, when ending in '+'
  if (*matchString.rbegin() == '+' && stream.substr(0, matchString.size()) == matchString) { return true; }

  // Tag match, when starting with #
  if (matchString[0] == '#') {
    std::set<std::string> tags;
    if (!streamTags(stream, tags)) { return unknownTagMatches; }
    return tags.count(matchString.substr(1));
  }

  // Wildcard match, when containing a single '*' (further appearances are taken verbatim and thus can't match)
  size_t aster = matchString.find_first_of('*');
  if (aster == std::string::npos) { return false; }
  const std::string front = matchString.substr(0, aster);
  const std::string back = matchString.substr(matchString.find('*') + 1);
  if (stream.size() >= front.size() + back.size() && stream.substr(0, front.size()) == front &&
      stream.substr(stream.size() - back.size()) == back) {
    return true;
  }

  // fallback response
  return false;
}

bool Util::checkStreamKey(std::string & streamName) {
  IPC::sharedPage shmKeys(SHM_STREAMKEYS, 0, false, false);
  // Abort silently if page cannot be loaded
  if (!shmKeys) { return false; }

  Util::RelAccX rlxKeys(shmKeys.mapped);
  // Abort silently if page cannot be loaded
  if (!rlxKeys.isReady()) { return false; }
  Util::RelAccXFieldData keyField = rlxKeys.getFieldData("key");
  Util::RelAccXFieldData streamField = rlxKeys.getFieldData("stream");

  uint64_t startPos = rlxKeys.getDeleted();
  uint64_t endPos = rlxKeys.getEndPos();
  for (uint64_t cPos = startPos; cPos < endPos; ++cPos) {
    if (streamName == rlxKeys.getPointer(keyField, cPos)) {
      streamName = rlxKeys.getPointer(streamField, cPos);
      return true;
    }
  }
  return false;
}

/// Names the stream whose source was approved. Processes inherit it from whoever started them.
static const char *const PRIVATE_NAMES_ENV = "MIST_PRIVATE_SOURCE_NAMES";

bool Util::privateNamesApproved(const std::string & streamname) {
  const char *approved = getenv(PRIVATE_NAMES_ENV);
  return approved && streamname.size() && streamname == approved;
}

/// The arguments of an input command as they may be logged: the source among them as
/// HTTP::logTarget shows it.
static std::string shownArguments(const std::deque<std::string> & args, const std::string & source) {
  std::string shown;
  for (const std::string & a : args) { shown += "'" + (a == source ? HTTP::logTarget(a) : a) + "' "; }
  return shown;
}

/// Assures the input for the given stream name is active.
/// Does stream name sanitation first, followed by a stream name length check (<= 100 chars).
/// Then, checks if an input is already active by running streamAlive(). If yes, return true.
/// If no, loads up the server configuration and attempts to start the given stream according to
/// current configuration. At this point, fails and aborts if MistController isn't running.
bool Util::startInput(std::string streamname, std::string filename, bool forkFirst, bool isProvider,
                      const std::map<std::string, std::string> & overrides, pid_t *spawn_pid, bool *outOffline) {
  // An approval that this process was started with is not for the source it starts now.
  if (getenv(PRIVATE_NAMES_ENV)) { unsetenv(PRIVATE_NAMES_ENV); }
  const bool givenSource = filename.size();
  sanitizeName(streamname);
  if (streamname.size() > 100){
    FAIL_MSG("Stream opening denied: %s is longer than 100 characters (%zu).", streamname.c_str(),
             streamname.size());
    return false;
  }
  clearStreamOffline(streamname);

  // The page name is inherited only across the actual spawn boundary. Keeping
  // it in the process-global environment during the startup wait would let
  // concurrent or nested attempts overwrite each other's result channel.
  OfflineAttemptResult attempt(outOffline);

  // Check if the stream is already active.
  // If yes, don't activate again to prevent duplicate inputs.
  // It's still possible a duplicate starts anyway, this is caught in the inputs initializer.
  // Note: this uses the _whole_ stream name, including + (if any).
  // This means "test+a" and "test+b" have separate locks and do not interact with each other.
  uint8_t streamStat = getStreamStatus(streamname);
  // Wait for a maximum of 240 x 250ms sleeps = 60 seconds. A caller that is told to stop while
  // waiting gives up: it would not use the stream any more.
  size_t sleeps = 0;
  while (++sleeps < 240 && streamStat != STRMSTAT_OFF && streamStat != STRMSTAT_OFFLINE &&
         streamStat != STRMSTAT_READY && (!isProvider || streamStat != STRMSTAT_WAIT)) {
    if (streamStat == STRMSTAT_BOOT && overrides.count("throughboot")){break;}
    if (Util::Config::stopRequested()) {
      INFO_MSG("Stopped while waiting for stream %s to become available", streamname.c_str());
      return false;
    }
    Util::sleep(250);
    streamStat = getStreamStatus(streamname);
  }
  if (streamAlive(streamname) && !overrides.count("alwaysStart")){
    MEDIUM_MSG("Stream %s already active; continuing", streamname.c_str());
    return true;
  }

  /*
   * OLD CODE FOR HARDLIMITS.
   * Maybe re-enable?
   * Still sorta-works, but undocumented...
  {
    IPC::ConfigWrapper confLock(15);
    if (confLock){
      IPC::sharedPage mistConfOut(SHM_CONF, DEFAULT_CONF_PAGE_SIZE);
      DTSC::Scan config = DTSC::Scan(mistConfOut.mapped, mistConfOut.len);
      //Abort if we loaded a config and there is a hardlimit active in it.
      if (config && config.getMember("hardlimit_active")){return false;}
    }
  }
  */

  // Find stream base name
  std::string smp = streamname.substr(0, streamname.find_first_of("+ "));
  // check if base name (everything before + or space) exists
  JSON::Value stream_cfg = getStreamConfig(streamname);
  // A stream whose page the controller withdrew is configured, but its settings cannot be read. A
  // source given by the caller or a trigger would start it with built-in defaults instead: without
  // its processes, with every original track visible. The page may be written again shortly.
  for (size_t tries = 0; !stream_cfg && streamConfigWithdrawn(smp); ++tries) {
    if (tries >= 20 || Util::Config::stopRequested()) {
      FAIL_MSG("Not starting stream %s: the controller could not write its configuration page", streamname.c_str());
      return false;
    }
    Util::sleep(250);
    stream_cfg = getStreamConfig(streamname);
  }
  if (!stream_cfg){
    HIGH_MSG("Stream %s not configured - attempting to ignore", streamname.c_str());
  }
  // A simulated live stream has one source. A source that holds the stream's pull lock without its
  // buffer is still reading its whole source for the header, which takes minutes for a long VoD on
  // a busy node: wait for it as for a source started here. A second source would feed the same
  // buffer, and its tracks would be added after readers declared theirs.
  if (filename.find("push://INTERNAL_") != 0 && !overrides.count("alwaysStart") && stream_cfg.isMember("realtime") &&
      stream_cfg["realtime"].asBool() && streamPullAlive(streamname)) {
    INFO_MSG("Simulated live source of stream %s is still starting; waiting for it", streamname.c_str());
    size_t waits = 0;
    while (!streamAlive(streamname) && streamPullAlive(streamname) && ++waits < 240) {
      if (Util::Config::stopRequested()) {
        INFO_MSG("Stopped while waiting for stream %s to become available", streamname.c_str());
        return false;
      }
      Util::sleep(250);
    }
    if (streamAlive(streamname)) { return true; }
    if (streamPullAlive(streamname)) {
      WARN_MSG("Simulated live source of stream %s did not start its buffer within %zu seconds", streamname.c_str(), waits / 4);
      return false;
    }
    INFO_MSG("Simulated live source of stream %s left without starting it; starting a new one", streamname.c_str());
  }
  /*LTS-START*/
  if (!filename.size()){
    if (stream_cfg && stream_cfg.isMember("hardlimit_active")){return false;}
    if (Triggers::shouldTrigger("STREAM_LOAD", streamname)) {
      if (!Triggers::doTrigger("STREAM_LOAD", streamname, streamname)) { return false; }
    }
    if (Triggers::shouldTrigger("STREAM_SOURCE", streamname)) {
      Triggers::Result triggerResult;
      triggerResult.response = filename;
      Triggers::doTrigger("STREAM_SOURCE", streamname, streamname, false, triggerResult);
      if (triggerResult.action == Triggers::ACT_OFFLINE) {
        INFO_MSG("STREAM_SOURCE reports %s offline: %s", streamname.c_str(), triggerResult.reason.c_str());
        Util::setStreamOffline(streamname);
        attempt.markOffline();
        Util::reportAttemptOffline();
        return false;
      }
      if (triggerResult.action == Triggers::ACT_VALUE || triggerResult.action == Triggers::ACT_KEEP) {
        filename = triggerResult.response;
      }
    }
  }
  /*LTS-END*/

  // The override is for a source that the caller gave, not for one that is looked up here.
  const bool literalSource = givenSource && overrides.count(LITERAL_SOURCE_OVERRIDE);

  // Only use configured source if not manually overridden. Abort if no config is available.
  if (!filename.size()){
    if (!stream_cfg || !stream_cfg.isMember("source") || !stream_cfg["source"].isString() || !stream_cfg["source"]){
      MEDIUM_MSG("Stream %s not configured, no source manually given, cannot start", streamname.c_str());
      return false;
    }
    filename = stream_cfg["source"].asStringRef();
  }

  if (!literalSource && nameBreaksCommand(filename, streamname)) {
    FAIL_MSG("Not starting stream %s: its name cannot be part of the command of its source", streamname.c_str());
    return false;
  }

  bool hadOriginal = getenv("MIST_ORIGINAL_SOURCE");
  if (!hadOriginal){setenv("MIST_ORIGINAL_SOURCE", filename.c_str(), 1);}
  if (!literalSource) { streamVariables(filename, streamname); }
  const JSON::Value input = getInputBySource(filename, isProvider);
  if (!input){return false;}

  // Generate arguments for commandline
  std::deque<std::string> args;
  if (input.isMember("exec") && input["exec"].isString()) {
    args.push_back(Util::getMyPath() + input["exec"].asStringRef());
  } else {
    args.push_back(Util::getMyPath() + "MistIn" + input["name"].asStringRef());
  }
  std::map<std::string, std::string> effectiveOverrides = overrides;
  bool isInternalPush = filename.find("push://INTERNAL_") == 0;
  if (!isInternalPush && stream_cfg.isMember("realtime") && stream_cfg["realtime"].asBool() && !effectiveOverrides.count("realtime")) {
    effectiveOverrides["realtime"] = "1";
  }
  Util::optionsToArguments(stream_cfg, input, args, effectiveOverrides);

  // Set debug level if needed
  if (Util::printDebugLevel != DEBUG && !stream_cfg.isMember("debug")) {
    args.push_back("--debug");
    args.push_back(std::to_string(Util::printDebugLevel));
  }

  // Add streamname option and filename positional argument
  args.push_back("-s");
  args.push_back(streamname);
  args.push_back(filename);

  if (Util::printDebugLevel >= DLVL_MEDIUM) {
    JSON::Value shownCfg = stream_cfg;
    if (shownCfg.isMember("source")) { shownCfg["source"] = HTTP::logTarget(shownCfg["source"].asString()); }
    MEDIUM_MSG("Options: %s", shownCfg.toString().c_str());
    MEDIUM_MSG("Starting process: %s", shownArguments(args, filename).c_str());
  }

  // Set environment variable so we can know if we have a provider when re-exec'ing.
  if (isProvider) { setenv("MISTPROVIDER", "1", 1); }

  Util::Procs::setHandler();

  const bool privateNames = overrides.count(PRIVATE_NAMES_OVERRIDE);
  if (privateNames) { setenv(PRIVATE_NAMES_ENV, streamname.c_str(), 1); }

  if (!forkFirst) {
    DONTEVEN_MSG("Not forking");
    for (auto sock : Util::Procs::socketList) { close(sock); }
    Socket::Connection io(0, 1);
    io.drop();
    INFO_MSG("Starting %s", args.begin()->c_str());
    attempt.advertiseForExec();
    std::vector<char *> argv = Util::dequeToArgv(args);
    if (!argv.size()) {
      FAIL_MSG("Invalid arguments for input command - aborting");
      _exit(43);
    }
    execvp(argv[0], argv.data());
    FAIL_MSG("Starting process %s failed: %s", argv[0], strerror(errno));
    _exit(42);
  }

  int fdErr = STDERR_FILENO;
  pid_t pid = attempt.runWithAdvertisement([&]() { return Util::Procs::StartPiped(args, 0, 0, &fdErr); });
  if (privateNames) { unsetenv(PRIVATE_NAMES_ENV); }
  if (!hadOriginal){unsetenv("MIST_ORIGINAL_SOURCE");}
  if (!pid) {
    FAIL_MSG("Starting process for stream %s failed: %s", streamname.c_str(), strerror(errno));
    return false;
  }

  if (overrides.count("singular")) {
    Util::Procs::setHandler();
  }else{
    Util::Procs::forget(pid);
  }

  if (spawn_pid) { *spawn_pid = pid; }

  if (overrides.count("dontWaitForStream")) { return true; }

  unsigned int waiting = 0;
  bool throughBoot = overrides.count("throughboot");
  // Not every process that starts an input is active, so only a change while waiting is a stop.
  const bool wasActive = Util::Config::is_active;
  while (!streamAlive(streamname) && ++waiting < 240) {
    if (wasActive && !Util::Config::is_active) { break; }
    if (!Util::Procs::isRunning(pid)){
      FAIL_MSG("Input process (PID %d, command: %s) shut down before stream coming online, aborting.", pid,
               shownArguments(args, filename).c_str());
      break;
    } else if (throughBoot) {
      streamStat = getStreamStatus(streamname);
      if (streamStat == STRMSTAT_BOOT || streamStat == STRMSTAT_WAIT || streamStat == STRMSTAT_READY) { return true; }
    }
    Util::wait(250);
  }

  return streamAlive(streamname);
}

JSON::Value Util::getInputBySource(const std::string &filename, bool isProvider){
  std::string tmpFn = filename;
  if (tmpFn.find('?') != std::string::npos){tmpFn.erase(tmpFn.find('?'), std::string::npos);}
  JSON::Value ret;

  // Attempt to load up configuration and find this stream
  Util::DTSCShmReader rCapa(SHM_CAPA);
  DTSC::Scan inputs = rCapa.getMember("inputs");
  // Abort if not available
  if (!inputs){
    FAIL_MSG("Capabilities not available, aborting! Is MistController running?");
    return JSON::Value();
  }

  // check in curConf for <naam>-priority/source_match
  bool selected = false;
  long long int curPrio = -1;
  DTSC::Scan input;
  unsigned int input_size = inputs.getSize();
  bool noProviderNoPick = false;
  for (unsigned int i = 0; i < input_size; ++i){
    DTSC::Scan tmp_input = inputs.getIndice(i);

    // if name prefix based match, always force 99 priority
    if (tmp_input.getMember("name")){
      std::string inPrefix = tmp_input.getMember("name").asString() + ":";
      if (tmpFn.size() > inPrefix.size()){
        Util::stringToLower(inPrefix);
        std::string fnPrefix = tmpFn.substr(0, inPrefix.size());
        Util::stringToLower(fnPrefix);
        if (inPrefix == fnPrefix){
          if (tmp_input.getMember("non-provider") && !isProvider){
            noProviderNoPick = true;
            continue;
          }
          curPrio = 99;
          selected = true;
          input = tmp_input;
        }
      }
    }

    // if match for this source and priority is higher than the highest priority seen so far
    if (tmp_input.getMember("source_match") && curPrio < tmp_input.getMember("priority").asInt()){
      auto checkFunc = [&](const std::string & source) {
        size_t aster = source.find('*');
        if (aster == std::string::npos) {
          if (tmpFn == source) {
            if (tmp_input.getMember("non-provider") && !isProvider){
              noProviderNoPick = true;
              return;
            }
            curPrio = tmp_input.getMember("priority").asInt();
            selected = true;
            input = tmp_input;
          }
          return;
        }
        const std::string front = source.substr(0, aster);
        const std::string back = source.substr(source.find('*') + 1);

        if (tmpFn.size() >= front.size()+back.size() && tmpFn.substr(0, front.size()) == front && tmpFn.substr(tmpFn.size() - back.size()) == back){
          if (tmp_input.getMember("non-provider") && !isProvider){
            noProviderNoPick = true;
            return;
          }
          curPrio = tmp_input.getMember("priority").asInt();
          selected = true;
          input = tmp_input;
        }
      };
      if (tmp_input.getMember("source_match").getSize()) {
        for (unsigned int j = 0; j < tmp_input.getMember("source_match").getSize(); ++j) {
          checkFunc(tmp_input.getMember("source_match").getIndice(j).asString());
        }
      } else {
        checkFunc(tmp_input.getMember("source_match").asString());
      }
    }
  }
  if (!selected){
    if (noProviderNoPick){
      INFO_MSG("Not a media provider for input: %s", HTTP::logTarget(tmpFn).c_str());
    }else{
      FAIL_MSG("No compatible input found for: %s", HTTP::logTarget(tmpFn).c_str());
    }
  }else{
    MEDIUM_MSG("Matched input: %s (%s)", input.getMember("name").asString().c_str(), HTTP::logTarget(tmpFn).c_str());
    ret = input.asJSON();
  }
  return ret;
}

void Util::optionsToArguments(const JSON::Value conf, const JSON::Value & capa, std::deque<std::string> & args,
                              const std::map<std::string, std::string> & overrides) {
  for (std::string argType : {"required", "optional", "internal"}) {
    if (!capa.isMember(argType)) { continue; }
    jsonForEachConst (capa[argType], it) {
      // No option to set? Skip.
      if (!it->isMember("option")) { continue; }
      // Not overridden? Skip if either internal or not configured.
      if (!overrides.count(it.key()) && (argType == "internal" || !conf.isMember(it.key()))) { continue; }

      // Read from override if set, otherwise read from config.
      JSON::Value val = overrides.count(it.key()) ? JSON::Value(overrides.at(it.key())) : conf[it.key()];

      // No argument? Add option if set to true-alike value
      if (!it->isMember("type")) {
        if (val.asBool()) { args.push_back((*it)["option"].asStringRef()); }
        continue;
      }

      const std::string & T = (*it)["type"].asStringRef();

      // Inputlist? Add each entry as '--option value', in order.
      if (T == "inputlist" && val.isArray()) {
        jsonForEachConst (val, iVal) {
          args.push_back((*it)["option"].asStringRef());
          args.push_back(iVal->asString());
        }
        continue;
      }

      // Force convert to integer if numeric argument
      if (T == "uint" || T == "int" || T == "debug") { val = val.asInt(); }

      // Add the option and value converted to string
      // (since integer command line options are not technically a thing)
      args.push_back((*it)["option"].asStringRef());
      args.push_back(val.asString());
    }
  }
}

/// Opens a socket for sending commands to the local UDP API at udpApi.
/// The socket is connected to that address, so its source is the route's address (loopback for a local API) and it
/// drops every datagram that does not come from the API; an unconnected socket would bind to 0.0.0.0:<ephemeral> on
/// its first send and accept datagrams from any interface for as long as it lives.
/// It is close-on-exec because the processes that send stats also spawn children from other threads.
/// Returns null when the address does not resolve or cannot be connected to.
std::unique_ptr<Socket::UDPConnection> Util::openUDPApiSocket(const HTTP::URL & udpApi) {
  Socket::Address dest(udpApi);
  if (dest.family() == AF_UNSPEC) { return nullptr; }
  std::unique_ptr<Socket::UDPConnection> uSock(new Socket::UDPConnection(dest));
  if (!*uSock) { return nullptr; }
  fcntl(uSock->getSock(), F_SETFD, FD_CLOEXEC);
  if (!uSock->connectDestination()) { return nullptr; }
  return uSock;
}

/// Sends a message to the local UDP API port
void Util::sendUDPApi(JSON::Value & cmd){
  HTTP::URL UDPAddr(getGlobalConfig("udpApi", false).asStringRef());
  if (UDPAddr.protocol != "udp"){
    FAIL_MSG("Local UDP API address not defined; can't send command to MistController!");
    return;
  }
  std::unique_ptr<Socket::UDPConnection> uSock = openUDPApiSocket(UDPAddr);
  if (!uSock) {
    FAIL_MSG("Could not open a socket to the local UDP API at %s", HTTP::logTarget(UDPAddr.getUrl()).c_str());
    return;
  }
  // The controller takes status updates and stream tags only with this token. It is read for every
  // message because a restarted controller writes a new one while this process keeps running.
  const std::string token = readProcessToken();
  if (!token.size()) {
    uSock->SendNow(cmd.toString());
    return;
  }
  JSON::Value signedCmd = cmd;
  signedCmd["process_token"] = token;
  uSock->SendNow(signedCmd.toString());
}

/// Attempt to start a push for streamname to target.
/// streamname MUST be pre-sanitized
/// target gets variables replaced and may be altered by the PUSH_OUT_START trigger response.
/// Attempts to match the altered target to an output that can push to it.
pid_t Util::startPush(const std::string & streamname, std::string & target, int debugLvl, const JSON::Value & params) {
  // The target that a handler approves is the one that is used.
  target = Triggers::payloadLine(target);
  if (Triggers::shouldTrigger("PUSH_OUT_START", streamname)){
    std::string payload = Triggers::payload({streamname, target});
    std::string filepath_response = target;
    Triggers::Result triggerResult;
    triggerResult.response = filepath_response;
    Triggers::doTrigger("PUSH_OUT_START", payload, streamname.c_str(), false, triggerResult);
    if (triggerResult.action == Triggers::ACT_DENY) {
      filepath_response.clear();
    } else {
      filepath_response = triggerResult.response;
    }
    target = filepath_response;
  }
  if (!target.size()){
    INFO_MSG("Aborting push of stream %s - target is empty", streamname.c_str());
    return 0;
  }

  if (nameBreaksCommand(target, streamname)) {
    FAIL_MSG("Aborting push of stream %s: its name cannot be part of the command of its target", streamname.c_str());
    return 0;
  }

  // Set original target string in environment
  setenv("MST_ORIG_TARGET", target.c_str(), 1);
  //If no debug level set, default to level of starting process
  if (debugLvl < 0){debugLvl = Util::printDebugLevel;}

  // The target can hold variables like current time etc
  streamVariables(target, streamname);

  // Attempt to load up configuration and find this stream
  std::string output_bin;
  {
    Util::DTSCShmReader rCapa(SHM_CAPA);
    DTSC::Scan intl_writers = rCapa.getMember("internal_writers");
    DTSC::Scan outputs = rCapa.getMember("connectors");
    if (!outputs){
      FAIL_MSG("Capabilities not available, aborting! Is MistController running?");
      return 0;
    }
    std::string preMatch;
    size_t foundColon = target.find(':');
    if (foundColon != std::string::npos &&
        (target.size() < foundColon + 1 || target[foundColon + 1] != '/' || target[foundColon + 2] != '/')) {
      preMatch = target.substr(0, foundColon);
      Util::stringToLower(preMatch);
    }
    unsigned int outputs_size = outputs.getSize();
    if (preMatch.size()) {
      MEDIUM_MSG("Checking prefix %s", preMatch.c_str());
      for (unsigned int i = 0; i < outputs_size && !output_bin.size(); ++i) {
        std::string name = outputs.getIndiceName(i);
        Util::stringToLower(name);
        if (name == preMatch) {
          MEDIUM_MSG("Prefix %s found", preMatch.c_str());
          target.erase(0, preMatch.size() + 1);
          output_bin = Util::getMyPath() + "MistOut" + outputs.getIndice(i).getMember("name").asString();
          break;
        }
      }
    }
    for (unsigned int i = 0; i < outputs_size && !output_bin.size(); ++i){
      if (output_bin.size()) { break; }
      DTSC::Scan output = outputs.getIndice(i);
      if (output.getMember("push_urls")){
        unsigned int push_count = output.getMember("push_urls").getSize();
        for (unsigned int j = 0; j < push_count; ++j){
          if (output_bin.size()) { break; }
          std::string checkTarget = target.substr(0, target.rfind('?'));
          std::string tar_match = output.getMember("push_urls").getIndice(j).asString();
          if (*tar_match.rbegin() == '?') {
            tar_match.erase(tar_match.size() - 1);
            checkTarget = target.substr(0, target.find('?'));
          }
          std::string front = tar_match.substr(0, tar_match.find('*'));
          std::string back = tar_match.substr(tar_match.find('*') + 1);
          MEDIUM_MSG("Checking output %s: %s (%s)", outputs.getIndiceName(i).c_str(),
                     output.getMember("name").asString().c_str(), checkTarget.c_str());
          if (checkTarget.substr(0, front.size()) == front &&
              checkTarget.size() >= back.size() && checkTarget.substr(checkTarget.size() - back.size()) == back){
            output_bin = Util::getMyPath() + "MistOut" + output.getMember("name").asString();
            break;
          }
          //Check for external writer support
          if (front == "/" && back.size() && checkTarget.size() >= back.size() && checkTarget.substr(checkTarget.size() - back.size()) == back){
            HTTP::URL tUri(target);
            // If it is a remote target, we might need to spawn an external binary
            if (tUri.isLocalPath()){continue;}
            // Read configured external writers
            IPC::sharedPage extwriPage(EXTWRITERS, 0, false, false);
            if (extwriPage.mapped){
              Util::RelAccX extWri(extwriPage.mapped, false);
              if (extWri.isReady()){
                for (uint64_t i = 0; i < extWri.getEndPos(); i++){
                  char *ptr = extWri.getPointer("protocols", i);
                  if (ptr) {
                    size_t offset = 0;
                    while (offset < 256 - 4 && *(uint32_t *)(ptr + offset)) {
                      uint32_t s = *(uint32_t *)(ptr + offset);
                      if (offset + 4 + s > 256) { break; }
                      if (tUri.protocol == std::string(ptr + offset + 4, s)) {
                        output_bin = Util::getMyPath() + "MistOut" + output.getMember("name").asString();
                        break;
                      }
                      offset += 4 + s;
                    }
                  }
                }
              }
            }
            if (!output_bin.size()) {
              size_t writers = intl_writers.getSize();
              for (size_t k = 0; k < writers; ++k) {
                if (tUri.protocol == intl_writers.getIndice(k).asString()) {
                  output_bin = Util::getMyPath() + "MistOut" + output.getMember("name").asString();
                  break;
                }
              }
            }
          }
        }
      }
    }
  }

  if (!output_bin.size()){
    FAIL_MSG("No output found for target %s, aborting push.", HTTP::logTarget(target).c_str());
    return 0;
  }
  INFO_MSG("Pushing %s to %s through %s", streamname.c_str(), HTTP::logTarget(target).c_str(), output_bin.c_str());
  // Start  output.
  std::string dLvl = JSON::Value(debugLvl).asString();
  std::string paramsJSON = params.isObject() ? params.toString() : "";
  char *argv[10] = {0};
  unsigned int argIdx = 0;
  argv[argIdx++] = (char *)output_bin.c_str();
  argv[argIdx++] = (char *)"--stream";
  argv[argIdx++] = (char *)streamname.c_str();
  if (paramsJSON.size()) {
    argv[argIdx++] = (char *)"--pushparams";
    argv[argIdx++] = (char *)paramsJSON.c_str();
  }
  if (debugLvl != DEBUG){
    argv[argIdx++] = (char *)"-g";
    argv[argIdx++] = (char *)dLvl.c_str();
  }
  argv[argIdx++] = (char *)target.c_str();
  int stdErr = 2;
  // Cache return value so we can do some cleaning before we return
  pid_t ret = Util::Procs::StartPiped(argv, 0, 0, &stdErr);
  // Clean up environment
  unsetenv("MST_ORIG_TARGET");
  // Actually return the resulting PID
  return ret;
}

/// The state page (SHM_STREAM_STATE) of a stream, unmapped when it does not exist. Readers ask
/// for it many times a second, so the page last asked for (per thread) stays mapped until it is
/// replaced: the stream's input unlinks it when it ends and the next input makes a new one. Where
/// shared memory reports no link count (macOS) that cannot be seen, and it is opened for every call.
const IPC::sharedPage & Util::streamStatePage(const std::string & streamname) {
  thread_local std::string keptName;
  thread_local IPC::sharedPage kept;
  if (!kept || keptName != streamname || !kept.exists()) {
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_STATE, streamname.c_str());
    kept.init(pageName, 2, false, false);
    keptName = streamname;
  }
  return kept;
}

uint8_t Util::getStreamStatus(const std::string &streamname){
  const IPC::sharedPage & streamStatus = streamStatePage(streamname);
  if (!streamStatus){return STRMSTAT_OFF;}
  return streamStatus.mapped[0];
}

uint8_t Util::getStreamStatusPercentage(const std::string &streamname){
  const IPC::sharedPage & streamStatus = streamStatePage(streamname);
  if (!streamStatus || streamStatus.len < 2){return 0;}
  return streamStatus.mapped[1];
}

/// Returns a value that changes whenever a booting input makes progress: its startup percentage
/// and its source-read counter. A large file can take minutes to move one percentage step.
uint16_t Util::getStreamBootProgress(const std::string & streamname) {
  const IPC::sharedPage & streamStatus = streamStatePage(streamname);
  if (!streamStatus || streamStatus.len <= STRMSTATE_BOOT_ACTIVITY_OFFSET) { return 0; }
  return ((uint16_t)(uint8_t)streamStatus.mapped[1] << 8) | (uint8_t)streamStatus.mapped[STRMSTATE_BOOT_ACTIVITY_OFFSET];
}

/// Writes the status byte and clears the progress-percentage byte. Creates
/// the page if missing.
static void writeStreamState(const std::string & streamname, uint8_t status) {
  char pageName[NAME_BUFFER_SIZE];
  snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_STATE, streamname.c_str());
  IPC::sharedPage p(pageName, STRMSTATE_PAGE_LEN, false, false);
  if (!p) { p.init(pageName, STRMSTATE_PAGE_LEN, true, false); }
  if (p) {
    p.mapped[0] = status;
    if (p.len >= 2) { p.mapped[1] = 0; }
    p.master = false;
  }
}

/// See STRMSTAT_OFFLINE in defines.h.
void Util::setStreamOffline(const std::string & streamname) {
  writeStreamState(streamname, STRMSTAT_OFFLINE);
}

/// Idempotent reset of STRMSTAT_OFFLINE back to STRMSTAT_OFF.
void Util::clearStreamOffline(const std::string & streamname) {
  if (Util::getStreamStatus(streamname) == STRMSTAT_OFFLINE) { writeStreamState(streamname, STRMSTAT_OFF); }
}

/// Child-side counterpart to startInput's outOffline parameter: writes to the
/// per-attempt SHM page named in MIST_OFFLINE_RESULT_PAGE. No-op if unset.
void Util::reportAttemptOffline() {
  const char *pageName = getenv("MIST_OFFLINE_RESULT_PAGE");
  if (!pageName || !*pageName) { return; }
  IPC::sharedPage p(pageName, 1, false, false);
  if (p) { p.mapped[0] = 1; }
}

/// Whether an output with these capabilities carries a codec to a client with this user agent:
/// the codec is in its codec lists and its "exceptions" allow the user agent.
bool Util::carriesCodec(const JSON::Value & capa, const std::string & codec, const std::string & useragent) {
  bool listed = false;
  jsonForEachConst (capa["codecs"], set) {
    jsonForEachConst (*set, group) {
      jsonForEachConst (*group, entry) {
        const std::string & name = entry->asStringRef();
        if (name == codec || name == "+" + codec) { listed = true; }
      }
    }
  }
  if (!listed) { return false; }
  const std::string key = "codec:" + codec;
  return !capa["exceptions"].isMember(key) || Util::checkException(capa["exceptions"][key], useragent);
}

/// Checks if a given user agent is allowed according to the given exception.
bool Util::checkException(const JSON::Value &ex, const std::string &useragent){
  // No user agent? Always allow everything.
  if (!useragent.size()){return true;}
  if (!ex.isArray() || !ex.size()){return true;}
  bool ret = true;
  jsonForEachConst(ex, e){
    if (!e->isArray() || !e->size()){continue;}
    bool setTo = false;
    bool except = false;
    // whitelist makes the return value true if any value is contained in the UA, blacklist makes it
    // false. the '_except' variants do so only if none of the values are contained in the UA.
    if ((*e)[0u].asStringRef() == "whitelist"){
      setTo = true;
      except = false;
    }
    if ((*e)[0u].asStringRef() == "whitelist_except"){
      setTo = true;
      except = true;
    }
    if ((*e)[0u].asStringRef() == "blacklist"){
      setTo = false;
      except = false;
    }
    if ((*e)[0u].asStringRef() == "blacklist_except"){
      setTo = false;
      except = true;
    }
    if (e->size() == 1){
      ret = setTo;
      continue;
    }
    if (!(*e)[1].isArray()){continue;}
    bool match = false;
    jsonForEachConst((*e)[1u], i){
      if (useragent.find(i->asStringRef()) != std::string::npos){match = true;}
    }
    // set the (temp) return value if this was either a match in regular mode, or a non-match in except-mode.
    if (except != match){ret = setTo;}
  }
  return ret;
}

Util::DTSCShmReader::DTSCShmReader(const std::string &pageName){
  size_t attempts = 0;
  do {
    rPage.init(pageName, 0, false, false);
    ++attempts;
    if (!rPage && attempts < 5){Util::sleep(10);}
  } while (!rPage && attempts < 5);
  if (rPage){rAcc = Util::RelAccX(rPage.mapped);}
}

DTSC::Scan Util::DTSCShmReader::getMember(const std::string &indice){
  if (!rPage){return DTSC::Scan();}
  return DTSC::Scan(rAcc.getPointer("dtsc_data"), rAcc.getSize("dtsc_data")).getMember(indice.c_str());
}

DTSC::Scan Util::DTSCShmReader::getScan(){
  if (!rPage){return DTSC::Scan();}
  return DTSC::Scan(rAcc.getPointer("dtsc_data"), rAcc.getSize("dtsc_data"));
}

/// Takes an existing track list, and selects tracks from it according to the given track type and selector
std::set<size_t> Util::pickTracks(const DTSC::Meta &M, const std::set<size_t> trackList, const std::string &trackType, const std::string &trackVal){
  std::set<size_t> result;
  if (!trackVal.size()){return result;}//empty selector
  if (trackVal == "-1" || trackVal == "none"){return result;}// don't select anything in particular

  // Comma-separated list, loop over each in order.
  if (trackVal.find(',') != std::string::npos){
    std::stringstream ss(trackVal);
    std::string item;
    while (std::getline(ss, item, ',')){
      switch (item[0]){
        case '|':{//Narrow existing selection
          result = pickTracks(M, result, trackType, item.substr(1));
        } break;
        case '!':{//Remove from existing selection
          std::set<size_t> items = pickTracks(M, result, trackType, item.substr(1));
          if (items.size()){
            for (std::set<size_t>::const_iterator it = items.begin(); it != items.end(); ++it){
              result.erase(*it);
            }
          }
        } break;
        default:{ //Union with existing selection
          std::set<size_t> items = pickTracks(M, trackList, trackType, item);
          result.insert(items.begin(), items.end());
        }
      }
    }
    return result;
  }

  //Literal track ID, does not check against trackList
  size_t idx = JSON::Value(trackVal).asInt();
  if (trackVal == JSON::Value((uint64_t)idx).asString()){
    if (!M.trackValid(idx)){
      WARN_MSG("Track %zu does not exist in stream, cannot select", idx);
      return result;
    }
    if (trackType.size() && M.getType(idx) != trackType && M.getCodec(idx) != trackType){
      WARN_MSG("Track %zu is not %s (%s/%s), cannot select", idx, trackType.c_str(),
               M.getType(idx).c_str(), M.getCodec(idx).c_str());
      return result;
    }
    result.insert(idx);
    return result;
  }

  //Convert selector to lower case
  std::string trackLow = trackVal;
  Util::stringToLower(trackLow);

  // the letter i followed by a number -> track ID based selection
  if (trackLow.size() >= 2 && trackLow[0] == 'i' && trackLow[1] >= '0' && trackLow[1] <= '9') {
    size_t id = JSON::Value(trackLow.substr(1)).asInt();
    for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++) {
      if (M.getID(*it) == id) { result.insert(*it); }
    }
    return result;
  }

  //Select all tracks in trackList of the given type
  if (trackLow == "all" || trackLow == "*"){
    // select all tracks of this type
    for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
      if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){result.insert(*it);}
    }
    return result;
  }

  // Select first track
  if (trackLow == "first") {
    for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++) {
      if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType) {
        result.insert(*it);
        return result;
      }
    }
    return result;
  }

  // Select last track
  if (trackLow == "last") {
    for (std::set<size_t>::reverse_iterator it = trackList.rbegin(); it != trackList.rend(); it++) {
      if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType) {
        result.insert(*it);
        return result;
      }
    }
    return result;
  }

  // Select source track
  if (trackLow == "source") {
    for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++) {
      if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType) {
        if (M.getSourceTrack(*it) == INVALID_TRACK_ID) { result.insert(*it); }
      }
    }
    return result;
  }

  //Select highest bit rate in trackList of given type
  if (trackLow == "highbps" || trackLow == "bestbps" || trackLow == "maxbps"){
    size_t currVal = INVALID_TRACK_ID;
    uint32_t currRate = 0;
    // A track's bitrate is only known once its first fragment closes. When no
    // candidate has one yet, the first candidate is the best available answer;
    // selecting nothing would stall consumers until the next keyframe.
    size_t firstUnrated = INVALID_TRACK_ID;
    for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
      if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
        if (firstUnrated == INVALID_TRACK_ID && !M.getBps(*it)) { firstUnrated = *it; }
        if (currRate < M.getBps(*it)){
          currVal = *it;
          currRate = M.getBps(*it);
        }
      }
    }
    if (currVal == INVALID_TRACK_ID) { currVal = firstUnrated; }
    if (currVal != INVALID_TRACK_ID){result.insert(currVal);}
    return result;
  }

  //Select lowest bit rate in trackList of this type
  if (trackLow == "lowbps" || trackLow == "worstbps" || trackLow == "minbps"){
    size_t currVal = INVALID_TRACK_ID;
    uint32_t currRate = INVALID_TRACK_ID;
    for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
      if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
        if (currRate > M.getBps(*it)){
          currVal = *it;
          currRate = M.getBps(*it);
        }
      }
    }
    if (currVal != INVALID_TRACK_ID){result.insert(currVal);}
    return result;
  }

  //less-than or greater-than track matching on bit rate or resolution
  if (trackLow[0] == '<' || trackLow[0] == '>'){
    // Image/sprite tracks (JPEG thumbnails etc.) register as type "video" but
    // are not renditions; size/rate comparators must not match them through a
    // type-based selector, or a `video=<WxH` track_inhibit fires the moment a
    // thumbnailer publishes its sprite track and kills every transcode process
    // on the stream. An explicit codec selector (e.g. "JPEG=<640x360") still
    // matches them.
    auto imageViaTypeSelector = [&M, &trackType](size_t tid) {
      const std::string & codec = M.getCodec(tid);
      if (codec != "JPEG" && codec != "PNG") { return false; }
      return codec != trackType;
    };
    unsigned int bpsVal;
    uint64_t targetBps = 0;
    if (trackLow.find("bps") != std::string::npos && sscanf(trackLow.c_str(), "<%ubps", &bpsVal) == 1){targetBps = bpsVal;}
    if (trackLow.find("kbps") != std::string::npos && sscanf(trackLow.c_str(), "<%ukbps", &bpsVal) == 1){targetBps = bpsVal*1024;}
    if (trackLow.find("mbps") != std::string::npos && sscanf(trackLow.c_str(), "<%umbps", &bpsVal) == 1){targetBps = bpsVal*1024*1024;}
    if (trackLow.find("bps") != std::string::npos && sscanf(trackLow.c_str(), ">%ubps", &bpsVal) == 1){targetBps = bpsVal;}
    if (trackLow.find("kbps") != std::string::npos && sscanf(trackLow.c_str(), ">%ukbps", &bpsVal) == 1){targetBps = bpsVal*1024;}
    if (trackLow.find("mbps") != std::string::npos && sscanf(trackLow.c_str(), ">%umbps", &bpsVal) == 1){targetBps = bpsVal*1024*1024;}
    if (targetBps){
      targetBps /= 8;
      // select all tracks of this type that match the requirements
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          if (imageViaTypeSelector(*it)) { continue; }
          if (trackLow[0] == '>' && M.getBps(*it) > targetBps){result.insert(*it);}
          if (trackLow[0] == '<' && M.getBps(*it) < targetBps){result.insert(*it);}
        }
      }
      return result;
    }
    unsigned int resX = 0, resY = 0;
    const bool resolution = sscanf(trackLow.c_str() + 1, "%ux%u", &resX, &resY) == 2;
    // A zero width names a short-side threshold so portrait and landscape
    // sources use the same ladder. Explicit WxH selectors compare pixel area.
    const bool shortSide = resolution && !resX && resY;
    const uint64_t targetArea = resolution ? (uint64_t)resX * resY : 0;
    const uint64_t targetSize = shortSide ? resY : targetArea;
    if (targetSize) {
      // select all tracks of this type that match the requirements
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          if (imageViaTypeSelector(*it)) { continue; }
          const uint64_t trackSize =
            shortSide ? std::min(M.getWidth(*it), M.getHeight(*it)) : (uint64_t)M.getWidth(*it) * M.getHeight(*it);
          if (trackLow[0] == '>' && trackSize > targetSize) { result.insert(*it); }
          if (trackLow[0] == '<' && trackSize < targetSize) { result.insert(*it); }
        }
      }
      return result;
    }
  }


  //Select the single highest bit rate at or under the given bit rate
  if (trackLow.size() > 7 && trackLow.substr(0, 4) == "max<"){
    unsigned int bpsVal;
    uint64_t targetBps = 0;
    if (trackLow.find("bps") != std::string::npos && sscanf(trackLow.c_str(), "max<%ubps", &bpsVal) == 1){targetBps = bpsVal;}
    if (trackLow.find("kbps") != std::string::npos && sscanf(trackLow.c_str(), "max<%ukbps", &bpsVal) == 1){targetBps = bpsVal*1024;}
    if (trackLow.find("mbps") != std::string::npos && sscanf(trackLow.c_str(), "max<%umbps", &bpsVal) == 1){targetBps = bpsVal*1024*1024;}
    if (targetBps){
      targetBps /= 8;
      // select nearest bit rate track of this type
      size_t currVal = INVALID_TRACK_ID;
      uint32_t currDist = 0;
      bool foundUnder = false;
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          if (M.getBps(*it) <= targetBps){
            if (!foundUnder || currDist > (targetBps-M.getBps(*it))){
              currVal = *it;
              currDist = (M.getBps(*it) >= targetBps)?(M.getBps(*it)-targetBps):(targetBps-M.getBps(*it));
            }
            foundUnder = true;
          }else if(!foundUnder){
            if (currVal == INVALID_TRACK_ID || currDist > (M.getBps(*it)-targetBps)){
              currVal = *it;
              currDist = (M.getBps(*it) >= targetBps)?(M.getBps(*it)-targetBps):(targetBps-M.getBps(*it));
            }
          }
        }
      }
      if (currVal != INVALID_TRACK_ID){result.insert(currVal);}
      return result;
    }
  }

  //Select single track with bit rate closest to the given bit rate
  {
    unsigned int bpsVal;
    uint64_t targetBps = 0;
    if (trackLow.find("bps") != std::string::npos && sscanf(trackLow.c_str(), "%ubps", &bpsVal) == 1){targetBps = bpsVal;}
    if (trackLow.find("kbps") != std::string::npos && sscanf(trackLow.c_str(), "%ukbps", &bpsVal) == 1){targetBps = bpsVal*1024;}
    if (trackLow.find("mbps") != std::string::npos && sscanf(trackLow.c_str(), "%umbps", &bpsVal) == 1){targetBps = bpsVal*1024*1024;}
    if (targetBps){
      targetBps /= 8;
      // select nearest bit rate track of this type
      size_t currVal = INVALID_TRACK_ID;
      uint32_t currDist = 0;
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          if (currVal == INVALID_TRACK_ID || (M.getBps(*it) >= targetBps && currDist > (M.getBps(*it)-targetBps)) || (M.getBps(*it) < targetBps && currDist > (targetBps-M.getBps(*it)))){
            currVal = *it;
            currDist = (M.getBps(*it) >= targetBps)?(M.getBps(*it)-targetBps):(targetBps-M.getBps(*it));
          }
        }
      }
      if (currVal != INVALID_TRACK_ID){result.insert(currVal);}
      return result;
    }
  }

  //Match on audio channel count (the only audio-specific match)
  if (!trackType.size() || trackType == "audio"){
    if (trackLow == "surround"){
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          if (M.getChannels(*it) > 2){result.insert(*it);}
        }
      }
      return result;
    }
    unsigned int channelVal;
    uint32_t targetChannel = 0;
    if (trackLow == "mono"){targetChannel = 1;}
    if (trackLow == "stereo"){targetChannel = 2;}
    if (trackLow == "stereo"){targetChannel = 2;}
    if (trackLow.find("ch") != std::string::npos && sscanf(trackLow.c_str(), "%uch", &channelVal) == 1){targetChannel = channelVal;}
    if (targetChannel){
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          if (M.getChannels(*it) == targetChannel){result.insert(*it);}
        }
      }
      return result;
    }
  }

  // Video-specific matches
  if (!trackType.size() || trackType == "video"){
    //All tracks containing bframes
    if (trackLow == "bframes"){
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          if (M.hasBFrames(*it)){result.insert(*it);}
        }
      }
      return result;
    }

    // Monochrome (H264 only, for now) tracks
    if (trackLow == "mono") {
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++) {
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType) {
          if (M.getCodec(*it) == "H264") {
            MP4::AVCC avccbox;
            avccbox.setPayload(M.getInit(*it));
            h264::spsUnit sps(avccbox.getSPS(), avccbox.getSPSLen());
            if (!sps.chromaFormatIdc) { result.insert(*it); }
          }
        }
      }
      return result;
    }

    //Highest resolution
    if (trackLow == "highres" || trackLow == "bestres" || trackLow == "maxres"){
      //Select highest resolution track of this type
      size_t currVal = INVALID_TRACK_ID;
      uint64_t currRes = 0;
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          uint64_t trackRes = M.getWidth(*it)*M.getHeight(*it);
          if (currRes < trackRes){
            currVal = *it;
            currRes = trackRes;
          }
        }
      }
      if (currVal != INVALID_TRACK_ID){result.insert(currVal);}
      return result;
    }
    if (trackLow == "lowres" || trackLow == "worstres" || trackLow == "minres"){
      //Select lowest resolution track of this type
      size_t currVal = INVALID_TRACK_ID;
      uint64_t currRes = INVALID_TRACK_ID;
      for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
        if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
          uint64_t trackRes = M.getWidth(*it)*M.getHeight(*it);
          if (currRes > trackRes){
            currVal = *it;
            currRes = trackRes;
          }
        }
      }
      if (currVal != INVALID_TRACK_ID){result.insert(currVal);}
      return result;
    }
    {
      unsigned int resX, resY;
      if (sscanf(trackLow.c_str(), "~%ux%u", &resX, &resY) == 2){
        //Select nearest resolution track of this type
        size_t currVal = INVALID_TRACK_ID;
        uint64_t currDist = 0;
        uint64_t targetArea = resX*resY;
        for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
          if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
            uint64_t trackArea = M.getWidth(*it)*M.getHeight(*it);
            if (currVal == INVALID_TRACK_ID || (trackArea >= targetArea && currDist > (trackArea-targetArea)) || (trackArea < targetArea && currDist > (targetArea-trackArea))){
              currVal = *it;
              currDist = (trackArea >= targetArea)?(trackArea-targetArea):(targetArea-trackArea);
            }
          }
        }
        if (currVal != INVALID_TRACK_ID){result.insert(currVal);}
        return result;
      }
    }
  }// video track specific

  // attempt to do language/codec matching
  // convert 2-character language codes into 3-character language codes
  if (trackLow.size() == 2){trackLow = Encodings::ISO639::twoToThree(trackLow);}
  for (std::set<size_t>::iterator it = trackList.begin(); it != trackList.end(); it++){
    if (!trackType.size() || M.getType(*it) == trackType || M.getCodec(*it) == trackType){
      std::string codecLow = M.getCodec(*it);
      Util::stringToLower(codecLow);
      if (M.getLang(*it) == trackLow || trackLow == codecLow){result.insert(*it);}
      if (!trackType.size() || trackType == "video"){
        uint32_t w, h;
        if (Util::parseResolutionString(trackLow, w, h) && M.getWidth(*it) == w && M.getHeight(*it) == h) {
          result.insert(*it);
        }
      }
    }
  }
  return result;
}

/// Selects a specific track or set of tracks of the given trackType, using trackVal to decide.
/// trackVal may be a comma-separated list of numbers, codecs or the word "all" or an asterisk.
/// Does not do any checks if the protocol supports these tracks, just selects blindly.
/// It is necessary to follow up with a selectDefaultTracks() call to strip unsupported
/// codecs/combinations.
std::set<size_t> Util::findTracks(const DTSC::Meta &M, const JSON::Value &capa, const std::string &trackType, const std::string &trackVal, const std::string &UA){
  std::set<size_t> validTracks = capa?getSupportedTracks(M, capa, "", UA):M.getValidTracks(true);
  // Starts with a "!"? Assume they meant "all,!" instead
  if (trackVal.size() && trackVal[0] == '!') { return pickTracks(M, validTracks, trackType, "all," + trackVal); }
  return pickTracks(M, validTracks, trackType, trackVal);
}

std::set<size_t> Util::wouldSelect(const DTSC::Meta &M, const std::string &trackSelector,
                                   const JSON::Value &capa, const std::string &UA){
  std::map<std::string, std::string> parsedVariables;
  HTTP::parseVars(trackSelector, parsedVariables);

  return wouldSelect(M, parsedVariables, capa, UA);
}

/// True when the track inhibitor selects at least one of the original (ingest) tracks a process
/// reads (sources). Tracks produced by processes (renditions, previews, meta tracks, outputs of an
/// earlier run) never inhibit, and neither do originals the process does not read: a rendition is
/// only too small or redundant because of what its own source is, not because the stream carries
/// a smaller original next to it. All track types default to none, so the inhibitor only selects
/// what it explicitly names.
bool Util::inhibitorMatchesSource(const DTSC::Meta & M, const std::string & inhibit, const std::set<size_t> & sources) {
  std::set<size_t> tracks = wouldSelect(M, "audio=none&video=none&subtitle=none&meta=none&" + inhibit);
  for (std::set<size_t>::const_iterator it = tracks.begin(); it != tracks.end(); ++it) {
    if (sources.count(*it) && M.getSourceTrack(*it) == INVALID_TRACK_ID) { return true; }
  }
  return false;
}

bool Util::inhibitorMatchesSource(const DTSC::Meta & M, const std::string & inhibit, size_t source) {
  std::set<size_t> sources;
  if (source != INVALID_TRACK_ID) { sources.insert(source); }
  return inhibitorMatchesSource(M, inhibit, sources);
}

/// The selector of the track a ladder transcodes from: the highest-bitrate original
/// continuous-video track, the lowest index on a tie or while no original reports a bitrate.
/// Renditions an earlier run made and cover-art or thumbnail images never qualify.
const char *Util::TRANSCODE_SOURCE_SELECTOR = "source,!jpeg,!png,|maxbps";

/// A transcoder's video source selection: a maxbps selection means the transcode source
/// (TRANSCODE_SOURCE_SELECTOR); any other selector is kept as configured.
std::string Util::transcodeSourceSelector(const std::string & videoSelector) {
  std::string low = videoSelector;
  Util::stringToLower(low);
  if (low == "maxbps" || low == "highbps" || low == "bestbps") { return TRANSCODE_SOURCE_SELECTOR; }
  return videoSelector;
}

/// Whether a video codec carries still images (cover art, thumbnails, sprites) rather than a
/// continuous video rendition.
bool Util::isImageCodec(const std::string & codec) {
  return codec == "JPEG" || codec == "PNG";
}

/// Whether an original continuous-video track that carries data does not report its geometry or
/// bitrate yet: until it does, no track_retain can be decided. The first such track is stored in
/// pendingTrack when given.
bool Util::retentionPending(const DTSC::Meta & M, size_t *pendingTrack) {
  const std::set<size_t> tracks = M.getValidTracks(true);
  for (const size_t track : tracks) {
    if (M.getType(track) != "video" || isImageCodec(M.getCodec(track)) || M.getSourceTrack(track) != INVALID_TRACK_ID) {
      continue;
    }
    if (M.getWidth(track) && M.getHeight(track) && M.getBps(track)) { continue; }
    if (pendingTrack) { *pendingTrack = track; }
    return true;
  }
  return false;
}

/// The original track that satisfies a rendition's track_retain selector, or INVALID_TRACK_ID.
/// Of the upright, unreflected original continuous-video tracks the selector selects (rotation 0,
/// mirror false), the one whose bitrate is
/// closest to the rendition's target bitrate (bits per second) wins, the lowest index on a tie.
/// FrameWorks (pkg/mist PlanRetention) predicts renditions with the same rule.
size_t Util::retainedTrack(const DTSC::Meta & M, const std::string & retain, uint64_t bitrate) {
  if (retain.empty()) { return INVALID_TRACK_ID; }
  const std::set<size_t> tracks = wouldSelect(M, "audio=none&video=none&subtitle=none&meta=none&" + retain);
  size_t best = INVALID_TRACK_ID;
  uint64_t bestDistance = 0;
  for (const size_t track : tracks) {
    if (M.getType(track) != "video" || isImageCodec(M.getCodec(track)) || M.getSourceTrack(track) != INVALID_TRACK_ID) {
      continue;
    }
    // A rendition passed through as is cannot carry a display rotation or reflection (HLS-TS has
    // no place for one), so only an upright, unreflected original retains a rung.
    if (M.getRotation(track) || M.getMirror(track)) { continue; }
    const uint64_t rate = (uint64_t)M.getBps(track) * 8;
    const uint64_t distance = rate > bitrate ? rate - bitrate : bitrate - rate;
    if (best == INVALID_TRACK_ID || distance < bestDistance) {
      best = track;
      bestDistance = distance;
    }
  }
  return best;
}

std::set<size_t> Util::getSupportedTracks(const DTSC::Meta &M, const JSON::Value &capa,
                                          const std::string &type, const std::string &UA){
  std::set<size_t> validTracks = M.getValidTracks(true);
  uint64_t maxLastMs = 0;
  std::set<size_t> toRemove;
  for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
    // Remove unrequested tracks
    if (type != "" && type != M.getType(*it)){
      toRemove.insert(*it);
      continue;
    }
    // Remove tracks for which we don't have codec support
    if (capa.isMember("codecs")){
      std::string codec = M.getCodec(*it);
      std::string type = M.getType(*it);
      bool found = false;
      jsonForEachConst(capa["codecs"], itb){
        jsonForEachConst(*itb, itc){
          jsonForEachConst(*itc, itd){
            const std::string &strRef = (*itd).asStringRef();
            bool byType = false;
            uint8_t shift = 0;
            if (strRef[shift] == '@'){
              byType = true;
              ++shift;
            }
            if (strRef[shift] == '+'){
              ++shift;
            }// Multiselect is ignored here, we only need to determine the types...
            if ((!byType && codec == strRef.substr(shift)) ||
                (byType && type == strRef.substr(shift)) || strRef.substr(shift) == "*"){
              // user-agent-check
              bool problems = false;
              if (capa.isMember("exceptions") && capa["exceptions"].isObject() && capa["exceptions"].size()){
                jsonForEachConst(capa["exceptions"], ex){
                  if (ex.key() == "codec:" + strRef.substr(shift)){
                    problems = !Util::checkException(*ex, UA);
                    break;
                  }
                }
              }
              if (problems){break;}
              found = true;
              break;
            }
          }
          if (found){break;}
        }
        if (found){break;}
      }
      if (!found){
        HIGH_MSG("Track %zu with codec %s not supported!", *it, codec.c_str());
        toRemove.insert(*it);
        continue;
      }
    }
    // Remove encrypted tracks if not supported
    if (M.getEncryption(*it) != ""){
      std::string encryptionType = M.getEncryption(*it);
      encryptionType = encryptionType.substr(0, encryptionType.find('/'));
      bool found = false;
      jsonForEachConst(capa["encryption"], itb){
        if (itb->asStringRef() == encryptionType){
          found = true;
          break;
        }
      }
      if (!found){
        INFO_MSG("Track %zu with encryption type %s not supported!", *it, encryptionType.c_str());
        toRemove.insert(*it);
      }
    }
    //not removing this track? Keep track of highest lastMs
    if (capa.isMember("maxdelay")){
      uint64_t lMs = M.getLastms(*it);
      if (lMs > maxLastMs){maxLastMs = lMs;}
    }
  }
  for (std::set<size_t>::iterator it = toRemove.begin(); it != toRemove.end(); it++){
    validTracks.erase(*it);
  }
  //if there is a max delay configured, remove tracks that are further behind than this
  if (capa.isMember("maxdelay")){
    uint64_t maxDelay = capa["maxdelay"].asInt();
    if (maxDelay > maxLastMs){maxDelay = maxLastMs;}
    toRemove.clear();
    for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
      if (M.getLastms(*it) < maxLastMs - maxDelay){toRemove.insert(*it);}
    }
    for (std::set<size_t>::iterator it = toRemove.begin(); it != toRemove.end(); it++){
      validTracks.erase(*it);
    }
  }
  return validTracks;
}

std::set<size_t> Util::wouldSelect(const DTSC::Meta &M, const std::map<std::string, std::string> &targetParams,
                                   const JSON::Value &capa, const std::string &UA, uint64_t seekTarget){
  std::set<size_t> result;

  const auto videoMode = targetParams.find("video");
  if (videoMode != targetParams.end() &&
      (videoMode->second == "restream_auto" || videoMode->second == "restream_source" || videoMode->second == "restream_processed")) {
    const auto cap = [&](const char *key) -> uint64_t {
      const auto found = targetParams.find(key);
      return found == targetParams.end() ? 0 : strtoull(found->second.c_str(), NULL, 10);
    };
    const auto codecAllowed = [&](const char *key, const std::string & codec) -> bool {
      const auto found = targetParams.find(key);
      if (found == targetParams.end() || found->second.empty()) { return true; }
      const std::string & list = found->second;
      size_t start = 0;
      while (start < list.size()) {
        size_t end = list.find(',', start);
        if (list.substr(start, end == std::string::npos ? end : end - start) == codec) { return true; }
        if (end == std::string::npos) { break; }
        start = end + 1;
      }
      return false;
    };
    std::vector<size_t> sourceVideo, processedVideo, audio;
    const std::set<size_t> supported = Util::getSupportedTracks(M, capa, "", UA);
    bool hasAnyVideo = false, hasAnyAudio = false;
    for (const size_t track : M.getValidTracks(true)) {
      if (M.getType(track) == "video" && M.getCodec(track) != "JPEG" && M.getCodec(track) != "PNG") {
        hasAnyVideo = true;
      }
      if (M.getType(track) == "audio") { hasAnyAudio = true; }
    }
    for (const size_t track : supported) {
      const std::string type = M.getType(track);
      if (type == "video") {
        const std::string codec = M.getCodec(track);
        if (codec == "JPEG" || codec == "PNG" || !codecAllowed("video_codecs", codec)) { continue; }
        const bool original = M.getSourceTrack(track) == INVALID_TRACK_ID;
        const uint64_t width = M.getWidth(track), height = M.getHeight(track);
        const uint64_t fpks = M.getEfpks(track) ? M.getEfpks(track) : M.getFpks(track);
        const uint64_t bps = M.getBps(track);
        if ((cap("max_video_width") && width > cap("max_video_width")) ||
            (cap("max_video_height") && height > cap("max_video_height")) ||
            (cap("max_video_fps") && fpks > cap("max_video_fps") * 1000) ||
            (cap("max_video_bps") && bps > cap("max_video_bps") / 8)) {
          continue;
        }
        if (!original &&
            ((cap("max_video_width") && !width) || (cap("max_video_height") && !height) ||
             (cap("max_video_fps") && !fpks) || (cap("max_video_bps") && !bps))) {
          continue;
        }
        (original ? sourceVideo : processedVideo).push_back(track);
      } else if (type == "audio") {
        if (!codecAllowed("audio_codecs", M.getCodec(track))) { continue; }
        const uint64_t bps = M.getBps(track);
        if ((cap("max_audio_channels") && M.getChannels(track) > cap("max_audio_channels")) ||
            (cap("max_audio_rate") && M.getRate(track) > cap("max_audio_rate")) ||
            (cap("max_audio_bps") && bps > cap("max_audio_bps") / 8)) {
          continue;
        }
        audio.push_back(track);
      }
    }
    const auto videoBetter = [&](size_t a, size_t b) -> bool {
      const uint64_t areaA = M.getWidth(a) * M.getHeight(a);
      const uint64_t areaB = M.getWidth(b) * M.getHeight(b);
      if (areaA != areaB) { return areaA > areaB; }
      const uint64_t fpsA = M.getEfpks(a) ? M.getEfpks(a) : M.getFpks(a);
      const uint64_t fpsB = M.getEfpks(b) ? M.getEfpks(b) : M.getFpks(b);
      if (fpsA != fpsB) { return fpsA > fpsB; }
      if (M.getBps(a) != M.getBps(b)) { return M.getBps(a) > M.getBps(b); }
      return a < b;
    };
    std::sort(sourceVideo.begin(), sourceVideo.end(), videoBetter);
    std::sort(processedVideo.begin(), processedVideo.end(), videoBetter);
    std::sort(audio.begin(), audio.end(), [&](size_t a, size_t b) {
      if (M.getQuality(a) != M.getQuality(b)) { return M.getQuality(a) > M.getQuality(b); }
      return a < b;
    });
    std::vector<size_t> video;
    if (videoMode->second != "restream_processed") {
      video.insert(video.end(), sourceVideo.begin(), sourceVideo.end());
    }
    if (videoMode->second != "restream_source") {
      video.insert(video.end(), processedVideo.begin(), processedVideo.end());
    }
    const auto preferred = targetParams.find("restream_prefer_index");
    if (preferred != targetParams.end()) {
      const size_t preferredIndex = strtoull(preferred->second.c_str(), NULL, 10);
      const auto found = std::find(video.begin(), video.end(), preferredIndex);
      if (found != video.end()) {
        video.erase(found);
        video.insert(video.begin(), preferredIndex);
      }
    }
    for (const size_t v : video) {
      for (const size_t a : audio) {
        std::map<std::string, std::string> exact;
        exact["video"] = std::to_string(v);
        exact["audio"] = std::to_string(a);
        exact["subtitle"] = "none";
        exact["meta"] = "none";
        const std::set<size_t> compatible = Util::wouldSelect(M, exact, capa, UA, seekTarget);
        if (compatible.count(v) && compatible.count(a)) { return {v, a}; }
      }
      if (audio.empty() && !hasAnyAudio) {
        std::map<std::string, std::string> exact;
        exact["video"] = std::to_string(v);
        exact["audio"] = "none";
        exact["subtitle"] = "none";
        exact["meta"] = "none";
        const std::set<size_t> compatible = Util::wouldSelect(M, exact, capa, UA, seekTarget);
        if (compatible.count(v)) { return {v}; }
      }
    }
    if (video.empty() && !hasAnyVideo && videoMode->second == "restream_auto") {
      for (const size_t a : audio) {
        std::map<std::string, std::string> exact;
        exact["video"] = "none";
        exact["audio"] = std::to_string(a);
        exact["subtitle"] = "none";
        exact["meta"] = "none";
        const std::set<size_t> compatible = Util::wouldSelect(M, exact, capa, UA, seekTarget);
        if (compatible.count(a)) { return {a}; }
      }
    }
    return result;
  }

  /*LTS-START*/
  bool noSelAudio = false, noSelVideo = false, noSelSub = false, noSelMeta = false;
  // Then, select the tracks we've been asked to select.
  if (targetParams.count("audio") && targetParams.at("audio").size()){
    if (targetParams.at("audio") != "-1" && targetParams.at("audio") != "none"){
      std::set<size_t> tracks = Util::findTracks(M, capa, "audio", targetParams.at("audio"), UA);
      result.insert(tracks.begin(), tracks.end());
    }
    noSelAudio = true;
  }
  if (targetParams.count("video") && targetParams.at("video").size()){
    if (targetParams.at("video") != "-1" && targetParams.at("video") != "none"){
      std::set<size_t> tracks = Util::findTracks(M, capa, "video", targetParams.at("video"), UA);
      result.insert(tracks.begin(), tracks.end());
    }
    noSelVideo = true;
  }
  if (targetParams.count("subtitle") && targetParams.at("subtitle").size()){
    std::set<size_t> tracks = Util::findTracks(M, capa, "subtitle", targetParams.at("subtitle"), UA);
    result.insert(tracks.begin(), tracks.end());
    noSelSub = true;
  }
  if (targetParams.count("meta") && targetParams.at("meta").size()){
    std::set<size_t> tracks = Util::findTracks(M, capa, "meta", targetParams.at("meta"), UA);
    result.insert(tracks.begin(), tracks.end());
    noSelMeta = true;
  }
  /*LTS-END*/

  std::set<size_t> validTracks = M.getValidTracks(true);
  if (capa){validTracks = getSupportedTracks(M, capa);}

  // check which tracks don't actually exist
  std::set<size_t> toRemove;
  for (std::set<size_t>::iterator it = result.begin(); it != result.end(); it++){
    if (!validTracks.count(*it)){
      toRemove.insert(*it);
      continue;
    }
  }
  // remove those from selectedtracks
  for (std::set<size_t>::iterator it = toRemove.begin(); it != toRemove.end(); it++){
    result.erase(*it);
  }

  // loop through all codec combinations, count max simultaneous active
  unsigned int bestSoFar = 0;
  unsigned int bestSoFarCount = 0;
  unsigned int bestSoFarCountExtra = 0;
  unsigned int index = 0;
  bool allowBFrames = true;
  if (capa.isMember("methods")){
    jsonForEachConst(capa["methods"], mthd){
      if (mthd->isMember("nobframes") && (*mthd)["nobframes"]){
        allowBFrames = false;
        break;
      }
    }
  }

  /*LTS-START*/
  if (!capa.isMember("codecs")){
    for (std::set<size_t>::iterator trit = validTracks.begin(); trit != validTracks.end(); trit++){
        bool problems = false;
        if (capa.isMember("exceptions") && capa["exceptions"].isObject() &&
            capa["exceptions"].size()){
          jsonForEachConst(capa["exceptions"], ex){
            if (ex.key() == "codec:" + M.getCodec(*trit)){
              problems = !Util::checkException(*ex, UA);
              break;
            }
          }
        }
        if (!allowBFrames && M.hasBFrames(*trit)){problems = true;}
        if (problems){continue;}
        if (noSelAudio && M.getType(*trit) == "audio"){continue;}
        if (noSelVideo && M.getType(*trit) == "video"){continue;}
        if (noSelMeta && M.getType(*trit) == "meta"){continue;}
        if (noSelSub && (M.getType(*trit) == "subtitle" || M.getCodec(*trit) == "subtitle")){continue;}
        result.insert(*trit);
    }
    return result;
  }
  /*LTS-END*/

  jsonForEachConst(capa["codecs"], it){
    unsigned int selCounter = 0;
    unsigned int extraCounter = 0;
    if ((*it).size() > 0){
      jsonForEachConst((*it), itb){
        if ((*itb).size() > 0){
          jsonForEachConst(*itb, itc){
            const std::string &strRef = (*itc).asStringRef();
            bool byType = false;
            bool multiSel = false;
            uint8_t shift = 0;
            if (strRef[shift] == '@'){
              byType = true;
              ++shift;
            }
            if (strRef[shift] == '+'){
              multiSel = true;
              ++shift;
            }
            for (std::set<size_t>::iterator itd = result.begin(); itd != result.end(); itd++){
              if ((!byType && M.getCodec(*itd) == strRef.substr(shift)) ||
                  (byType && M.getType(*itd) == strRef.substr(shift)) || strRef.substr(shift) == "*"){
                // user-agent-check
                bool problems = false;
                if (capa.isMember("exceptions") && capa["exceptions"].isObject() &&
                    capa["exceptions"].size()){
                  jsonForEachConst(capa["exceptions"], ex){
                    if (ex.key() == "codec:" + strRef.substr(shift)){
                      problems = !Util::checkException(*ex, UA);
                      break;
                    }
                  }
                }
                if (problems){break;}
                selCounter++;
                extraCounter++;
                if (!multiSel){break;}
              }
            }
            for (std::set<size_t>::iterator itd = validTracks.begin(); itd != validTracks.end(); itd++){
              if ((!byType && M.getCodec(*itd) == strRef.substr(shift)) ||
                  (byType && M.getType(*itd) == strRef.substr(shift)) || strRef.substr(shift) == "*"){
                // user-agent-check
                bool problems = false;
                if (capa.isMember("exceptions") && capa["exceptions"].isObject() &&
                    capa["exceptions"].size()){
                  jsonForEachConst(capa["exceptions"], ex){
                    if (ex.key() == "codec:" + strRef.substr(shift)){
                      problems = !Util::checkException(*ex, UA);
                      break;
                    }
                  }
                }
                if (problems){break;}
                extraCounter++;
                if (!multiSel){break;}
              }
            }
          }
        }
      }
      if (selCounter == result.size()){
        if (selCounter > bestSoFarCount || (selCounter == bestSoFarCount && extraCounter > bestSoFarCountExtra)){
          bestSoFarCount = selCounter;
          bestSoFarCountExtra = extraCounter;
          bestSoFar = index;
          HIGH_MSG("Matched %u: %s", selCounter, (*it).toString().c_str());
        }
      }else{
        VERYHIGH_MSG("Not a match for currently selected tracks: %s", it->toString().c_str());
      }
    }
    index++;
  }

  HIGH_MSG("Trying to fill: %s", capa["codecs"][bestSoFar].toString().c_str());

  std::list<size_t> srtTrks;
  Util::sortTracks(validTracks, M, Util::defaultTrackSortOrder, srtTrks);

  // try to fill as many codecs simultaneously as possible
  if (capa["codecs"][bestSoFar].size() > 0){
    jsonForEachConst(capa["codecs"][bestSoFar], itb){
      if (itb->size() && validTracks.size()){
        bool found = false;
        bool multiFind = false;
        jsonForEachConst((*itb), itc){
          const std::string &strRef = (*itc).asStringRef();
          bool byType = false;
          uint8_t shift = 0;
          if (strRef[shift] == '@'){
            byType = true;
            ++shift;
          }
          if (strRef[shift] == '+'){
            multiFind = true;
            ++shift;
          }
          for (std::set<size_t>::iterator itd = result.begin(); itd != result.end(); itd++){
            if ((!byType && M.getCodec(*itd) == strRef.substr(shift)) ||
                (byType && M.getType(*itd) == strRef.substr(shift)) || strRef.substr(shift) == "*"){
              // user-agent-check
              bool problems = false;
              if (capa.isMember("exceptions") && capa["exceptions"].isObject() && capa["exceptions"].size()){
                jsonForEachConst(capa["exceptions"], ex){
                  if (ex.key() == "codec:" + strRef.substr(shift)){
                    problems = !Util::checkException(*ex, UA);
                    break;
                  }
                }
              }
              if (problems){break;}
              found = true;
              VERYHIGH_MSG("Selected manually: %s", M.getTrackIdentifier(*itd, true).c_str());
              break;
            }
          }
        }
        if (!found || multiFind){
          for (std::list<size_t>::iterator trit = srtTrks.begin(); trit != srtTrks.end(); trit++) {
            jsonForEachConst (*itb, itc) {
              const std::string & strRef = (*itc).asStringRef();
              bool byType = false;
              bool multiSel = false;
              uint8_t shift = 0;
              if (strRef[shift] == '@') {
                byType = true;
                ++shift;
              }
              if (strRef[shift] == '+') {
                multiSel = true;
                ++shift;
              }
              if (found && !multiSel) { continue; }

              if ((!byType && M.getCodec(*trit) == strRef.substr(shift)) ||
                  (byType && M.getType(*trit) == strRef.substr(shift)) || strRef.substr(shift) == "*") {
                // user-agent-check
                bool problems = false;
                if (capa.isMember("exceptions") && capa["exceptions"].isObject() && capa["exceptions"].size()) {
                  jsonForEachConst (capa["exceptions"], ex) {
                    if (ex.key() == "codec:" + strRef.substr(shift)) {
                      problems = !Util::checkException(*ex, UA);
                      break;
                    }
                  }
                }
                if (!allowBFrames && M.hasBFrames(*trit)) { problems = true; }
                if (problems) { break; }
                if (noSelAudio && M.getType(*trit) == "audio") { continue; }
                if (noSelVideo && M.getType(*trit) == "video") { continue; }
                if (noSelMeta && M.getType(*trit) == "meta") { continue; }
                if (noSelSub && (M.getType(*trit) == "subtitle" || M.getCodec(*trit) == "subtitle")) { continue; }
                result.insert(*trit);
                found = true;
                if (!multiSel) { break; }
              }
            }
          }
        }
      }
    }
  }

  if (Util::printDebugLevel >= DLVL_MEDIUM){
    // print the selected tracks
    std::stringstream selected;
    for (std::set<size_t>::iterator it = result.begin(); it != result.end(); it++){
      if (it != result.begin()){selected << ", ";}
      selected << *it;
    }
    MEDIUM_MSG("Would select %zu out of %zu valid tracks: %s", result.size(), validTracks.size(), selected.str().c_str());
  }

  if (!result.size() && validTracks.size() && capa["codecs"][bestSoFar].size()){
    WARN_MSG("Would select no tracks (%zu total) for stream!", validTracks.size());
  }
  return result;
}

/// Sorts the given set of track IDs by the given sort order, according to the given metadata, and returns it by reference as the given list.
/// Will clear the list automatically if not empty.
void Util::sortTracks(std::set<size_t> & validTracks, const DTSC::Meta & M, Util::trackSortOrder sorting, std::list<size_t> & srtTrks){
  srtTrks.clear();
  if (sorting == TRKSORT_DEFAULT) { sorting = TRKSORT_OPTIMAL; }
  if (!validTracks.size()){return;}
  for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); ++it){
    //The first element is always at the beginning of the list. Yeah. That makes sense.
    if (!srtTrks.size()){
      srtTrks.push_front(*it);
      continue;
    }
    if (sorting == TRKSORT_ID_LTH){
      //ID low to high needs no comparison, already sorted
      srtTrks.push_back(*it);
      continue;
    }else if (sorting == TRKSORT_ID_HTL){
      //ID high to low needs no comparison either, already sorted in reverse
      srtTrks.push_front(*it);
      continue;
    }
    bool inserted = false;
    for (std::list<size_t>::iterator lt = srtTrks.begin(); lt != srtTrks.end(); ++lt){
      if (sorting == TRKSORT_OPTIMAL) {
        if (M.getQuality(*it) > M.getQuality(*lt)) {
          srtTrks.insert(lt, *it);
          inserted = true;
          break;
        }
      } else if (sorting == TRKSORT_BPS_LTH) {
        if (M.getBps(*it) <= M.getBps(*lt)){
          srtTrks.insert(lt, *it);
          inserted = true;
          break;
        }
      } else if (sorting == TRKSORT_BPS_HTL) {
        if (M.getBps(*it) >= M.getBps(*lt)){
          srtTrks.insert(lt, *it);
          inserted = true;
          break;
        }
      } else if (sorting == TRKSORT_RES_LTH) {
        if (M.getWidth(*it) * M.getHeight(*it) < M.getWidth(*lt) * M.getHeight(*lt) || M.getRate(*it) < M.getRate(*lt)){
          srtTrks.insert(lt, *it);
          inserted = true;
          break;
        }
      } else if (sorting == TRKSORT_RES_HTL) {
        if (M.getWidth(*it) * M.getHeight(*it) > M.getWidth(*lt) * M.getHeight(*lt) || M.getRate(*it) > M.getRate(*lt)){
          srtTrks.insert(lt, *it);
          inserted = true;
          break;
        }
      }
    }
    //Insert at end of list if not inserted yet
    if (!inserted){srtTrks.push_back(*it);}
  }
}
