/// \file dtsc.cpp
/// Holds all code for DDVTECH Stream Container parsing/generation.

#include "dtsc.h"

#include "adts.h"
#include "bitfields.h"
#include "config.h"
#include "defines.h"
#include "encode.h"
#include "flac.h"
#include "h264.h"
#include "h265.h"
#include "langcodes.h"
#include "mp4_generic.h"
#include "shared_memory.h"
#include "stream.h"
#include "timing.h"
#include "urireader.h"
#include "url.h"
#include "util.h"

#include <arpa/inet.h> //for htonl/ntohl
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace DTSC{
  static const size_t RAW_FRAME_TABLE_OVERHEAD = 36 + 16;
  static const size_t RAW_FRAME_READABLE_COUNT = RAW_FRAME_COUNT * 3 / 4;
  static const size_t RAW_FRAME_TIME_SIZE = 8;

  /// Calculates the size of the page of a track with this layout. With a frame size, that is a raw
  /// track, which holds RAW_FRAME_COUNT frames instead of the other tables.
  /// Returns zero if a part of the layout does not fit the 32 bits RelAccX stores sizes in, or if
  /// the page as a whole cannot be addressed.
  static size_t trackPageSize(uint64_t fragCount, uint64_t keyCount, uint64_t partCount, uint64_t pageCount, uint64_t frameSize) {
    uint64_t size = TRACK_TRACK_OFFSET + TRACK_TRACK_RECORDSIZE;
    if (frameSize) {
      // Only a single frame record must fit: all of them together do not for an 8K frame, and
      // nothing reads the size of the table they are in.
      if (frameSize > UINT32_MAX - RAW_FRAME_TIME_SIZE) { return 0; }
      size += RAW_FRAME_TABLE_OVERHEAD + (RAW_FRAME_TIME_SIZE + frameSize) * RAW_FRAME_COUNT;
    } else {
      const uint64_t tables[][3] = {{fragCount, TRACK_FRAGMENT_RECORDSIZE, TRACK_FRAGMENT_OFFSET},
                                    {keyCount, TRACK_KEY_RECORDSIZE, TRACK_KEY_OFFSET},
                                    {partCount, TRACK_PART_RECORDSIZE, TRACK_PART_OFFSET},
                                    {pageCount, TRACK_PAGE_RECORDSIZE, TRACK_PAGE_OFFSET}};
      for (const auto & table : tables) {
        if (table[0] > (UINT32_MAX - table[2]) / table[1]) { return 0; }
        size += table[2] + table[0] * table[1];
      }
      // The tables are fields of one record, whose size is 32 bits as well.
      if (size > UINT32_MAX) { return 0; }
    }
    return size <= SIZE_MAX ? size : 0;
  }

  /// The most tracks a track list can hold: its size must fit the 32 bits RelAccX stores it in.
  static const size_t MAX_TRACK_LIST = (UINT32_MAX - META_META_OFFSET - META_META_RECORDSIZE - META_TRACK_OFFSET) / META_TRACK_RECORDSIZE;

  static size_t firstReadableFrame(const Util::RelAccX & frames) {
    const size_t end = frames.getEndPos();
    const size_t safetyBoundary = end > RAW_FRAME_READABLE_COUNT ? end - RAW_FRAME_READABLE_COUNT : 0;
    return std::max<size_t>(frames.getDeleted(), safetyBoundary);
  }

  char Magic_Header[] = "DTSC";
  char Magic_Packet[] = "DTPD";
  char Magic_Packet2[] = "DTP2";
  char Magic_Command[] = "DTCM";

  /// If non-zero, this variable will override any live jitter value calculations with the set value
  uint64_t veryUglyJitterOverride = 0;

  /// The mask that the current process will use to check if a track is valid
  uint8_t trackValidMask = TRACK_VALID_ALL;
  /// The mask that will be set by the current process for new tracks
  uint8_t trackValidDefault = TRACK_VALID_ALL;

  std::string outputKeyScope;
  JSON::Value declaredOutputs;

  static uint64_t fnv1a64(const std::string & data) {
    uint64_t hash = 1469598103934665603ull;
    for (const unsigned char c : data) {
      hash ^= c;
      hash *= 1099511628211ull;
    }
    return hash;
  }

  static std::string hex64(uint64_t value) {
    char hex[17];
    snprintf(hex, sizeof(hex), "%016" PRIx64, value);
    return hex;
  }

  std::string processIdentity(const std::string & processConfig) {
    // Options that change between runs of the same process without changing what it produces: a
    // Livepeer job's per-session capability and the gateways (and their cells) it is sent to.
    static const char *const runOptions[] = {"job_token", "hardcoded_broadcasters", "frameworks_gateway_cluster_ids"};
    JSON::Value config = JSON::fromString(processConfig);
    bool stripped = false;
    for (const char *option : runOptions) {
      if (config.isObject() && config.isMember(option)) {
        config.removeMember(option);
        stripped = true;
      }
    }
    return hex64(fnv1a64(stripped ? config.toString() : processConfig));
  }

  std::string outputKey(const std::string & identity, const std::string & outputName) {
    if (identity.empty() || outputName.empty()) { return ""; }
    return identity + "/" + (outputName.size() <= 100 ? outputName : "h" + hex64(fnv1a64(outputName)));
  }

  std::string outputKeyIdentity(const std::string & key) {
    const size_t slash = key.find('/');
    return slash == std::string::npos ? "" : key.substr(0, slash);
  }

  /// Default constructor for packets - sets a null pointer and invalid packet.
  Packet::Packet(){
    data = NULL;
    bufferLen = 0;
    dataLen = 0;
    master = false;
    version = DTSC_INVALID;
    prevNalSize = 0;
  }

  /// Copy constructor for packets, copies an existing packet with same noCopy flag as original.
  Packet::Packet(const Packet &rhs, size_t idx){
    master = false;
    bufferLen = 0;
    data = NULL;
    if (rhs.data && rhs.dataLen){
      reInit(rhs.data, rhs.dataLen);
      if (idx != INVALID_TRACK_ID){Bit::htobl(data + 8, idx);}
    }else{
      null();
    }
  }

  /// Data constructor for packets, either references or copies a packet from raw data.
  Packet::Packet(const char *data_, unsigned int len, bool noCopy){
    master = false;
    bufferLen = 0;
    data = NULL;
    reInit(data_, len, noCopy);
  }

  /// This destructor clears frees the data pointer if the packet was not a reference.
  Packet::~Packet(){
    if (master && data){free(data);}
  }

  /// Copier for packets, copies an existing packet with same noCopy flag as original.
  /// If going from copy to noCopy, this will free the data pointer first.
  void Packet::operator=(const Packet &rhs){
    if (master && !rhs.master){null();}
    if (rhs && rhs.data && rhs.dataLen){
      reInit(rhs.data, rhs.dataLen, !rhs.master);
    }else{
      null();
    }
  }

  /// Returns true if the packet is deemed valid, false otherwise.
  /// Valid packets have a length of at least 8, known header type, and length equal to the length
  /// set in the header.
  Packet::operator bool() const{
    if (!data){
      DONTEVEN_MSG("No data");
      return false;
    }
    if (dataLen < 8){
      VERYHIGH_MSG("Datalen < 8");
      return false;
    }
    if (version == DTSC_INVALID){
      VERYHIGH_MSG("No valid version");
      return false;
    }
    if ((uint64_t)Bit::btohl(data + 4) + 8 > dataLen) {
      VERYHIGH_MSG("Length mismatch");
      return false;
    }
    return true;
  }

  /// Returns the recognized packet type.
  /// This type is set by reInit and all constructors, and then just referenced from there on.
  packType Packet::getVersion() const{return version;}

  /// Resets this packet back to the same state as if it had just been freshly constructed.
  /// If needed, this frees the data pointer.
  void Packet::null(){
    if (master && data){free(data);}
    master = false;
    data = NULL;
    bufferLen = 0;
    dataLen = 0;
    version = DTSC_INVALID;
  }

  /// Internally used resize function for when operating in copy mode and the internal buffer is too
  /// small. It will only resize up, never down.
  ///\param len The length th scale the buffer up to if necessary
  void Packet::resize(size_t len){
    if (master && len > bufferLen){
      char *tmp = (char *)realloc(data, len);
      if (tmp){
        data = tmp;
        bufferLen = len;
      }else{
        FAIL_MSG("Out of memory on parsing a packet");
      }
    }
  }

  void Packet::reInit(Socket::Connection &src){
    int sleepCount = 0;
    null();
    Util::ResizeablePointer ptr;
    while (src.connected()){
      if (!ptr.rsize() && src.Received().available(8)){
        // The bytes are not removed when they are refused, so the connection ends with them: the next
        // read would find them again.
        if (src.Received().copy(2) != "DT"){
          Util::logExitReason(ER_FORMAT_SPECIFIC, "Invalid DTSC packet header from %s (%s)", src.getHost().c_str(),
                              Encodings::Hex::encode(src.Received().copy(4)).c_str());
          src.close();
          return;
        }
        const size_t packetSize = (size_t)Bit::btohl(src.Received().copy(8).data() + 4) + 8;
        if (packetSize > maxPacketSize) {
          Util::logExitReason(ER_FORMAT_SPECIFIC, "DTSC packet of %zu bytes from %s is larger than %zu bytes",
                              packetSize, src.getHost().c_str(), maxPacketSize);
          src.close();
          return;
        }
        ptr.allocate(packetSize);
      }
      unsigned int readable = src.Received().bytes(ptr.rsize() - ptr.size());
      if (ptr.rsize() && readable){
        src.Received().remove(ptr, readable);
        if (ptr.size() == ptr.rsize()){
          reInit(ptr, ptr.size());
          return;
        }
      }
      if (!src.spool()){
        if (Util::Config::stopRequested()) { return; }
        if (sleepCount++ > 750){
          WARN_MSG("Waiting for packet on connection timed out");
          return;
        }
        Util::sleep(20);
      }
    }
  }

  ///\brief Initializes a packet with new data
  ///\param data_ The new data for the packet
  ///\param len The length of the data pointed to by data_
  ///\param noCopy Determines whether to make a copy or not
  void Packet::reInit(const char *data_, unsigned int len, bool noCopy){
    if (!data_){
      WARN_MSG("ReInit received a null pointer with len %d, nulling", len);
      null();
      return;
    }
    if (len && len < 4) {
      FAIL_MSG("ReInit received a packet with size < 4");
      null();
      return;
    }
    if (!data_[0] || !data_[1] || !data_[2] || !data_[3]){
      null();
      return;
    }
    if (data_[0] != 'D' || data_[1] != 'T'){
      unsigned int twlen = len;
      if (twlen > 20){twlen = 20;}
      HIGH_MSG("ReInit received a pointer that didn't start with 'DT' but with %s (%u) - data "
               "corruption?",
               JSON::Value(std::string(data_, twlen)).toString().c_str(), len);
      null();
      return;
    }
    if (len <= 0) { len = Bit::btohl(data_ + 4) + 8; }
    // clear any existing controlled contents
    if (master && noCopy){null();}
    // set control flag to !noCopy
    master = !noCopy;
    // either copy the data, or only the pointer, depending on flag
    if (noCopy){
      data = (char *)data_;
    }else{
      resize(len);
      if (bufferLen < len) {
        null();
        return;
      }
      memcpy(data, data_, len);
    }
    // check header type and store packet length
    dataLen = len;
    version = DTSC_INVALID;
    if (len < 4){
      FAIL_MSG("ReInit received a packet with size < 4");
      return;
    }
    if (!memcmp(data, Magic_Packet2, 4)){version = DTSC_V2;}
    if (!memcmp(data, Magic_Packet, 4)){version = DTSC_V1;}
    if (!memcmp(data, Magic_Header, 4)){version = DTSC_HEAD;}
    if (!memcmp(data, Magic_Command, 4)){version = DTCM;}
    if (version == DTSC_INVALID){FAIL_MSG("ReInit received a packet with invalid header");}
    if (version == DTSC_V2 && len < 20) {
      FAIL_MSG("ReInit received a version 2 packet of %u bytes, too short for its track and time", len);
      version = DTSC_INVALID;
    }
  }

  /// Re-initializes this Packet to contain a generic DTSC packet with the given data fields.
  /// When given a NULL pointer, the data is reserved and memset to 0
  /// If given a NULL pointer and a zero size, an empty packet is created.
  void Packet::genericFill(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData,
                           size_t packDataSize, uint64_t packBytePos, bool isKeyframe, uint64_t duration) {
    null();
    master = true;
    // time and trackID are part of the 20-byte header.
    // the container object adds 4 bytes (plus 2+namelen for each content, see below)
    // offset, if non-zero, adds 9 bytes (integer type) and 8 bytes (2+namelen)
    // bpos, if >= 0, adds 9 bytes (integer type) and 6 bytes (2+namelen)
    // keyframe, if true, adds 9 bytes (integer type) and 10 bytes (2+namelen)
    // data adds packDataSize+5 bytes (string type) and 6 bytes (2+namelen)
    if (packData && packDataSize < 1){
      FAIL_MSG("Attempted to fill a packet with %zu bytes for timestamp %" PRIu64 ", track %" PRIu32 "!",
               packDataSize, packTime, packTrack);
      return;
    }
    unsigned int sendLen = Packet::genericSize(packOffset, packBytePos, isKeyframe, packDataSize, duration);
    resize(sendLen);
    // set internal variables
    version = DTSC_V2;
    dataLen = sendLen;
    // write the first 20 bytes
    memcpy(data, "DTP2", 4);
    Bit::htobl(data + 4, sendLen - 8);
    Bit::htobl(data + 8, packTrack);
    Bit::htobll(data + 12, packTime);
    data[20] = 0xE0; // start container object
    unsigned int offset = 21;
    if (packOffset){
      memcpy(data + offset, "\000\006offset\001", 9);
      Bit::htobll(data + offset + 9, packOffset);
      offset += 17;
    }
    if (packBytePos){
      memcpy(data + offset, "\000\004bpos\001", 7);
      Bit::htobll(data + offset + 7, packBytePos);
      offset += 15;
    }
    if (isKeyframe){
      memcpy(data + offset, "\000\010keyframe\001\000\000\000\000\000\000\000\001", 19);
      offset += 19;
    }
    if (duration) {
      memcpy(data + offset, "\000\010duration\001", 11);
      Bit::htobll(data + offset + 11, duration);
      offset += 19;
    }
    memcpy(data + offset, "\000\004data\002", 7);
    Bit::htobl(data + offset + 7, packDataSize);
    if (packDataSize) { memcpy(data + offset + 11, packData, packDataSize); }
    // finish container with 0x0000EE
    memcpy(data + offset + 11 + packDataSize, "\000\000\356", 3);
  }

  /// sets the keyframe byte.
  void Packet::setKeyFrame(bool kf){
    uint32_t offset = 23;
    while (data[offset] != 'd' && data[offset] != 'k' && data[offset] != 'K'){
      switch (data[offset]){
      case 'o': offset += 17; break;
      case 'b': offset += 15; break;
      default: FAIL_MSG("Unknown field: %c", data[offset]);
      }
    }

    if (data[offset] == 'k' || data[offset] == 'K'){
      data[offset] = (kf ? 'k' : 'K');
      data[offset + 16] = (kf ? 1 : 0);
    }else{
      ERROR_MSG("Could not set keyframe - field not found!");
    }
  }

  void Packet::appendData(const char *appendData, uint32_t appendLen){
    resize(dataLen + appendLen);
    memcpy(data + dataLen - 3, appendData, appendLen);
    memcpy(data + dataLen - 3 + appendLen, "\000\000\356", 3); // end container
    dataLen += appendLen;
    Bit::htobl(data + 4, Bit::btohl(data + 4) + appendLen);
    uint32_t offset = getDataStringLenOffset();
    Bit::htobl(data + offset, Bit::btohl(data + offset) + appendLen);
  }

  void Packet::appendNal(const char *appendData, uint32_t appendLen){
    if (appendLen == 0){return;}

    resize(dataLen + appendLen + 4);
    Bit::htobl(data + dataLen - 3, appendLen);
    memcpy(data + dataLen - 3 + 4, appendData, appendLen);
    memcpy(data + dataLen - 3 + 4 + appendLen, "\000\000\356", 3); // end container
    dataLen += appendLen + 4;
    Bit::htobl(data + 4, Bit::btohl(data + 4) + appendLen + 4);
    uint32_t offset = getDataStringLenOffset();
    Bit::htobl(data + offset, Bit::btohl(data + offset) + appendLen + 4);

    prevNalSize = appendLen;
  }

  void Packet::upgradeNal(const char *appendData, uint32_t appendLen){
    if (appendLen == 0){return;}
    uint64_t sizeOffset = dataLen - 3 - 4 - prevNalSize;
    if (Bit::btohl(data + sizeOffset) != prevNalSize){
      FAIL_MSG("PrevNalSize state not correct");
      return;
    }
    resize(dataLen + appendLen); // Not + 4 as size bytes have already been written here.
    Bit::htobl(data + sizeOffset, prevNalSize + appendLen);
    prevNalSize += appendLen;
    memcpy(data + dataLen - 3, appendData, appendLen);
    memcpy(data + dataLen - 3 + appendLen, "\000\000\356", 3); // end container
    dataLen += appendLen;
    Bit::htobl(data + 4, Bit::btohl(data + 4) + appendLen);
    uint32_t offset = getDataStringLenOffset();
    Bit::htobl(data + offset, Bit::btohl(data + offset) + appendLen);
  }

  uint32_t Packet::getDataStringLen(){return Bit::btohl(data + getDataStringLenOffset());}

  /// Method can only be used when using internal functions to build the data.
  size_t Packet::getDataStringLenOffset(){
    size_t offset = 23;
    while (data[offset] != 'd' || Bit::btohs(data + offset - 2) != 4) {
      switch (data[offset]){
      case 'o': offset += 17; break;
      case 'b': offset += 15; break;
      case 'd': offset += 19; break;
      case 'k': offset += 19; break;
      case 'K': offset += 19; break;
      default: FAIL_MSG("Unknown field: %c", data[offset]); return -1;
      }
    }
    return offset + 5;
  }

  /// Helper function for skipping over whole DTSC parts.
  /// Returns null if the part does not end before max, or is nested too deep.
  static char *skipDTSC(char *p, char *max, size_t depth = 0) {
    if (p >= max) { return 0; }
    const size_t left = max - p;
    switch (p[0]) {
      case DTSC_INT:
      case DTSC_DOUBLE: return left > 9 ? p + 9 : 0;
      case DTSC_NULL: return left > 1 ? p + 1 : 0;
      case DTSC_STR: {
        if (left <= 5) { return 0; }
        const uint32_t strLen = Bit::btohl(p + 1);
        return strLen < left - 5 ? p + 5 + strLen : 0;
      }
      case DTSC_OBJ:
      case DTSC_CON:
      case DTSC_ARR: {
        if (depth >= DTMI_MAX_DEPTH) { return 0; }
        const bool named = p[0] != DTSC_ARR;
        ++p;
        while (max - p >= 2 && (p[0] || p[1])) { // while not encountering 0x0000 (we assume 0x0000EE)
          if (named) {
            const size_t nameLen = Bit::btohs(p);
            if (nameLen + 2 >= (size_t)(max - p)) { return 0; }
            p += 2 + nameLen;
          }
          p = skipDTSC(p, max, depth + 1);
          if (!p) { return 0; }
        }
        return max - p > 3 ? p + 3 : 0; // skip end marker
      }
      default: return 0;
    }
  }

  ///\brief Retrieves a single parameter as a string
  ///\param identifier The name of the parameter
  ///\param result A location on which the string will be returned
  ///\param len An integer in which the length of the string will be returned
  void Packet::getString(const char *identifier, char *&result, size_t &len) const{
    getScan().getMember(identifier).getString(result, len);
  }

  ///\brief Retrieves a single parameter as a string
  ///\param identifier The name of the parameter
  ///\param result The string in which to store the result
  void Packet::getString(const char *identifier, std::string &result) const{
    result = getScan().getMember(identifier).asString();
  }

  ///\brief Retrieves a single parameter as an integer
  ///\param identifier The name of the parameter
  ///\param result The result is stored in this integer
  void Packet::getInt(const char *identifier, uint64_t &result) const{
    result = getScan().getMember(identifier).asInt();
  }

  ///\brief Retrieves a single parameter as an integer
  ///\param identifier The name of the parameter
  ///\result The requested parameter as an integer
  uint64_t Packet::getInt(const char *identifier) const{
    uint64_t result;
    getInt(identifier, result);
    return result;
  }

  ///\brief Retrieves a single parameter as a boolean
  ///\param identifier The name of the parameter
  ///\param result The result is stored in this boolean
  void Packet::getFlag(const char *identifier, bool &result) const{
    uint64_t result_;
    getInt(identifier, result_);
    result = result_;
  }

  ///\brief Retrieves a single parameter as a boolean
  ///\param identifier The name of the parameter
  ///\result The requested parameter as a boolean
  bool Packet::getFlag(const char *identifier) const{
    bool result;
    getFlag(identifier, result);
    return result;
  }

  ///\brief Checks whether a parameter exists
  ///\param identifier The name of the parameter
  ///\result Whether the parameter exists or not
  bool Packet::hasMember(const char *identifier) const{
    return getScan().getMember(identifier).getType() > 0;
  }

  ///\brief Returns the timestamp of the packet.
  ///\return The timestamp of this packet.
  uint64_t Packet::getTime() const{
    if (version != DTSC_V2){
      if (!data){return 0;}
      return getInt("time");
    }
    return Bit::btohll(data + 12);
  }

  void Packet::setTime(uint64_t _time){
    if (!master){
      INFO_MSG("Can't set the time for this packet, as it is not master.");
      return;
    }
    Bit::htobll(data + 12, _time);
  }

  void Packet::nullMember(const std::string & memb){
    if (!master){
      INFO_MSG("Can't null '%s' for this packet, as it is not master.", memb.c_str());
      return;
    }
    getScan().nullMember(memb);
  }

  ///\brief Returns the track id of the packet.
  ///\return The track id of this packet.
  size_t Packet::getTrackId() const{
    if (version != DTSC_V2){return getInt("trackid");}
    return Bit::btohl(data + 8);
  }

  ///\brief Returns a pointer to the payload of this packet.
  ///\return A pointer to the payload of this packet.
  char *Packet::getData() const{return data;}

  ///\brief Returns the size of this packet.
  ///\return The size of this packet.
  uint32_t Packet::getDataLen() const{return dataLen;}

  ///\brief Returns the size of the payload of this packet.
  ///\return The size of the payload of this packet.
  uint32_t Packet::getPayloadLen() const{
    if (version == DTSC_V2){
      return dataLen - 20;
    }else{
      return dataLen - 8;
    }
  }

  /// Returns a DTSC::Scan instance to the contents of this packet.
  /// May return an invalid instance if this packet is invalid.
  Scan Packet::getScan() const{
    if (!*this || !getDataLen() || !getPayloadLen() || getDataLen() <= getPayloadLen()){
      return Scan();
    }
    return Scan(data + (getDataLen() - getPayloadLen()), getPayloadLen());
  }

  ///\brief Converts the packet into a JSON value
  ///\return A JSON::Value representation of this packet.
  JSON::Value Packet::toJSON() const{
    JSON::Value result;
    uint32_t i = 8;
    if (getVersion() == DTSC_V1){JSON::fromDTMI(data, dataLen, i, result);}
    if (getVersion() == DTSC_V2){JSON::fromDTMI2(data, dataLen, i, result);}
    return result;
  }

  std::string Packet::toSummary() const{
    std::stringstream out;
    char *res = 0;
    size_t len = 0;
    getString("data", res, len);
    out << getTrackId() << "@" << getTime() << ": " << len << " bytes";
    if (hasMember("keyframe")){out << " (keyframe)";}
    return out.str();
  }

  /// Create an invalid DTSC::Scan object by default.
  Scan::Scan(){
    p = 0;
    len = 0;
  }

  /// Create a DTSC::Scan object from memory pointer.
  Scan::Scan(char *pointer, size_t length){
    p = pointer;
    len = length;
  }

  /// Returns whether the DTSC::Scan object contains valid data.
  Scan::operator bool() const{return (p && len);}

  /// Returns an object representing the named indice of this object.
  /// Returns an invalid object if this indice doesn't exist or this isn't an object type.
  Scan Scan::getMember(const std::string &indice) const{
    return getMember(indice.data(), indice.size());
  }

  /// Returns whether this holds named members.
  bool Scan::isContainer() const {
    const char type = getType();
    return type == DTSC_OBJ || type == DTSC_CON;
  }

  /// Returns where the first member or element of this object or array is, if it has any.
  char *Scan::firstMember() const {
    return p + 1;
  }

  /// Returns whether there is a member or element at i, rather than the end marker or the end of
  /// the data (we assume 0x0000 is 0x0000EE). False for null, which skipDTSC returns on bad data.
  bool Scan::atMember(const char *i) const {
    return i && p + len - i >= 2 && (i[0] || i[1]);
  }

  /// Returns the value of the object member at i, which atMember() is true for: what follows its
  /// name. Returns null if that is outside of the data.
  char *Scan::memberValue(const char *i) const {
    const size_t nameLen = Bit::btohs(i);
    return nameLen + 2 < (size_t)(p + len - i) ? (char *)i + 2 + nameLen : 0;
  }

  /// Returns the value at i, limited to the data this has from there.
  Scan Scan::valueAt(char *i) const {
    return Scan(i, p + len - i);
  }

  /// Returns an object representing the named indice of this object.
  /// Returns an invalid object if this indice doesn't exist or this isn't an object type.
  Scan Scan::getMember(const char *indice, const size_t ind_len) const{
    if (!isContainer()) { return Scan(); }
    for (char *i = firstMember(); atMember(i);) {
      char *val = memberValue(i);
      if (!val) { return Scan(); }
      if (ind_len == (size_t)(val - i - 2) && !memcmp(indice, i + 2, ind_len)) { return valueAt(val); }
      i = skipDTSC(val, p + len);
    }
    return Scan();
  }

  /// If this is an object type and contains the given indice/len, sets the indice name to all zeroes.
  void Scan::nullMember(const std::string & indice){
    nullMember(indice.data(), indice.size());
  }

  /// If this is an object type and contains the given indice/len, sets the indice name to all zeroes.
  void Scan::nullMember(const char * indice, const size_t ind_len){
    if (!isContainer()) { return; }
    for (char *i = firstMember(); atMember(i);) {
      char *val = memberValue(i);
      if (!val) { return; }
      if (ind_len == (size_t)(val - i - 2) && !memcmp(indice, i + 2, ind_len)) {
        memset(i + 2, 0, ind_len);
        return;
      }
      i = skipDTSC(val, p + len);
    }
  }

  /// Returns an object representing the named indice of this object.
  /// Returns an invalid object if this indice doesn't exist or this isn't an object type.
  bool Scan::hasMember(const std::string &indice) const{
    return getMember(indice.data(), indice.size());
  }

  /// Returns whether an object representing the named indice of this object exists.
  /// Returns false if this indice doesn't exist or this isn't an object type.
  bool Scan::hasMember(const char *indice, const size_t ind_len) const{
    return getMember(indice, ind_len);
  }

  /// Returns an object representing the named indice of this object.
  /// Returns an invalid object if this indice doesn't exist or this isn't an object type.
  Scan Scan::getMember(const char *indice) const{return getMember(indice, strlen(indice));}

  /// Returns the amount of indices if an array, the amount of members if an object, or zero
  /// otherwise. An element or member that is cut off or invalid ends the count.
  size_t Scan::getSize() const{
    const bool named = isContainer();
    if (!named && getType() != DTSC_ARR) { return 0; }
    size_t count = 0;
    for (char *i = firstMember(); atMember(i); i = skipDTSC(i, p + len)) {
      if (named) {
        i = memberValue(i);
        if (!i) { break; }
      }
      ++count;
    }
    return count;
  }

  /// Loops over all members of an object or array and calls the callback function for each.
  /// If an object, sets the second argument to the name of the member.
  void Scan::forEachMember(std::function<void(const Scan &, const std::string &)> cb) const {
    const bool named = isContainer();
    if (!named && getType() != DTSC_ARR) { return; }
    for (char *i = firstMember(); atMember(i); i = skipDTSC(i, p + len)) {
      if (!named) {
        cb(valueAt(i), "");
        continue;
      }
      char *val = memberValue(i);
      if (!val) { return; }
      cb(valueAt(val), std::string(i + 2, val - i - 2));
      i = val;
    }
  }

  /// Loops over all members of an object or array and calls the callback function for each.
  void Scan::forEachMember(std::function<void(const Scan &)> cb) const {
    const bool named = isContainer();
    if (!named && getType() != DTSC_ARR) { return; }
    for (char *i = firstMember(); atMember(i); i = skipDTSC(i, p + len)) {
      if (named) {
        i = memberValue(i);
        if (!i) { return; }
      }
      cb(valueAt(i));
    }
  }

  /// Returns an object representing the num-th indice of this array.
  /// If not an array but an object, it returns the num-th member, instead.
  /// Returns an invalid object if this indice doesn't exist or this isn't an array or object type.
  Scan Scan::getIndice(size_t num) const{
    const bool named = isContainer();
    if (!named && getType() != DTSC_ARR) { return Scan(); }
    for (char *i = firstMember(); atMember(i); i = skipDTSC(i, p + len)) {
      if (named) {
        i = memberValue(i);
        if (!i) { break; }
      }
      if (!num--) { return valueAt(i); }
    }
    return Scan();
  }

  /// Returns the name of the num-th member of this object.
  /// Returns an empty string on error or when not an object.
  std::string Scan::getIndiceName(size_t num) const{
    if (!isContainer()) { return ""; }
    for (char *i = firstMember(); atMember(i);) {
      char *val = memberValue(i);
      if (!val) { break; }
      if (!num--) { return std::string(i + 2, val - i - 2); }
      i = skipDTSC(val, p + len);
    }
    return "";
  }

  /// Returns the first byte of this DTSC value, or 0 on error.
  char Scan::getType() const{
    if (!p || !len) { return 0; }
    return p[0];
  }

  bool Scan::isString() const {
    return getType() == DTSC_STR;
  }

  bool Scan::isInt() const {
    return getType() == DTSC_INT;
  }

  bool Scan::isDouble() const {
    return getType() == DTSC_DOUBLE;
  }

  bool Scan::isArray() const {
    return getType() == DTSC_ARR;
  }

  bool Scan::isObject() const {
    return getType() == DTSC_OBJ;
  }

  bool Scan::isNull() const {
    return getType() == DTSC_NULL;
  }

  /// Returns the boolean value of this DTSC value.
  /// Numbers are compared to 0.
  /// Strings are checked for non-zero length.
  /// Objects and arrays are checked for content.
  /// Returns false on error or in other cases.
  bool Scan::asBool() const{
    switch (getType()){
    case DTSC_STR: return len >= 5 && (p[1] | p[2] | p[3] | p[4]);
    case DTSC_INT: return (asInt() != 0);
    case DTSC_NULL: return 0;
    case DTSC_DOUBLE: return asDouble() != 0;
    case DTSC_OBJ:
    case DTSC_CON:
    case DTSC_ARR: return len >= 3 && (p[1] | p[2]);
    default: return false;
    }
  }

  /// Returns the long long value of this DTSC number value.
  /// Will convert string values to numbers, taking octal and hexadecimal types into account.
  /// Illegal or invalid values return 0.
  int64_t Scan::asInt() const{
    switch (getType()){
    case DTSC_INT: return len >= 9 ? Bit::btohll(p + 1) : 0;
    case DTSC_NULL: return 0;
    case DTSC_DOUBLE: return len >= 9 ? Bit::btohd(p + 1) : 0;
      case DTSC_STR: return strtoll(asString().c_str(), 0, 0); // The data has no terminating zero
    default: return 0;
    }
  }

  double Scan::asDouble() const {
    switch (getType()) {
      case DTSC_INT: return len >= 9 ? Bit::btohll(p + 1) : 0;
      case DTSC_NULL: return 0;
      case DTSC_DOUBLE: return len >= 9 ? Bit::btohd(p + 1) : 0;
      case DTSC_STR: return strtoll(asString().c_str(), 0, 0); // The data has no terminating zero
      default: return 0;
    }
  }

  /// Returns the string value of this DTSC string value.
  /// Uses getString internally, if a string.
  /// Converts integer values to strings.
  /// Returns an empty string on error.
  std::string Scan::asString() const{
    switch (getType()){
    case DTSC_INT:{
      std::stringstream st;
      st << asInt();
      return st.str();
    }break;
    case DTSC_DOUBLE: {
      std::stringstream st;
      st << asDouble();
      return st.str();
    } break;
    case DTSC_NULL: {
      return "null";
    } break;
    case DTSC_STR:{
      char *str;
      size_t strlen;
      getString(str, strlen);
      return strlen ? std::string(str, strlen) : std::string();
    }break;
    }
    return "";
  }

  /// Sets result to a pointer to the string, and strlen to the length of it.
  /// Sets both to zero if this isn't a DTSC string value, or if it claims more than the data has.
  /// Attempts absolutely no conversion.
  void Scan::getString(char *&result, size_t &strlen) const{
    if (getType() == DTSC_STR && len >= 5) {
      const uint32_t claimed = Bit::btohl(p + 1);
      if (claimed <= len - 5) {
        result = p + 5;
        strlen = claimed;
        return;
      }
    }
    result = 0;
    strlen = 0;
  }

  /// Returns the DTSC scan object as a JSON value
  /// Returns an empty object on error.
  JSON::Value Scan::asJSON() const{
    JSON::Value result;
    unsigned int i = 0;
    JSON::fromDTMI(p, len, i, result);
    return result;
  }

  /// \todo Move this function to some generic area. Duplicate from json.cpp
  static inline char hex2c(char c){
    if (c < 10){return '0' + c;}
    if (c < 16){return 'A' + (c - 10);}
    return '0';
  }

  /// \todo Move this function to some generic area. Duplicate from json.cpp
  static std::string string_escape(const std::string val){
    std::stringstream out;
    out << "\"";
    for (size_t i = 0; i < val.size(); ++i){
      switch (val.data()[i]){
      case '"': out << "\\\""; break;
      case '\\': out << "\\\\"; break;
      case '\n': out << "\\n"; break;
      case '\b': out << "\\b"; break;
      case '\f': out << "\\f"; break;
      case '\r': out << "\\r"; break;
      case '\t': out << "\\t"; break;
      default:
        if (val.data()[i] < 32 || val.data()[i] > 126){
          out << "\\u00";
          out << hex2c((val.data()[i] >> 4) & 0xf);
          out << hex2c(val.data()[i] & 0xf);
        }else{
          out << val.data()[i];
        }
        break;
      }
    }
    out << "\"";
    return out.str();
  }

  std::string Scan::toPrettyString(size_t indent) const{
    // Each level indents by two, so this is the nesting depth when called without an indent.
    if (indent > DTMI_MAX_DEPTH * 2) { return "..."; }
    switch (getType()){
    case DTSC_STR:{
      char *str;
      size_t strlen;
      getString(str, strlen);
      if (strlen > 250){
        std::stringstream ret;
        ret << "\"" << strlen << " bytes of data\"";
        return ret.str();
      }
      return string_escape(asString());
    }
    case DTSC_INT:{
      std::stringstream ret;
      ret << asInt();
      return ret.str();
    }
    case DTSC_DOUBLE: {
      std::stringstream ret;
      ret << asDouble();
      return ret.str();
    }
    case DTSC_NULL: {
      return "null";
    }
    case DTSC_OBJ:
    case DTSC_CON:{
      std::stringstream ret;
      ret << "{" << std::endl;
      indent += 2;
      bool first = true;
      forEachMember([&](const Scan & member, const std::string & name) {
        if (!first) { ret << "," << std::endl; }
        first = false;
        ret << std::string(indent, ' ') << "\"" << name << "\": " << member.toPrettyString(indent);
      });
      indent -= 2;
      ret << std::endl << std::string(indent, ' ') << "}";
      return ret.str();
    }
    case DTSC_ARR:{
      std::stringstream ret;
      ret << "[" << std::endl;
      indent += 2;
      bool first = true;
      forEachMember([&](const Scan & element) {
        if (!first) { ret << "," << std::endl; }
        first = false;
        ret << std::string(indent, ' ') << element.toPrettyString(indent);
      });
      indent -= 2;
      ret << std::endl << std::string(indent, ' ') << "]";
      return ret.str();
    }
    default: return "Error";
    }
  }

  /// Initialize metadata from referenced DTSC::Scan object in master mode.
  Meta::Meta(const std::string &_streamName, const DTSC::Scan &src){
    ignoredPid = 0;
    version = DTSH_VERSION;
    streamMemBuf = 0;
    isMemBuf = false;
    isMaster = true;
    removeLimiter();
    reInit(_streamName, src);
  }

  /// Initialize empty metadata, in master or slave mode.
  /// If stream name is empty, slave mode is enforced.
  Meta::Meta(const std::string &_streamName, bool master, bool autoBackOff){
    ignoredPid = 0;
    if (!_streamName.size()){master = false;}
    version = DTSH_VERSION;
    streamMemBuf = 0;
    isMemBuf = false;
    isMaster = master;
    removeLimiter();
    reInit(_streamName, master, autoBackOff);
  }

  /// Initialize metadata from given DTSH file in master mode.
  Meta::Meta(const std::string &_streamName, const std::string &fileName){
    ignoredPid = 0;
    version = DTSH_VERSION;
    streamMemBuf = 0;
    isMemBuf = false;
    isMaster = true;
    removeLimiter();
    reInit(_streamName, fileName);
  }

  void Meta::setMaster(bool _master){isMaster = _master;}

  bool Meta::getMaster() const{return isMaster;}

  /// Calls clear(), then initializes freshly.
  /// If stream name is set, uses shared memory backing.
  /// If stream name is empty, uses non-shared memory backing.
  void Meta::reInit(const std::string &_streamName, bool master, bool autoBackOff){
    clear();
    if (_streamName == ""){
      sBufMem();
    }else{
      sBufShm(_streamName, DEFAULT_TRACK_COUNT, master, autoBackOff);
    }
    if (isMaster || stream.isReady()) { streamInit(); }
    if (isMaster){
      stream.setReady();
      trackList.setReady();
    }
  }

  /// Calls clear(), then initializes freshly with non-shared memory backing and room for
  /// trackCount tracks, so a caller that knows how many tracks it adds never grows the track list.
  void Meta::reInitMemory(size_t trackCount) {
    clear();
    if (trackCount < DEFAULT_TRACK_COUNT) { trackCount = DEFAULT_TRACK_COUNT; }
    isMaster = true;
    sBufMem(trackCount);
    streamInit(trackCount);
    stream.setReady();
    trackList.setReady();
  }

  /// Calls clear(), then initializes from given DTSH file in master mode.
  /// Internally calls reInit(const std::string&, const DTSC::Scan&).
  /// If stream name is set, uses shared memory backing.
  /// If stream name is empty, uses non-shared memory backing.
  void Meta::reInit(const std::string &_streamName, const std::string &fileName){
    clear();

    ///\todo Implement absence of keysizes here instead of input::parseHeader
    std::ifstream inFile(fileName.c_str());
    if (!inFile.is_open()){return;}
    inFile.seekg(0, std::ios_base::end);
    const std::streamoff fileSize = inFile.tellg();
    inFile.seekg(0, std::ios_base::beg);
    if (fileSize < 8 || fileSize > UINT32_MAX) {
      FAIL_MSG("Not a header file: %s (%" PRId64 " bytes)", fileName.c_str(), (int64_t)fileSize);
      return;
    }

    char *scanBuf = (char *)malloc(fileSize);
    if (!scanBuf || !inFile.read(scanBuf, fileSize)) {
      FAIL_MSG("Could not read header file %s", fileName.c_str());
      free(scanBuf);
      return;
    }

    inFile.close();
    DTSC::Packet pkt(scanBuf, fileSize, true);
    reInit(_streamName, pkt.getScan());
    free(scanBuf);
  }

  /// Calls clear(), then initializes from the given DTSC:Scan object in master mode.
  /// If stream name is set, uses shared memory backing.
  /// If stream name is empty, uses non-shared memory backing.
  void Meta::reInit(const std::string &_streamName, const DTSC::Scan &src){
    clear();

    const DTSC::Scan srcTracks = src.getMember("tracks");
    size_t tNum = srcTracks.getSize();
    if (tNum > MAX_TRACK_LIST) {
      FAIL_MSG("Ignoring the tracks of a header that lists %zu of them", tNum);
      tNum = 0;
    }

    if (_streamName == ""){
      sBufMem(tNum);
    }else{
      sBufShm(_streamName, tNum, true);
    }
    if (isMemBuf && !streamMemBuf) { return; }
    streamInit(tNum);

    setVod(src.hasMember("vod") && src.getMember("vod").asInt());
    setLive(src.hasMember("live") && src.getMember("live").asInt());

    version = src.getMember("version").asInt();

    if (src.hasMember("inputLocalVars")) { inputLocalVars.fromString(src.getMember("inputLocalVars").asString()); }

    if (tNum) {
      srcTracks.forEachMember([this](const DTSC::Scan & trak) { addTrackFrom(trak); });
    }

    // Unix Time at zero point of a stream
    if (src.hasMember("unixzero")){
      setBootMsOffset(src.getMember("unixzero").asInt() - Util::unixMS() + Util::bootMS());
      setUTCOffset(src.getMember("unixzero").asInt());
    }else{
      MEDIUM_MSG("No member \'unixzero\' found in DTSC::Scan. Calculating locally.");
      int64_t nowMs = 0;
      for (std::map<size_t, Track>::iterator it = tracks.begin(); it != tracks.end(); it++){
        if (it->second.track.getInt(it->second.trackNowmsField) > nowMs){
          nowMs = it->second.track.getInt(it->second.trackNowmsField);
        }
      }
      setBootMsOffset(Util::bootMS() - nowMs);
    }
    stream.setReady();
    trackList.setReady();
  }

  /// The index columns of one track that a DTSH file stores in fields narrower than the metadata in
  /// memory: the key count of a fragment in 8 bits, the duration of a key and the size of a part in
  /// 24 bits and the part count of a key in 16 bits.
  struct DtshIndex {
      std::vector<uint64_t> fragKeys, fragFirstKey;
      std::vector<uint64_t> keyDuration, keyNumber, keyParts, keyTime, keySize;
      std::vector<uint64_t> partSize, partDuration;
      uint64_t lastms;
  };

  /// Restores the part counts of the keys from the part durations, for an index whose 16-bit part
  /// counts do not add up to its part table. The parts of every key but the last one last until the
  /// next key, and a part that holds the largest 24-bit duration lasts at least that long. A key
  /// takes the one count with its stored low 16 bits whose parts last that long; the last key takes
  /// the parts that remain. Returns false, leaving the counts it did not restore, when a key has no
  /// such count or more than one.
  static bool restoreKeyParts(DtshIndex & x) {
    const size_t keyCount = x.keyTime.size();
    const size_t partCount = x.partSize.size();
    std::vector<uint64_t> elapsed(partCount + 1, 0);
    std::vector<uint64_t> held(partCount + 1, 0);
    for (size_t p = 0; p < partCount; ++p) {
      elapsed[p + 1] = elapsed[p] + x.partDuration[p];
      held[p + 1] = held[p] + (x.partDuration[p] >= 0xFFFFFF ? 1 : 0);
    }
    uint64_t first = 0;
    for (size_t k = 0; k < keyCount; ++k) {
      // Every key holds at least one part.
      const uint64_t laterKeys = keyCount - 1 - k;
      if (first + laterKeys >= partCount) { return false; }
      const uint64_t room = partCount - first - laterKeys;
      if (!laterKeys) {
        if ((room & 0xFFFF) != (x.keyParts[k] & 0xFFFF)) { return false; }
        x.keyParts[k] = room;
        return true;
      }
      if (x.keyTime[k + 1] < x.keyTime[k]) { return false; }
      const uint64_t span = x.keyTime[k + 1] - x.keyTime[k];
      uint64_t found = 0;
      size_t fits = 0;
      for (uint64_t count = x.keyParts[k] & 0xFFFF; count <= room; count += 0x10000) {
        if (!count) { continue; }
        const uint64_t lasted = elapsed[first + count] - elapsed[first];
        const bool atLeast = held[first + count] != held[first];
        if (lasted == span || (atLeast && lasted < span)) {
          found = count;
          ++fits;
        }
      }
      if (fits != 1) { return false; }
      x.keyParts[k] = found;
      first += found;
    }
    return first == partCount;
  }

  /// Restores the values of an index that a DTSH file holds only the low bits of, from the values it
  /// holds in full. A fragment holds the keys up to the first key of the next fragment, or up to the
  /// last key. Every key but the last one lasts until the next key, the last one until the last
  /// packet of the track. The size of a key counts each of its packets with a DTSC header of less
  /// than 256 bytes, so a key of fewer than 65536 parts is less than 16 MiB larger than its parts,
  /// and any further multiple of 16 MiB belongs to its first part. A value that keeps no such
  /// relation with its stored low bits stays as stored. Returns false when the part counts of the
  /// keys still do not add up to the part table.
  static bool restoreDtshIndex(DtshIndex & x) {
    const size_t fragCount = x.fragKeys.size();
    const size_t keyCount = x.keyTime.size();
    const size_t partCount = x.partSize.size();
    for (size_t i = 0; i < fragCount; ++i) {
      if (i + 1 >= fragCount && !keyCount) { break; }
      const uint64_t end = i + 1 < fragCount ? x.fragFirstKey[i + 1] : x.keyNumber[keyCount - 1] + 1;
      if (end < x.fragFirstKey[i]) { continue; }
      const uint64_t keys = end - x.fragFirstKey[i];
      if (keys > 0xFF && (keys & 0xFF) == x.fragKeys[i]) { x.fragKeys[i] = keys; }
    }
    for (size_t i = 0; i < keyCount; ++i) {
      const uint64_t end = i + 1 < keyCount ? x.keyTime[i + 1] : x.lastms;
      if (end < x.keyTime[i]) { continue; }
      const uint64_t duration = end - x.keyTime[i];
      if (duration > 0xFFFFFF && (duration & 0xFFFFFF) == x.keyDuration[i]) { x.keyDuration[i] = duration; }
    }
    uint64_t listed = 0;
    for (size_t i = 0; i < keyCount; ++i) { listed += x.keyParts[i]; }
    if (listed != partCount && !restoreKeyParts(x)) { return false; }
    uint64_t first = 0;
    for (size_t k = 0; k < keyCount; ++k) {
      const uint64_t count = x.keyParts[k];
      if (count && count <= 0xFFFF && first + count <= partCount) {
        uint64_t bytes = 0;
        for (uint64_t p = first; p < first + count; ++p) { bytes += x.partSize[p]; }
        if (x.keySize[k] >= bytes + 0x1000000) { x.partSize[first] += (x.keySize[k] - bytes) & ~0xFFFFFFull; }
      }
      first += count;
    }
    return true;
  }

  /// Returns the frame size of a track that a header describes and that is received as a raw track,
  /// or zero for one that is received as a standard track.
  static size_t rawTrackFrameSize(const std::string & codec, uint64_t width, uint64_t height) {
    if (codec != "UYVY" && codec != "YUYV") { return 0; }
    return Util::pixfmtToSize(codec, width, height);
  }

  void Meta::addTrackFrom(const DTSC::Scan & trak) {
    char *fragStor = 0;
    char *keyStor = 0;
    char *partStor = 0;
    char *keySizeStor = 0;
    size_t fragLen = 0;
    size_t keyLen = 0;
    size_t partLen = 0;
    size_t keySizeLen = 0;
    uint32_t fragCount = DEFAULT_FRAGMENT_COUNT;
    uint32_t keyCount  = DEFAULT_KEY_COUNT;
    uint32_t partCount = DEFAULT_PART_COUNT;

    if (trak.hasMember("fragments") && trak.hasMember("keys") && trak.hasMember("parts") && trak.hasMember("keysizes")){
      trak.getMember("fragments").getString(fragStor, fragLen);
      trak.getMember("keys").getString(keyStor, keyLen);
      trak.getMember("parts").getString(partStor, partLen);
      trak.getMember("keysizes").getString(keySizeStor, keySizeLen);
      fragCount = fragLen / DTSH_FRAGMENT_SIZE;
      keyCount = keyLen / DTSH_KEY_SIZE;
      partCount = partLen / DTSH_PART_SIZE;
    }
    size_t tIdx;

    std::string codec = trak.getMember("codec").asString();

    // Known static frame sizes are raw tracks, which have none of the tables. All others, including
    // raw formats without a static size here, are standard tracks: see createDescribedTrack.
    const size_t staticSize = rawTrackFrameSize(codec, trak.getMember("width").asInt(), trak.getMember("height").asInt());
    if (staticSize) {
      tIdx = addTrack(0, 0, 0, 0, true, staticSize);
      fragLen = keyLen = partLen = keySizeLen = 0;
    } else {
      tIdx = addTrack(fragCount, keyCount, partCount);
    }
    if (tIdx == INVALID_TRACK_ID) {
      FAIL_MSG("Could not add %s track %" PRId64 " from a header", codec.c_str(), trak.getMember("trackid").asInt());
      return;
    }

    setType(tIdx, trak.getMember("type").asString());
    setCodec(tIdx, codec);
    setInit(tIdx, trak.getMember("init").asString());
    setLang(tIdx, trak.getMember("lang").asString());
    setID(tIdx, trak.getMember("trackid").asInt());
    setFirstms(tIdx, trak.getMember("firstms").asInt());
    setLastms(tIdx, trak.getMember("lastms").asInt());
    if (trak.hasMember("nowms")) { setNowms(tIdx, trak.getMember("nowms").asInt()); }
    setBps(tIdx, trak.getMember("bps").asInt());
    setMaxBps(tIdx, trak.getMember("maxbps").asInt());
    if (trak.hasMember("source")) {
      setSourceTrack(tIdx, trak.getMember("source").asInt() - 1);
    } else {
      setSourceTrack(tIdx, INVALID_TRACK_ID);
    }
    if (trak.getMember("type").asString() == "video"){
      setWidth(tIdx, trak.getMember("width").asInt());
      setRotation(tIdx, trak.getMember("rotation").asInt());
      setMirror(tIdx, trak.getMember("mirror").asInt());
      setHeight(tIdx, trak.getMember("height").asInt());
      setFpks(tIdx, trak.getMember("fpks").asInt());
      setEfpks(tIdx, trak.getMember("efpks").asInt());

    }else if (trak.getMember("type").asString() == "audio"){
      // rate channels size
      setRate(tIdx, trak.getMember("rate").asInt());
      setChannels(tIdx, trak.getMember("channels").asInt());
      setSize(tIdx, trak.getMember("size").asInt());
      setCodecDelay(tIdx, trak.getMember("codecdelay").asInt());
    }

    //Do not parse any of the more complex data, if any of it is missing.
    if (!fragLen || !keyLen || !partLen || !keySizeLen){return;}

    //Ok, we have data, let's parse it, too.
    Track &s = tracks[tIdx];
    DtshIndex x;
    x.lastms = getLastms(tIdx);
    x.fragKeys.resize(fragCount);
    x.fragFirstKey.resize(fragCount);
    std::vector<uint64_t> fragDuration(fragCount), fragSize(fragCount);
    for (size_t i = 0; i < fragCount; i++) {
      char *ptr = fragStor + (i * DTSH_FRAGMENT_SIZE);
      fragDuration[i] = Bit::btohl(ptr);
      x.fragKeys[i] = (uint8_t)ptr[4];
      x.fragFirstKey[i] = Bit::btohl(ptr + 5) - 1;
      fragSize[i] = Bit::btohl(ptr + 9);
    }

    const size_t keySizeCount = keySizeLen / 4;
    std::vector<uint64_t> keyBpos(keyCount);
    x.keyDuration.resize(keyCount);
    x.keyNumber.resize(keyCount);
    x.keyParts.resize(keyCount);
    x.keyTime.resize(keyCount);
    x.keySize.resize(keyCount);
    for (size_t i = 0; i < keyCount; i++) {
      char *ptr = keyStor + (i * DTSH_KEY_SIZE);
      keyBpos[i] = Bit::btohll(ptr);
      x.keyDuration[i] = Bit::btoh24(ptr + 8);
      x.keyNumber[i] = Bit::btohl(ptr + 11);
      x.keyParts[i] = Bit::btohs(ptr + 15);
      x.keyTime[i] = Bit::btohll(ptr + 17);
      x.keySize[i] = i < keySizeCount ? Bit::btohl(keySizeStor + (i * 4)) : 0; // NOT WITH ptr!!
    }

    x.partSize.resize(partCount);
    x.partDuration.resize(partCount);
    std::vector<uint64_t> partOffset(partCount);
    for (size_t i = 0; i < partCount; i++) {
      char *ptr = partStor + (i * DTSH_PART_SIZE);
      x.partSize[i] = Bit::btoh24(ptr);
      x.partDuration[i] = Bit::btoh24(ptr + 3);
      const uint64_t offset = Bit::btoh24(ptr + 6);
      partOffset[i] = (offset & 0x800000) ? offset - 0x1000000 : offset;
    }

    // An index whose part counts stay inconsistent keeps them, for readers to recognize.
    restoreDtshIndex(x);
    std::vector<uint64_t> keyFirstPart(keyCount);
    uint64_t totalPartCount = 0;
    for (size_t i = 0; i < keyCount; i++) {
      keyFirstPart[i] = totalPartCount;
      totalPartCount += x.keyParts[i];
    }

    if (fragCount) {
      s.fragments.setInts("duration", fragDuration.data(), fragCount);
      s.fragments.setInts("keys", x.fragKeys.data(), fragCount);
      s.fragments.setInts("firstkey", x.fragFirstKey.data(), fragCount);
      s.fragments.setInts("size", fragSize.data(), fragCount);
    }
    s.fragments.addRecords(fragCount);

    if (keyCount) {
      s.keys.setInts("bpos", keyBpos.data(), keyCount);
      s.keys.setInts("duration", x.keyDuration.data(), keyCount);
      s.keys.setInts("number", x.keyNumber.data(), keyCount);
      s.keys.setInts("parts", x.keyParts.data(), keyCount);
      s.keys.setInts("time", x.keyTime.data(), keyCount);
      s.keys.setInts("size", x.keySize.data(), keyCount);
      s.keys.setInts("firstpart", keyFirstPart.data(), keyCount);
    }
    s.keys.addRecords(keyCount);

    if (partCount) {
      s.parts.setInts("size", x.partSize.data(), partCount);
      s.parts.setInts("duration", x.partDuration.data(), partCount);
      s.parts.setInts("offset", partOffset.data(), partCount);
    }
    s.parts.addRecords(partCount);
  }

  /// Simply calls clear()
  Meta::~Meta(){clear();}

  /// Switches the object to non-shared memory backed mode, with enough room for the given track
  /// count. Should not be called repeatedly, nor to switch modes.
  void Meta::sBufMem(size_t trackCount){
    size_t bufferSize = META_META_OFFSET + META_TRACK_OFFSET + META_META_RECORDSIZE +
                        (trackCount * META_TRACK_RECORDSIZE);
    isMemBuf = true;
    streamMemBuf = (char *)calloc(1, bufferSize);
    if (!streamMemBuf) { FAIL_MSG("Could not allocate %zu bytes for metadata of %zu tracks", bufferSize, trackCount); }
    stream = Util::RelAccX(streamMemBuf, false);
  }

  /// Initializes shared memory backed mode, with enough room for the given track count.
  /// Should not be called repeatedly, nor to switch modes.
  void Meta::sBufShm(const std::string &_streamName, size_t trackCount, bool master, bool autoBackOff){
    isMaster = master;
    if (isMaster){HIGH_MSG("Creating meta page for stream %s", _streamName.c_str());}

    size_t bufferSize = META_META_OFFSET + META_TRACK_OFFSET + META_META_RECORDSIZE +
                        (trackCount * META_TRACK_RECORDSIZE);

    isMemBuf = false;
    streamName = _streamName;

    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_META, streamName.c_str());

    if (master){
      // Before the stream page, so every process that finds the stream finds its process outputs.
      openProcessOutputs(true);
      streamPage.init(pageName, bufferSize, false, false);
      if (streamPage.mapped){
        FAIL_MSG("Re-claiming page %s", pageName);
        BACKTRACE;
      }else{
        streamPage.init(pageName, bufferSize, true);
      }
      streamPage.master = false;
      stream = Util::RelAccX(streamPage.mapped, false);
    }else{
      streamPage.init(pageName, bufferSize, false, autoBackOff);
      if (!streamPage.mapped){
        if (master || autoBackOff) { INFO_MSG("Page %s not found", pageName); }
        return;
      }
      stream = Util::RelAccX(streamPage.mapped, true);
      openProcessOutputs(false);
    }
  }

  /// In master mode, creates and stores the fields for the "stream" child object.
  /// In slave mode, simply calls refresh().
  /// Regardless, afterwards the internal RelAccXFieldData members are updated with their correct
  /// values.
  void Meta::streamInit(size_t trackCount){
    if (isMaster){
      ///\todo Add safety for non-initialized stream object;
      stream.addField("vod", RAX_UINT);
      stream.addField("live", RAX_UINT);
      stream.addField("tracks", RAX_NESTED, META_TRACK_OFFSET + (trackCount * META_TRACK_RECORDSIZE));
      stream.addField("source", RAX_STRING, 512);
      stream.addField("maxkeepaway", RAX_16UINT);
      stream.addField("bufferwindow", RAX_64UINT);
      stream.addField("bootmsoffset", RAX_64INT);
      stream.addField("utcoffset", RAX_64INT);
      stream.addField("utcsource", RAX_UINT, 1);
      stream.addField("minfragduration", RAX_64UINT);
      stream.setRCount(1);
      stream.addRecords(1);
      streamTracksField = stream.getFieldData("tracks");

      trackList = Util::RelAccX(stream.getPointer(streamTracksField), false);
      trackList.addField("valid", RAX_UINT);
      trackList.addField("id", RAX_32UINT);
      trackList.addField("type", RAX_32STRING);
      trackList.addField("codec", RAX_32STRING);
      trackList.addField("page", RAX_256STRING);
      trackList.addField("lastupdate", RAX_64UINT);
      trackList.addField("pid", RAX_64UINT);
      trackList.addField("minkeepaway", RAX_64UINT);
      trackList.addField("sourcetid", RAX_32UINT);
      trackList.addField("encryption", RAX_256STRING);
      trackList.addField("ivec", RAX_64UINT);
      trackList.addField("widevine", RAX_256STRING);
      trackList.addField("playready", RAX_STRING, 1024);

      trackList.setRCount(trackCount);
      preloadTrackFields();
    }else{
      if (stream.isReady()){streamTracksField = stream.getFieldData("tracks");}
      refresh();
    }
    // Initialize internal bufferFields
    updateFieldDataReferences();
  }

  void Meta::updateFieldDataReferences(){
    streamVodField = stream.getFieldData("vod");
    streamLiveField = stream.getFieldData("live");
    streamSourceField = stream.getFieldData("source");
    streamMaxKeepAwayField = stream.getFieldData("maxkeepaway");
    streamBufferWindowField = stream.getFieldData("bufferwindow");
    streamBootMsOffsetField = stream.getFieldData("bootmsoffset");
    streamUTCOffsetField = stream.getFieldData("utcoffset");
    streamUTCSourceField = stream.getFieldData("utcsource");
    streamMinimumFragmentDurationField = stream.getFieldData("minfragduration");
  }

  void Meta::preloadTrackFields(){
    trackValidField = trackList.getFieldData("valid");
    trackIdField = trackList.getFieldData("id");
    trackTypeField = trackList.getFieldData("type");
    trackCodecField = trackList.getFieldData("codec");
    trackPageField = trackList.getFieldData("page");
    trackLastUpdateField = trackList.getFieldData("lastupdate");
    trackPidField = trackList.getFieldData("pid");
    trackMinKeepAwayField = trackList.getFieldData("minkeepaway");
    trackSourceTidField = trackList.getFieldData("sourcetid");
    trackEncryptionField = trackList.getFieldData("encryption");
    trackIvecField = trackList.getFieldData("ivec");
    trackWidevineField = trackList.getFieldData("widevine");
    trackPlayreadyField = trackList.getFieldData("playready");
  }

  void Meta::resizeTrackList(size_t newTrackCount){
    if (!stream.isReady()){return;}
    // Doubling the size of an empty list, as a header without tracks makes, would not grow it.
    if (newTrackCount < DEFAULT_TRACK_COUNT) { newTrackCount = DEFAULT_TRACK_COUNT; }
    if (newTrackCount > MAX_TRACK_LIST) {
      FAIL_MSG("Not resizing the track list to %zu tracks: it can hold %zu at most", newTrackCount, MAX_TRACK_LIST);
      return;
    }

    INFO_MSG("Resizing metadata track list from %" PRIu32 " to %zu", trackList.getRCount(), newTrackCount);

    // Calculate _current_ size and copy current to a new memory block "orig"
    size_t pageSize = META_META_OFFSET + META_TRACK_OFFSET + META_META_RECORDSIZE + (trackList.getRCount() * META_TRACK_RECORDSIZE);
    Util::ResizeablePointer orig;
    orig.allocate(pageSize);
    if (!orig.rsize()){
      FAIL_MSG("Failed to re-allocate memory for main stream metadata");
      return;
    }
    // Flag the current page for reload before copying it: a write another process makes to it
    // that the copy misses sees the flag afterwards, and is repeated on the replacement (see
    // setSharedInt).
    stream.setReload();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    memcpy(orig, isMemBuf ? streamMemBuf : streamPage.mapped, pageSize);

    // Calculate _new_ size
    size_t newPageSize = META_META_OFFSET + META_TRACK_OFFSET + META_META_RECORDSIZE + (newTrackCount * META_TRACK_RECORDSIZE);

    // Free/delete old storage, allocate new storage
    if (isMemBuf){
      free(streamMemBuf);
      streamMemBuf = (char *)calloc(1, newPageSize);
      if (!streamMemBuf){
        stream = Util::RelAccX();
        trackList = Util::RelAccX();
        FAIL_MSG("Failed to re-allocate memory for main metadata: %s", strerror(errno));
        return;
      }
      stream = Util::RelAccX(streamMemBuf, false);
    }else{
      streamPage.master = true;
      std::string pageName = streamPage.name;
      streamPage.init(pageName, newPageSize, true);
      replacementGivenUp = false;
      if (!streamPage.mapped){
        FAIL_MSG("Failed to re-allocate shared memory for main metadata: %s", strerror(errno));
        return;
      }
      streamPage.master = false;
      stream = Util::RelAccX(streamPage.mapped, false);
    }

    // Initialize new storage with new track count
    bool wasMaster = isMaster;
    isMaster = true;
    streamInit(newTrackCount);
    isMaster = wasMaster;

    // Copy over data from the "orig" copy we made earlier
    Util::RelAccX origStream(orig, false);
    if (origStream.isReady()){
      // Copy base stream properties
      stream.setInt("vod", origStream.getInt("vod"));
      stream.setInt("live", origStream.getInt("live"));
      stream.setString("source", origStream.getPointer("source"));
      stream.setInt("maxkeepaway", origStream.getInt("maxkeepaway"));
      stream.setInt("bufferwindow", origStream.getInt("bufferwindow"));
      stream.setInt("bootmsoffset", origStream.getInt("bootmsoffset"));
      stream.setInt("utcoffset", origStream.getInt("utcoffset"));
      stream.setInt("utcsource", origStream.getInt("utcsource"));
      stream.setInt("minfragduration", origStream.getInt("minfragduration"));
      // Copy tracks
      Util::RelAccX origTracks(origStream.getPointer("tracks"), false);
      if (origTracks.isReady()){trackList.flowFrom(origTracks);}
    }

    updateFieldDataReferences();

    // Set ready so that access is now allowed
    stream.setReady();
    trackList.setReady();
  }

  /// Reads the "tracks" field from the "stream" child object, populating the "tracks" variable.
  /// Does not clear "tracks" beforehand, so it may contain stale information afterwards if it was
  /// already populated.
  void Meta::refresh(){
    if (!stream.isReady() || !stream.getPointer(streamTracksField)){
      INFO_MSG("No track pointer, not refreshing.");
      return;
    }
    trackList = Util::RelAccX(stream.getPointer(streamTracksField), false);
    preloadTrackFields();
    for (size_t i = 0; i < trackList.getPresent(); i++){
      // This process's own tracks stay loaded before they are valid (a delayed track waits for its
      // init), so a reload while it describes them does not drop them.
      if (trackList.getInt(trackValidField, i) == 0 && trackList.getInt(trackPidField, i) != (uint64_t)getpid()) {
        continue;
      }
      if (tracks.count(i)){continue;}
      IPC::sharedPage &p = tM[i];
      p.init(trackList.getPointer(trackPageField, i), SHM_STREAM_TRACK_LEN, false, false);
      // The page can be missing while its writer replaces it; the track is left
      // unloaded and the next reloadReplacedPagesIfNeeded call loads it.
      if (!p.mapped) {
        tM.erase(i);
        continue;
      }

      Track &t = tracks[i];
      t.track = Util::RelAccX(p.mapped, true);

      t.trackIdField = t.track.getFieldData("id");
      t.trackTypeField = t.track.getFieldData("type");
      t.trackCodecField = t.track.getFieldData("codec");
      t.trackFirstmsField = t.track.getFieldData("firstms");
      t.trackLastmsField = t.track.getFieldData("lastms");
      t.trackNowmsField = t.track.getFieldData("nowms");
      // If there is no nowMs field, fall back to the lastMs field instead ( = old behaviour).
      if (!t.trackNowmsField){t.trackNowmsField = t.trackLastmsField;}
      t.trackBpsField = t.track.getFieldData("bps");
      t.trackMaxbpsField = t.track.getFieldData("maxbps");
      t.trackLangField = t.track.getFieldData("lang");
      t.trackInitField = t.track.getFieldData("init");
      t.trackRateField = t.track.getFieldData("rate");
      t.trackSizeField = t.track.getFieldData("size");
      t.trackChannelsField = t.track.getFieldData("channels");
      t.trackWidthField = t.track.getFieldData("width");
      t.trackHeightField = t.track.getFieldData("height");
      t.trackFpksField = t.track.getFieldData("fpks");
      t.trackEfpksField = t.track.getFieldData("efpks");
      t.trackMissedFragsField = t.track.getFieldData("missedFrags");
      t.trackRotationField = t.track.getFieldData("rotation");
      t.trackMirrorField = t.track.getFieldData("mirror");
      t.trackCodecDelayField = t.track.getFieldData("codecdelay");

      if (t.track.hasField("frames")){
        t.parts = Util::RelAccX();
        t.keys = Util::RelAccX();
        t.fragments = Util::RelAccX();
        t.pages = Util::RelAccX();
        t.frames = Util::RelAccX(t.track.getPointer("frames"), true);

        t.framesTimeField = t.frames.getFieldData("time");
        t.framesDataField = t.frames.getFieldData("data");
      }else{
        t.frames = Util::RelAccX();
        t.parts = Util::RelAccX(t.track.getPointer("parts"), true);
        t.keys = Util::RelAccX(t.track.getPointer("keys"), true);
        t.fragments = Util::RelAccX(t.track.getPointer("fragments"), true);
        t.pages = Util::RelAccX(t.track.getPointer("pages"), true);

        t.partSizeField = t.parts.getFieldData("size");
        t.partDurationField = t.parts.getFieldData("duration");
        t.partOffsetField = t.parts.getFieldData("offset");

        t.keyFirstPartField = t.keys.getFieldData("firstpart");
        t.keyBposField = t.keys.getFieldData("bpos");
        t.keyDurationField = t.keys.getFieldData("duration");
        t.keyNumberField = t.keys.getFieldData("number");
        t.keyPartsField = t.keys.getFieldData("parts");
        t.keyTimeField = t.keys.getFieldData("time");
        t.keySizeField = t.keys.getFieldData("size");

        t.fragmentDurationField = t.fragments.getFieldData("duration");
        t.fragmentKeysField = t.fragments.getFieldData("keys");
        t.fragmentFirstKeyField = t.fragments.getFieldData("firstkey");
        t.fragmentSizeField = t.fragments.getFieldData("size");

        t.pageAvailField = t.pages.getFieldData("avail");
        t.pageFirstKeyField = t.pages.getFieldData("firstkey");
        t.pageFirstTimeField = t.pages.getFieldData("firsttime");
      }
    }
  }

  /// Reloads shared memory pages that are marked as needing an update, if any
  /// Returns true if a reload happened
  bool Meta::reloadReplacedPagesIfNeeded(){
    if (isMemBuf){return false;}//Only for shm-backed metadata
    if (!stream.isReady() || !stream.getPointer(streamTracksField)){
      INFO_MSG("No track pointer, not refreshing.");
      return false;
    }
    char pageName[NAME_BUFFER_SIZE];

    if (stream.isReload() || stream.isExit()){
      INFO_MSG("Reloading entire metadata");
      // An exiting stream page is followed by the next generation's, with its own process outputs.
      const bool nextGeneration = stream.isExit();
      streamPage.close();
      replacementGivenUp = false;
      snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_META, streamName.c_str());
      streamPage.init(pageName, 0, false, true);
      if (!streamPage.mapped){
        INFO_MSG("Page %s not found", pageName);
        stream = Util::RelAccX();
        trackList = Util::RelAccX();
        return true;
      }
      stream = Util::RelAccX(streamPage.mapped, true);
      if (nextGeneration || !processOutputs.isReady()) { openProcessOutputs(false); }
      tM.clear();
      if (trackInvalidateCallback) {
        for (auto & t : tracks) { trackInvalidateCallback(t.first); }
      }
      tracks.clear();
      updateFieldDataReferences();
      refresh();
      return true;
    }

    bool ret = false;
    for (size_t i = 0; i < trackList.getPresent(); i++){
      if (trackList.getInt(trackValidField, i) == 0){continue;}
      std::map<size_t, Track>::iterator trIt = tracks.find(i);
      bool always_load = (trIt == tracks.end());
      if (always_load || trIt->second.track.isReload()) {
        if (always_load){
          VERYHIGH_MSG("Loading track: %s", trackList.getPointer(trackPageField, i));
        }else{
          VERYHIGH_MSG("Reloading track: %s", trackList.getPointer(trackPageField, i));
        }
        // A writer resizing a track unlinks the old page before it creates the
        // replacement under the same name. The replacement is opened first; while
        // it does not exist yet the old mapping stays in place, complete as of the
        // resize and still flagged for reload, so the track stays loaded and the
        // next call retries.
        std::map<size_t, IPC::sharedPage>::iterator oldPage = tM.find(i);
        const bool haveOldPage = !always_load && oldPage != tM.end() && oldPage->second.mapped;
        IPC::sharedPage fresh;
        fresh.init(trackList.getPointer(trackPageField, i), SHM_STREAM_TRACK_LEN, false, false);
        if (!fresh.mapped) {
          if (haveOldPage) {
            HIGH_MSG("Replacement page %s not available yet, keeping the current one", trackList.getPointer(trackPageField, i));
            continue;
          }
          WARN_MSG("Failed to load page %s, retrying later", trackList.getPointer(trackPageField, i));
          ret = true;
          if (trackInvalidateCallback) { trackInvalidateCallback(i); }
          tM.erase(i);
          tracks.erase(i);
          continue;
        }
        ret = true;
        if (trackInvalidateCallback) { trackInvalidateCallback(i); }
        Track & t = tracks[i];
        IPC::sharedPage & p = tM[i];
        p.close();
        p.swap(fresh);

        t.track = Util::RelAccX(p.mapped, true);

        t.trackIdField = t.track.getFieldData("id");
        t.trackTypeField = t.track.getFieldData("type");
        t.trackCodecField = t.track.getFieldData("codec");
        t.trackFirstmsField = t.track.getFieldData("firstms");
        t.trackLastmsField = t.track.getFieldData("lastms");
        t.trackNowmsField = t.track.getFieldData("nowms");
        // If there is no nowMs field, fall back to the lastMs field instead ( = old behaviour).
        if (!t.trackNowmsField){t.trackNowmsField = t.trackLastmsField;}
        t.trackBpsField = t.track.getFieldData("bps");
        t.trackMaxbpsField = t.track.getFieldData("maxbps");
        t.trackLangField = t.track.getFieldData("lang");
        t.trackInitField = t.track.getFieldData("init");
        t.trackRateField = t.track.getFieldData("rate");
        t.trackSizeField = t.track.getFieldData("size");
        t.trackChannelsField = t.track.getFieldData("channels");
        t.trackWidthField = t.track.getFieldData("width");
        t.trackHeightField = t.track.getFieldData("height");
        t.trackFpksField = t.track.getFieldData("fpks");
        t.trackEfpksField = t.track.getFieldData("efpks");
        t.trackMissedFragsField = t.track.getFieldData("missedFrags");
        t.trackRotationField = t.track.getFieldData("rotation");
        t.trackMirrorField = t.track.getFieldData("mirror");
        t.trackCodecDelayField = t.track.getFieldData("codecdelay");

        if (t.track.hasField("frames")){
          t.parts = Util::RelAccX();
          t.keys = Util::RelAccX();
          t.fragments = Util::RelAccX();
          t.pages = Util::RelAccX();
          t.frames = Util::RelAccX(t.track.getPointer("frames"), true);

          t.framesTimeField = t.frames.getFieldData("time");
          t.framesDataField = t.frames.getFieldData("data");
        }else{
          t.frames = Util::RelAccX();
          t.parts = Util::RelAccX(t.track.getPointer("parts"), true);
          t.keys = Util::RelAccX(t.track.getPointer("keys"), true);
          t.fragments = Util::RelAccX(t.track.getPointer("fragments"), true);
          t.pages = Util::RelAccX(t.track.getPointer("pages"), true);

          t.partSizeField = t.parts.getFieldData("size");
          t.partDurationField = t.parts.getFieldData("duration");
          t.partOffsetField = t.parts.getFieldData("offset");

          t.keyFirstPartField = t.keys.getFieldData("firstpart");
          t.keyBposField = t.keys.getFieldData("bpos");
          t.keyDurationField = t.keys.getFieldData("duration");
          t.keyNumberField = t.keys.getFieldData("number");
          t.keyPartsField = t.keys.getFieldData("parts");
          t.keyTimeField = t.keys.getFieldData("time");
          t.keySizeField = t.keys.getFieldData("size");

          t.fragmentDurationField = t.fragments.getFieldData("duration");
          t.fragmentKeysField = t.fragments.getFieldData("keys");
          t.fragmentFirstKeyField = t.fragments.getFieldData("firstkey");
          t.fragmentSizeField = t.fragments.getFieldData("size");

          t.pageAvailField = t.pages.getFieldData("avail");
          t.pageFirstKeyField = t.pages.getFieldData("firstkey");
          t.pageFirstTimeField = t.pages.getFieldData("firsttime");
        }
      }
    }
    return ret;
  }

  /// Switches to the page that replaced the stream page when that page is flagged for reload and
  /// the stream is not exiting. Unlike reloadReplacedPagesIfNeeded it neither waits for the
  /// replacement nor reloads the tracks (whose pages a grown list does not change): the
  /// replacement is used once it is complete (ready and not itself replaced), until then the
  /// current page stays. Returns whether it switched.
  bool Meta::switchToReplacedStreamPage() {
    if (isMemBuf || !stream.isReady() || !stream.isReload() || stream.isExit()) { return false; }
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_META, streamName.c_str());
    IPC::sharedPage fresh(pageName, 0, false, false);
    if (!fresh.mapped) { return false; }
    Util::RelAccX freshStream(fresh.mapped, false);
    if (!freshStream.isReady() || freshStream.isReload() || freshStream.isExit()) { return false; }
    // The replaced page ends up in fresh, which closes it.
    streamPage.swap(fresh);
    replacementGivenUp = false;
    stream = Util::RelAccX(streamPage.mapped, false);
    streamTracksField = stream.getFieldData("tracks");
    updateFieldDataReferences();
    trackList = Util::RelAccX(stream.getPointer(streamTracksField), false);
    preloadTrackFields();
    return true;
  }

  /// Switches to the replacement of the stream page flagged for reload for a write to repeat
  /// there, waiting for it up to a second. The replacement is normally complete within
  /// microseconds; one that does not come (its writer died while growing the list) delays one
  /// write by a second, after which writes stay on the current page without waiting.
  bool Meta::switchForWrite() {
    if (replacementGivenUp) { return false; }
    const uint64_t until = Util::bootMS() + 1000;
    while (!switchToReplacedStreamPage()) {
      if (!stream.isReload() || stream.isExit()) { return false; }
      if (Util::bootMS() >= until) {
        WARN_MSG("No replacement for the metadata page of %s appeared within a second", streamName.c_str());
        replacementGivenUp = true;
        return false;
      }
      Util::sleep(1);
    }
    return true;
  }

  namespace {
    std::string fieldString(const Util::RelAccX & page, const Util::RelAccXFieldData & field, size_t recordNo) {
      const char *val = page.getPointer(field, recordNo);
      return val ? std::string(val, strnlen(val, field.size)) : "";
    }
  } // namespace

  /// Writes an integer field of the shared stream page (page is stream or trackList) so that the
  /// write survives another process growing the track list, which flags the page for reload before
  /// it copies it: a write the copy missed sees the flag after it, and is repeated on the
  /// replacement. The replacement holds the value from before this write when the copy missed it,
  /// this write's value when it did not, and any other value only when another process wrote the
  /// field on the replacement since: that newer write is kept.
  void Meta::setSharedInt(Util::RelAccX Meta::*page, Util::RelAccXFieldData Meta::*field, size_t recordNo, uint64_t val) {
    const uint64_t before = (this->*page).getInt(this->*field, recordNo);
    (this->*page).setInt(this->*field, val, recordNo);
    if (isMemBuf) { return; }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (stream.isReload() && !stream.isExit() && switchForWrite()) {
      if ((this->*page).getInt(this->*field, recordNo) != before) { return; }
      (this->*page).setInt(this->*field, val, recordNo);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
  }

  /// Writes a string field of the shared stream page like setSharedInt.
  void Meta::setSharedString(Util::RelAccX Meta::*page, Util::RelAccXFieldData Meta::*field, size_t recordNo,
                             const std::string & val) {
    const std::string before = fieldString(this->*page, this->*field, recordNo);
    (this->*page).setString(this->*field, val, recordNo);
    if (isMemBuf) { return; }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (stream.isReload() && !stream.isExit() && switchForWrite()) {
      if (fieldString(this->*page, this->*field, recordNo) != before) { return; }
      (this->*page).setString(this->*field, val, recordNo);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
  }

  /// Merges in track information from a given DTSC::Meta object, optionally deleting missing tracks
  /// and optionally making hard copies of the original data.
  void Meta::merge(const DTSC::Meta &M, bool deleteTracks, bool copyData){
    std::set<size_t> editedTracks;
    std::set<size_t> newTracks = M.getValidTracks();
    // Detect new tracks
    for (std::set<size_t>::iterator it = newTracks.begin(); it != newTracks.end(); it++){
      if (trackIDToIndex(M.getID(*it), getpid()) == INVALID_TRACK_ID){editedTracks.insert(*it);}
    }
    for (std::set<size_t>::iterator it = editedTracks.begin(); it != editedTracks.end(); it++){
      size_t fragCount = DEFAULT_FRAGMENT_COUNT;
      size_t keyCount = DEFAULT_KEY_COUNT;
      size_t partCount = DEFAULT_PART_COUNT;
      size_t pageCount = DEFAULT_PAGE_COUNT;
      if (copyData){
        fragCount = M.tracks.at(*it).fragments.getRCount();
        keyCount = M.tracks.at(*it).keys.getRCount();
        partCount = M.tracks.at(*it).parts.getRCount();
        pageCount = M.tracks.at(*it).pages.getRCount();
      }

      size_t newIdx = INVALID_TRACK_ID;
      std::string codec = M.getCodec(*it);
      const size_t staticSize = rawTrackFrameSize(codec, M.getWidth(*it), M.getHeight(*it));
      const bool copyTrack = copyData && !staticSize;
      if (staticSize) {
        newIdx = addTrack(0, 0, 0, 0, true, staticSize);
      } else {
        newIdx = addTrack(fragCount, keyCount, partCount, pageCount);
      }
      if (newIdx == INVALID_TRACK_ID) {
        FAIL_MSG("Could not add %s track %zu while merging tracks", codec.c_str(), M.getID(*it));
        continue;
      }
      setInit(newIdx, M.getInit(*it));
      setID(newIdx, M.getID(*it));
      setChannels(newIdx, M.getChannels(*it));
      setRate(newIdx, M.getRate(*it));
      setCodecDelay(newIdx, M.getCodecDelay(*it));
      setWidth(newIdx, M.getWidth(*it));
      setRotation(newIdx, M.getRotation(*it));
      setMirror(newIdx, M.getMirror(*it));
      setHeight(newIdx, M.getHeight(*it));
      setSize(newIdx, M.getSize(*it));
      setType(newIdx, M.getType(*it));
      setCodec(newIdx, M.getCodec(*it));
      setLang(newIdx, M.getLang(*it));
      if (copyTrack) {
        setFirstms(newIdx, M.getFirstms(*it));
        setLastms(newIdx, M.getLastms(*it));
      }else{
        setFirstms(newIdx, 0);
        setLastms(newIdx, 0);
      }
      setBps(newIdx, M.getBps(*it));
      setMaxBps(newIdx, M.getMaxBps(*it));
      setFpks(newIdx, M.getFpks(*it));
      setEfpks(newIdx, M.getEfpks(*it));
      setMissedFragments(newIdx, M.getMissedFragments(*it));
      setMinKeepAway(newIdx, M.getMinKeepAway(*it));
      if (M.getSourceTrack(*it) != INVALID_TRACK_ID) {
        setSourceTrack(newIdx, trackIDToIndex(M.getID(M.getSourceTrack(*it)), getpid()));
      } else {
        setSourceTrack(newIdx, INVALID_TRACK_ID);
      }
      setEncryption(newIdx, M.getEncryption(*it));
      setPlayReady(newIdx, M.getPlayReady(*it));
      setWidevine(newIdx, M.getWidevine(*it));
      setIvec(newIdx, M.getIvec(*it));
      if (copyTrack) { tracks[newIdx].track.flowFrom(M.tracks.at(*it).track); }
    }

    if (deleteTracks){
      editedTracks.clear();
      std::set<size_t> validTracks = getValidTracks();
      for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
        if (M.trackIDToIndex(getID(*it), getpid()) == INVALID_TRACK_ID){
          editedTracks.insert(*it);
        }
      }
      for (std::set<size_t>::iterator it = editedTracks.begin(); it != editedTracks.end(); it++){
        removeTrack(*it);
      }
    }
  }

  /// Evaluates to true if this is a shared-memory-backed object, correctly mapped, with a non-exit
  /// state on the "stream" RelAccX page.
  Meta::operator bool() const{return !isMemBuf && streamPage.mapped && !stream.isExit();}

  /// Intended to be used for encryption. Not currently called anywhere.
  size_t Meta::addCopy(size_t sourceTrack){
    if (isMemBuf){
      WARN_MSG("Unsupported operation for in-memory streams");
      return INVALID_TRACK_ID;
    }
    TrackListLock lock(*this);
    if (!lock.held()) { return INVALID_TRACK_ID; }
    if (trackList.getPresent() >= trackList.getRCount()) { resizeTrackList(trackList.getPresent() * 2); }
    size_t tNumber = trackList.getPresent();

    Track &t = tracks[tNumber];

    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_TM, streamName.c_str(), getpid(), tNumber);
    INFO_MSG("Allocating page %s", pageName);
    tM[tNumber].init(pageName, tM[sourceTrack].len, true);
    tM[tNumber].master = false;

    memcpy(tM[tNumber].mapped, tM[sourceTrack].mapped, tM[sourceTrack].len);
    t.track = Util::RelAccX(tM[tNumber].mapped, true);

    t.parts = Util::RelAccX(t.track.getPointer("parts"), true);
    t.keys = Util::RelAccX(t.track.getPointer("keys"), true);
    t.fragments = Util::RelAccX(t.track.getPointer("fragments"), true);
    t.pages = Util::RelAccX(t.track.getPointer("pages"), true);

    trackList.setString(trackPageField, pageName, tNumber);
    trackList.setInt(trackPidField, getpid(), tNumber);
    trackList.setInt(trackSourceTidField, sourceTrack, tNumber);
    trackList.addRecords(1);
    validateTrack(tNumber);
    return tNumber;
  }

  /// Resizes a given track to be able to hold the given amount of fragments, keys, parts and pages.
  /// Currently called exclusively from Meta::update(), to resize the internal structures.
  void Meta::resizeTrack(size_t source, size_t fragCount, size_t keyCount, size_t partCount, size_t pageCount, const char * reason, size_t frameSize){
    if (trackInvalidateCallback) { trackInvalidateCallback(source); }
    size_t pageSize = (isMemBuf ? sizeMemBuf[source] : tM[source].len);
    if (!frameSize) {
      fragCount = std::max<size_t>(fragCount, 1);
      keyCount = std::max<size_t>(keyCount, 1);
      partCount = std::max<size_t>(partCount, 1);
      pageCount = std::max<size_t>(pageCount, 1);
    }
    const size_t newPageSize = trackPageSize(fragCount, keyCount, partCount, pageCount, frameSize);
    if (!newPageSize) {
      FAIL_MSG("Not resizing track %zu (reason: %s): its page would be too large", source, reason);
      return;
    }

    char *orig = (char *)malloc(pageSize);
    if (!orig){
      FAIL_MSG("Failed to re-allocate memory for track %zu: %s", source, strerror(errno));
      return;
    }
    memcpy(orig, (isMemBuf ? tMemBuf[source] : tM[source].mapped), pageSize);

    Track &t = tracks[source];
    t.track.setReload();

    if (isMemBuf){
      char *newMem = (char *)calloc(1, newPageSize);
      if (!newMem) {
        // The track keeps its current page, which wraps around when full.
        FAIL_MSG("Failed to re-allocate memory for track %zu: %s", source, strerror(errno));
        free(orig);
        return;
      }
      free(tMemBuf[source]);
      tMemBuf[source] = newMem;
      sizeMemBuf[source] = newPageSize;
      t.track = Util::RelAccX(tMemBuf[source], false);
    }else{
      tM[source].master = true;
      tM[source].init(trackList.getPointer(trackPageField, source), newPageSize, true);
      if (!tM[source].mapped){
        FAIL_MSG("Failed to re-allocate shared memory for track %zu: %s", source, strerror(errno));
        // The old page is unmapped: nothing may point into it anymore.
        t.track = t.parts = t.keys = t.fragments = t.pages = t.frames = Util::RelAccX();
        free(orig);
        return;
      }
      tM[source].master = false;

      t.track = Util::RelAccX(tM[source].mapped, false);
    }
    initializeTrack(t, fragCount, keyCount, partCount, pageCount, frameSize);

    Util::RelAccX origAccess(orig);
    t.track.setInt(t.trackIdField, origAccess.getInt("id"));
    t.track.setString(t.trackTypeField, origAccess.getPointer("type"));
    t.track.setString(t.trackCodecField, origAccess.getPointer("codec"));
    t.track.setInt(t.trackFirstmsField, origAccess.getInt("firstms"));
    t.track.setInt(t.trackLastmsField, origAccess.getInt("lastms"));
    if (origAccess.hasField("nowms")){
      t.track.setInt(t.trackNowmsField, origAccess.getInt("nowms"));
    }else{
      t.track.setInt(t.trackNowmsField, origAccess.getInt("lastms"));
    }
    t.track.setInt(t.trackBpsField, origAccess.getInt("bps"));
    t.track.setInt(t.trackMaxbpsField, origAccess.getInt("maxbps"));
    t.track.setString(t.trackLangField, origAccess.getPointer("lang"));
    memcpy(t.track.getPointer(t.trackInitField), origAccess.getPointer("init"),
           std::min(t.trackInitField.size, origAccess.getFieldData("init").size));
    t.track.setInt(t.trackRateField, origAccess.getInt("rate"));
    t.track.setInt(t.trackSizeField, origAccess.getInt("size"));
    t.track.setInt(t.trackChannelsField, origAccess.getInt("channels"));
    t.track.setInt(t.trackWidthField, origAccess.getInt("width"));
    t.track.setInt(t.trackHeightField, origAccess.getInt("height"));
    t.track.setInt(t.trackFpksField, origAccess.getInt("fpks"));
    t.track.setInt(t.trackEfpksField, origAccess.getInt("efpks"));
    t.track.setInt(t.trackMissedFragsField, origAccess.getInt("missedFrags"));
    if (origAccess.hasField("rotation")) { t.track.setInt(t.trackRotationField, origAccess.getInt("rotation")); }
    if (origAccess.hasField("mirror")) { t.track.setInt(t.trackMirrorField, origAccess.getInt("mirror")); }
    if (origAccess.hasField("codecdelay")) { t.track.setInt(t.trackCodecDelayField, origAccess.getInt("codecdelay")); }

    if (frameSize){
      Util::RelAccX origFrames(origAccess.getPointer("frames"));

      MEDIUM_MSG("Track %zu resizing (reason: %s): frameSize %zu -> %zu", source, reason,
               (size_t)origFrames.getFieldData("data").size, frameSize);

      t.frames.setEndPos(origFrames.getEndPos());
      t.frames.setStartPos(origFrames.getStartPos());
      t.frames.setDeleted(origFrames.getDeleted());
      t.frames.setPresent(origFrames.getPresent());

      Util::FieldAccX origFramesTimeAccX = origFrames.getFieldAccX("time");
      Util::FieldAccX origFramesDataAccX = origFrames.getFieldAccX("data");

      Util::FieldAccX framesTimeAccX = t.frames.getFieldAccX("time");
      Util::FieldAccX framesDataAccX = t.frames.getFieldAccX("data");

      size_t firstPage = origFrames.getStartPos();
      size_t endPage = origFrames.getEndPos();
      size_t minData = origFrames.getFieldData("data").size;
      if (minData > frameSize){minData = frameSize;}
      for (size_t i = firstPage; i < endPage; i++){
        framesTimeAccX.set(origFramesTimeAccX.uint(i), i);
        memcpy((void*)framesDataAccX.ptr(i), origFramesDataAccX.ptr(i), minData);
      }
    }else{
      Util::RelAccX origFragments(origAccess.getPointer("fragments"));
      Util::RelAccX origKeys(origAccess.getPointer("keys"));
      Util::RelAccX origParts(origAccess.getPointer("parts"));
      Util::RelAccX origPages(origAccess.getPointer("pages"));

      MEDIUM_MSG("Track %zu resizing (reason: %s): frags %" PRIu32 "->%zu, keys %" PRIu32 "->%zu, parts %" PRIu32 "->%zu, pages %" PRIu32 "->%zu",
               source, reason,
               origFragments.getRCount(), fragCount,
               origKeys.getRCount(), keyCount,
               origParts.getRCount(), partCount,
               origPages.getRCount(), pageCount);

      t.parts.setEndPos(origParts.getEndPos());
      t.parts.setStartPos(origParts.getStartPos());
      t.parts.setDeleted(origParts.getDeleted());
      t.parts.setPresent(origParts.getPresent());

      Util::FieldAccX origPartSizeAccX = origParts.getFieldAccX("size");
      Util::FieldAccX origPartDurationAccX = origParts.getFieldAccX("duration");
      Util::FieldAccX origPartOffsetAccX = origParts.getFieldAccX("offset");

      Util::FieldAccX partSizeAccX = t.parts.getFieldAccX("size");
      Util::FieldAccX partDurationAccX = t.parts.getFieldAccX("duration");
      Util::FieldAccX partOffsetAccX = t.parts.getFieldAccX("offset");

      size_t firstPart = origParts.getStartPos();
      size_t endPart = origParts.getEndPos();
      for (size_t i = firstPart; i < endPart; i++){
        partSizeAccX.set(origPartSizeAccX.uint(i), i);
        partDurationAccX.set(origPartDurationAccX.uint(i), i);
        partOffsetAccX.set(origPartOffsetAccX.uint(i), i);
      }

      t.keys.setEndPos(origKeys.getEndPos());
      t.keys.setStartPos(origKeys.getStartPos());
      t.keys.setDeleted(origKeys.getDeleted());
      t.keys.setPresent(origKeys.getPresent());

      Util::FieldAccX origKeyFirstpartAccX = origKeys.getFieldAccX("firstpart");
      Util::FieldAccX origKeyBposAccX = origKeys.getFieldAccX("bpos");
      Util::FieldAccX origKeyDurationAccX = origKeys.getFieldAccX("duration");
      Util::FieldAccX origKeyNumberAccX = origKeys.getFieldAccX("number");
      Util::FieldAccX origKeyPartsAccX = origKeys.getFieldAccX("parts");
      Util::FieldAccX origKeyTimeAccX = origKeys.getFieldAccX("time");
      Util::FieldAccX origKeySizeAccX = origKeys.getFieldAccX("size");

      Util::FieldAccX keyFirstpartAccX = t.keys.getFieldAccX("firstpart");
      Util::FieldAccX keyBposAccX = t.keys.getFieldAccX("bpos");
      Util::FieldAccX keyDurationAccX = t.keys.getFieldAccX("duration");
      Util::FieldAccX keyNumberAccX = t.keys.getFieldAccX("number");
      Util::FieldAccX keyPartsAccX = t.keys.getFieldAccX("parts");
      Util::FieldAccX keyTimeAccX = t.keys.getFieldAccX("time");
      Util::FieldAccX keySizeAccX = t.keys.getFieldAccX("size");

      size_t firstKey = origKeys.getStartPos();
      size_t endKey = origKeys.getEndPos();
      for (size_t i = firstKey; i < endKey; i++){
        keyFirstpartAccX.set(origKeyFirstpartAccX.uint(i), i);
        keyBposAccX.set(origKeyBposAccX.uint(i), i);
        keyDurationAccX.set(origKeyDurationAccX.uint(i), i);
        keyNumberAccX.set(origKeyNumberAccX.uint(i), i);
        keyPartsAccX.set(origKeyPartsAccX.uint(i), i);
        keyTimeAccX.set(origKeyTimeAccX.uint(i), i);
        keySizeAccX.set(origKeySizeAccX.uint(i), i);
      }

      t.fragments.setEndPos(origFragments.getEndPos());
      t.fragments.setStartPos(origFragments.getStartPos());
      t.fragments.setDeleted(origFragments.getDeleted());
      t.fragments.setPresent(origFragments.getPresent());

      Util::FieldAccX origFragmentDurationAccX = origFragments.getFieldAccX("duration");
      Util::FieldAccX origFragmentKeysAccX = origFragments.getFieldAccX("keys");
      Util::FieldAccX origFragmentFirstkeyAccX = origFragments.getFieldAccX("firstkey");
      Util::FieldAccX origFragmentSizeAccX = origFragments.getFieldAccX("size");

      Util::FieldAccX fragmentDurationAccX = t.fragments.getFieldAccX("duration");
      Util::FieldAccX fragmentKeysAccX = t.fragments.getFieldAccX("keys");
      Util::FieldAccX fragmentFirstkeyAccX = t.fragments.getFieldAccX("firstkey");
      Util::FieldAccX fragmentSizeAccX = t.fragments.getFieldAccX("size");

      size_t firstFragment = origFragments.getStartPos();
      size_t endFragment = origFragments.getEndPos();
      for (size_t i = firstFragment; i < endFragment; i++){
        fragmentDurationAccX.set(origFragmentDurationAccX.uint(i), i);
        fragmentKeysAccX.set(origFragmentKeysAccX.uint(i), i);
        fragmentFirstkeyAccX.set(origFragmentFirstkeyAccX.uint(i), i);
        fragmentSizeAccX.set(origFragmentSizeAccX.uint(i), i);
      }

      t.pages.setEndPos(origPages.getEndPos());
      t.pages.setStartPos(origPages.getStartPos());
      t.pages.setDeleted(origPages.getDeleted());
      t.pages.setPresent(origPages.getPresent());

      Util::FieldAccX origPageFirstkeyAccX = origPages.getFieldAccX("firstkey");
      Util::FieldAccX origPageKeycountAccX = origPages.getFieldAccX("keycount");
      Util::FieldAccX origPagePartsAccX = origPages.getFieldAccX("parts");
      Util::FieldAccX origPageSizeAccX = origPages.getFieldAccX("size");
      Util::FieldAccX origPageAvailAccX = origPages.getFieldAccX("avail");
      Util::FieldAccX origPageFirsttimeAccX = origPages.getFieldAccX("firsttime");
      Util::FieldAccX origPageLastkeytimeAccX = origPages.getFieldAccX("lastkeytime");

      Util::FieldAccX pageFirstkeyAccX = t.pages.getFieldAccX("firstkey");
      Util::FieldAccX pageKeycountAccX = t.pages.getFieldAccX("keycount");
      Util::FieldAccX pagePartsAccX = t.pages.getFieldAccX("parts");
      Util::FieldAccX pageSizeAccX = t.pages.getFieldAccX("size");
      Util::FieldAccX pageAvailAccX = t.pages.getFieldAccX("avail");
      Util::FieldAccX pageFirsttimeAccX = t.pages.getFieldAccX("firsttime");
      Util::FieldAccX pageLastkeytimeAccX = t.pages.getFieldAccX("lastkeytime");

      size_t firstPage = origPages.getStartPos();
      size_t endPage = origPages.getEndPos();
      for (size_t i = firstPage; i < endPage; i++){
        pageFirstkeyAccX.set(origPageFirstkeyAccX.uint(i), i);
        pageKeycountAccX.set(origPageKeycountAccX.uint(i), i);
        pagePartsAccX.set(origPagePartsAccX.uint(i), i);
        pageSizeAccX.set(origPageSizeAccX.uint(i), i);
        pageAvailAccX.set(origPageAvailAccX.uint(i), i);
        pageFirsttimeAccX.set(origPageFirsttimeAccX.uint(i), i);
        pageLastkeytimeAccX.set(origPageLastkeytimeAccX.uint(i), i);
      }
    }
    t.track.setReady();

    free(orig);
  }

  size_t Meta::addDelayedTrack(size_t fragCount, size_t keyCount, size_t partCount, size_t pageCount){
    return addTrack(fragCount, keyCount, partCount, pageCount, false);
  }

  /// A track description in the form a track stores it. Meta::setInit derives the
  /// video size of H264 and HEVC from the init when none is given, stores H264
  /// Annex B init as avcC, and takes the rate and channels of AAC, Opus and FLAC
  /// from the init. Inputs that describe tracks from container headers give other
  /// values: FLV without onMetaData has no video size and fixed 44100 Hz stereo
  /// flags for AAC. Resuming compares, and creating stores, this form, so a
  /// publisher that reconnects with the same stream finds the track it left.
  static TrackMetadata storedTrackForm(const TrackMetadata & input) {
    TrackMetadata trk = input;
    if (!trk.init.size()) { return trk; }
    if (trk.codec == "H264") {
      const char *init = trk.init.data();
      size_t initLen = trk.init.size();
      bool annexB = initLen >= 3 && !init[0] && !init[1] && (init[2] == 1 || (initLen >= 4 && !init[2] && init[3] == 1));
      if (annexB) { trk.init = h264::initFromAnnexB(init, initLen); }
      h264::initData iData(trk.init);
      if (iData) {
        if (!trk.width || !trk.height) {
          trk.width = iData.width;
          trk.height = iData.height;
        }
        if (iData.fps >= 1 && !trk.fpks) { trk.fpks = iData.fps * 1000.0; }
      }
    }
    if (trk.codec == "HEVC") {
      h265::initData iData(trk.init);
      h265::metaInfo mInfo = iData.getMeta();
      if (!trk.width || !trk.height) {
        trk.width = mInfo.width;
        trk.height = mInfo.height;
      }
      if (mInfo.fps >= 1 && !trk.fpks) { trk.fpks = mInfo.fps * 1000.0; }
    }
    if (trk.codec == "AAC") {
      trk.rate = aac::AudSpecConf::rate(trk.init);
      trk.channels = aac::AudSpecConf::channels(trk.init);
    }
    if (trk.codec == "opus") {
      trk.rate = 48000;
      trk.size = 16;
      trk.channels = trk.init.size() >= 10 ? trk.init[9] : 2;
    }
    if (trk.codec == "FLAC") {
      trk.init = FLAC::fileHeaderInit(trk.init);
      const std::string info = FLAC::streamInfo(trk.init);
      if (info.size()) {
        trk.rate = Bit::btoh24(info.data() + 10) >> 4;
        trk.channels = ((info[12] & 0x0e) >> 1) + 1;
        trk.size = ((info[12] & 0x01) << 4) + ((info[13] & 0xf0) >> 4) + 1;
      }
    }
    return trk;
  }

  /// Why an unclaimed track cannot be resumed by the described track; empty when it can.
  std::string Meta::resumeMismatch(size_t T, const TrackMetadata & trkDta) const {
    if (getType(T) != trkDta.type) { return "type"; }
    if (getCodec(T) != trkDta.codec) { return "codec"; }
    if (getInit(T) != trkDta.init) { return "init"; }
    if (trkDta.type == "audio") {
      if (getRate(T) != trkDta.rate) {
        return "rate " + std::to_string(getRate(T)) + " != " + std::to_string(trkDta.rate);
      }
      if (getSize(T) != trkDta.size) {
        return "sample size " + std::to_string(getSize(T)) + " != " + std::to_string(trkDta.size);
      }
      if (getChannels(T) != trkDta.channels) {
        return "channels " + std::to_string(getChannels(T)) + " != " + std::to_string(trkDta.channels);
      }
    }
    // Frame rate may vary between sessions of one stream; the init and size decide.
    if (trkDta.type == "video") {
      if (getRotation(T) != trkDta.rotation) { return "rotation"; }
      if (getMirror(T) != trkDta.mirror) { return "mirror"; }
      if (getWidth(T) != trkDta.width) {
        return "width " + std::to_string(getWidth(T)) + " != " + std::to_string(trkDta.width);
      }
      if (getHeight(T) != trkDta.height) {
        return "height " + std::to_string(getHeight(T)) + " != " + std::to_string(trkDta.height);
      }
    }
    return "";
  }

  /// Why the track carrying an output key cannot continue as the described output of the same key;
  /// empty when it can. An empty init in the description means the producer does not know it yet
  /// (an encoder that only has it after its first packet), not that the output has none.
  std::string Meta::keyedResumeMismatch(size_t T, const TrackMetadata & trkDta) const {
    if (trkDta.init.size() || !getInit(T).size()) { return resumeMismatch(T, trkDta); }
    TrackMetadata withInit = trkDta;
    withInit.init = getInit(T);
    return resumeMismatch(T, storedTrackForm(withInit));
  }

  /// Lays out the process outputs page (see SHM_STREAM_POUT) in the given memory, which is
  /// PROCESS_OUTPUTS_PAGE_LEN bytes of zeroes.
  static void initProcessOutputs(char *mem) {
    Util::RelAccX outputs(mem, false);
    outputs.addField("outkey", RAX_128STRING);
    outputs.addField("resumeuntil", RAX_64UINT);
    outputs.setRCount(PROCESS_OUTPUT_TRACKS);
    outputs.addRecords(PROCESS_OUTPUT_TRACKS);
    outputs.setReady();
  }

  /// Creates (as the stream's master) or opens the stream's process outputs, by track index:
  /// the key of each process output and the time until which the buffer holds an unclaimed track
  /// for its producer or publisher to come back. They are kept outside the track list, on a page
  /// of fixed size that is never replaced, so no other process growing the list can lose a write
  /// to them, and the track list keeps the record layout of every version. A stream whose master
  /// made no such page (a version from before it) has no keys and holds no tracks.
  void Meta::openProcessOutputs(bool create) {
    processOutputs = Util::RelAccX();
    processOutputsPage.close();
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_POUT, streamName.c_str());
    if (create) {
      // A page left by a previous generation is replaced, not reused: a new page is all zeroes.
      processOutputsPage.init(pageName, 0, false, false);
      processOutputsPage.master = true;
      processOutputsPage.close();
      processOutputsPage.init(pageName, PROCESS_OUTPUTS_PAGE_LEN, true);
      processOutputsPage.master = false;
      if (processOutputsPage.mapped) { initProcessOutputs(processOutputsPage.mapped); }
    } else {
      processOutputsPage.init(pageName, 0, false, false);
    }
    if (!processOutputsPage.mapped) { return; }
    useProcessOutputs(processOutputsPage.mapped);
  }

  /// Uses the process outputs laid out in the given memory, when they are complete.
  void Meta::useProcessOutputs(char *mem) {
    processOutputs = Util::RelAccX(mem, false);
    if (!processOutputs.isReady()) {
      processOutputs = Util::RelAccX();
      return;
    }
    outputKeyField = processOutputs.getFieldData("outkey");
    resumeUntilField = processOutputs.getFieldData("resumeuntil");
  }

  /// Gives in-memory metadata its process outputs on first use; most never has any.
  void Meta::allocateMemBufProcessOutputs() {
    if (!isMemBuf || processOutputsMemBuf) { return; }
    processOutputsMemBuf = (char *)calloc(1, PROCESS_OUTPUTS_PAGE_LEN);
    if (!processOutputsMemBuf) { return; }
    initProcessOutputs(processOutputsMemBuf);
    useProcessOutputs(processOutputsMemBuf);
  }

  /// Whether the process outputs have a record for this track index.
  bool Meta::hasProcessOutput(size_t trackIdx) const {
    return processOutputs.isReady() && trackIdx < processOutputs.getRCount();
  }

  void Meta::setOutputKey(size_t trackIdx, const std::string & key) {
    if (key.size()) { allocateMemBufProcessOutputs(); }
    if (!hasProcessOutput(trackIdx)) {
      // Without the page at all the stream's master is of a version without output keys.
      if (key.size() && processOutputs.isReady()) {
        WARN_MSG("Track %zu has no room for its output key %s", trackIdx, key.c_str());
      }
      return;
    }
    processOutputs.setString(outputKeyField, key, trackIdx);
  }

  /// The output key of a process output track; empty for every other track.
  std::string Meta::getOutputKey(size_t trackIdx) const {
    if (!hasProcessOutput(trackIdx)) { return ""; }
    return fieldString(processOutputs, outputKeyField, trackIdx);
  }

  /// Sets until when (boot ms) the buffer keeps this unclaimed track for its producer or publisher
  /// to come back; 0 when it does not.
  void Meta::setResumeUntil(size_t trackIdx, uint64_t bootMs) {
    if (bootMs) { allocateMemBufProcessOutputs(); }
    if (!hasProcessOutput(trackIdx)) { return; }
    processOutputs.setInt(resumeUntilField, bootMs, trackIdx);
  }

  /// Until when (boot ms) the buffer keeps this unclaimed track for its producer or publisher to
  /// come back; 0 when it does not.
  uint64_t Meta::getResumeUntil(size_t trackIdx) const {
    if (!hasProcessOutput(trackIdx)) { return 0; }
    return processOutputs.getInt(resumeUntilField, trackIdx);
  }

  /// The newest valid track (under any validity mask) carrying the given output key.
  size_t Meta::findOutputKeyTrack(const std::string & key) const {
    size_t found = INVALID_TRACK_ID;
    if (key.empty()) { return found; }
    for (size_t i = trackList.getDeleted(); i < trackList.getEndPos(); ++i) {
      if (!trackList.getInt(trackValidField, i) || !tracks.count(i)) { continue; }
      if (getOutputKey(i) == key) { found = i; }
    }
    return found;
  }

  /// Registers a process output by its output key. The producer continues the track that carries
  /// its key when that track still describes the same output; a previous instance of the producer
  /// that still holds the claim gets five seconds to let go, a dead one loses it at once. A track
  /// whose description changed (another init or video size) is replaced: a new track gets the key
  /// and the old one is left unclaimed for the buffer to retire. No other track is ever taken.
  /// Warns when a process registers an output its declaration does not list (see declaredOutputs).
  static void checkDeclaredOutput(const TrackMetadata & trkDta) {
    if (!declaredOutputs.isArray()) { return; }
    jsonForEachConst (declaredOutputs, it) {
      if ((*it)["output"].asString() == trkDta.output && (*it)["type"].asString() == trkDta.type &&
          (*it)["codec"].asString() == trkDta.codec) {
        return;
      }
    }
    WARN_MSG("Registering output %s (%s %s), which this process did not declare for its configuration; it declared: %s",
             trkDta.output.c_str(), trkDta.type.c_str(), trkDta.codec.c_str(), declaredOutputs.toString().c_str());
  }

  size_t Meta::addOrResumeKeyedTrack(const TrackMetadata & trkDta, const std::string & key, size_t sourceTrack, bool delayed) {
    checkDeclaredOutput(trkDta);
    uint8_t oldMask = trackValidMask;
    trackValidMask = TRACK_VALID_ALL;
    reloadReplacedPagesIfNeeded();
    trackValidMask = oldMask;
    size_t T = findOutputKeyTrack(key);
    if (T != INVALID_TRACK_ID) {
      const uint64_t waitStart = Util::bootMS();
      while (isClaimed(T) && isClaimedBy(T) != (uint64_t)getpid()) {
        const pid_t owner = (pid_t)isClaimedBy(T);
        if (kill(owner, 0) && errno == ESRCH) {
          INFO_MSG("Track %zu (output %s) is claimed by PID %d, which is gone; taking it over", T, key.c_str(), (int)owner);
          breakClaim(T);
          break;
        }
        if (Util::bootMS() - waitStart > 5000) { break; }
        Util::sleep(100);
      }
      if (isClaimed(T) && isClaimedBy(T) != (uint64_t)getpid()) {
        WARN_MSG("Track %zu (output %s) is still claimed by PID %" PRIu64 "; registering this output as a new track", T,
                 key.c_str(), isClaimedBy(T));
      } else {
        const std::string mismatch = keyedResumeMismatch(T, trkDta);
        if (mismatch.empty()) {
          if (isClaimedBy(T) == (uint64_t)getpid() || claimTrack(T, false)) {
            INFO_MSG("Resuming track %zu (output %s): %s %s", T, key.c_str(), trkDta.codec.c_str(), trkDta.type.c_str());
            if (trkDta.type == "video" && trkDta.fpks) { setFpks(T, trkDta.fpks); }
            if (trkDta.id) { setID(T, trkDta.id); }
            if (sourceTrack != INVALID_TRACK_ID) { setSourceTrack(T, sourceTrack); }
            if (!delayed) { markUpdated(T); }
            return T;
          }
          WARN_MSG("Could not claim track %zu (output %s); registering this output as a new track", T, key.c_str());
        } else {
          WARN_MSG("Replacing track %zu (output %s): %s mismatch", T, key.c_str(), mismatch.c_str());
        }
      }
    }
    if (T == INVALID_TRACK_ID) {
      // The buffer reserved this output's track index before the producer ran.
      const size_t reserved = findReservedOutputTrack(key);
      if (reserved != INVALID_TRACK_ID) {
        const size_t claimed = delayed ? createDescribedDelayedTrack(trkDta, key, reserved)
                                       : createDescribedTrack(trkDta, sourceTrack, key, reserved);
        if (claimed != INVALID_TRACK_ID) {
          INFO_MSG("Claimed reserved track %zu (output %s)", claimed, key.c_str());
          return claimed;
        }
      }
    }
    return delayed ? createDescribedDelayedTrack(trkDta, key) : createDescribedTrack(trkDta, sourceTrack, key);
  }

  /// Either adds a track or resumes an existing track, if it can match track metadata to an unclaimed track.
  size_t Meta::addOrResumeTrack(const TrackMetadata & input, size_t sourceTrack) {
    const TrackMetadata trkDta = storedTrackForm(input);
    const std::string key = outputKey(outputKeyScope, trkDta.output);
    if (key.size()) { return addOrResumeKeyedTrack(trkDta, key, sourceTrack, false); }
    // Attempt to find an existing unclaimed track to resume
    uint8_t oldMask = trackValidMask;
    trackValidMask = TRACK_VALID_ALL;
    reloadReplacedPagesIfNeeded();
    std::set<size_t> V = getValidTracks();
    trackValidMask = oldMask;

    bool hasCandidate = false;

    uint64_t loop_start = Util::bootSecs();
    do {
      for (const size_t & T : V) {
        // A process output belongs to its producer and is only ever resumed by its output key.
        if (getOutputKey(T).size()) { continue; }
        const std::string mismatch = resumeMismatch(T, trkDta);
        if (mismatch.size()) {
          INFO_MSG("T%zu: not resumed by this %s %s track: %s mismatch", T, trkDta.codec.c_str(), trkDta.type.c_str(),
                   mismatch.c_str());
          continue;
        }

        hasCandidate = true;
        if (claimTrack(T, false)) {
          INFO_MSG("Resuming track %zu: %s %s", T, trkDta.codec.c_str(), trkDta.type.c_str());
          if (trkDta.type == "video" && trkDta.fpks) {
            setFpks(T, trkDta.fpks); // Set the fpks, in case it differs
          }
          // If we had a track ID, set it (it's never checked)
          if (trkDta.id) { setID(T, trkDta.id); }
          if (sourceTrack != INVALID_TRACK_ID) { setSourceTrack(T, sourceTrack); }
          markUpdated(T);
          return T;
        }
      }
      if (hasCandidate) { Util::sleep(100); }
    } while (Util::bootSecs() < loop_start + 5 && hasCandidate);

    if (hasCandidate) {
      WARN_MSG("Failed to claim track (%s %s) for resuming! Creating instead...", trkDta.codec.c_str(), trkDta.type.c_str());
    }
    return createDescribedTrack(trkDta, sourceTrack, "");
  }

  /// Creates a validated track with the given description and output key, in the reserved record
  /// reservedIdx when given: a raw track for codecs with a static frame size, a standard track
  /// otherwise.
  size_t Meta::createDescribedTrack(const TrackMetadata & trkDta, size_t sourceTrack, const std::string & key, size_t reservedIdx) {
    {
      // Create a new track and set the metadata
      size_t T = INVALID_TRACK_ID;
      size_t staticSize = Util::pixfmtToSize(trkDta.codec, trkDta.width, trkDta.height);
      if (staticSize) {
        // Known static frame sizes: raw track mode
        T = addTrackRecord(0, 0, 0, 0, false, staticSize, reservedIdx, key);
      } else {
        // Other cases: standard track mode
        T = addTrackRecord(DEFAULT_FRAGMENT_COUNT, DEFAULT_KEY_COUNT, DEFAULT_PART_COUNT, DEFAULT_PAGE_COUNT, false, 0,
                           reservedIdx, key);
      }
      if (T == INVALID_TRACK_ID) {
        FAIL_MSG("Could not create new track %zu: %s %s", T, trkDta.codec.c_str(), trkDta.type.c_str());
        return T;
      }
      INFO_MSG("Creating new track %zu: %s %s", T, trkDta.codec.c_str(), trkDta.type.c_str());
      setType(T, trkDta.type);
      setCodec(T, trkDta.codec);
      setLang(T, trkDta.lang);
      if (trkDta.id) { setID(T, trkDta.id); }
      if (trkDta.type == "audio") {
        setRate(T, trkDta.rate);
        setSize(T, trkDta.size);
        setChannels(T, trkDta.channels);
      }
      if (trkDta.type == "video") {
        setWidth(T, trkDta.width);
        setRotation(T, trkDta.rotation);
        setMirror(T, trkDta.mirror);
        setHeight(T, trkDta.height);
        setFpks(T, trkDta.fpks);
      }
      setInit(T, trkDta.init);
      if (sourceTrack != INVALID_TRACK_ID) { setSourceTrack(T, sourceTrack); }
      validateTrack(T, trackValidDefault);
      return T;
    }
  }

  /// Takes the track list lock and switches to the newest list page. Every process grows the list
  /// only while holding this lock, so a page flagged for reload has its complete replacement by
  /// now. The semaphore is opened for each lock, since the stream's next generation has its own.
  Meta::TrackListLock::TrackListLock(Meta & meta) : M(meta), isHeld(false) {
    if (M.isMemBuf) {
      isHeld = true;
      return;
    }
    char semName[NAME_BUFFER_SIZE];
    snprintf(semName, NAME_BUFFER_SIZE, SEM_TRACKLIST, M.streamName.c_str());
    sem.open(semName, O_CREAT | O_RDWR, ACCESSPERMS, 1);
    if (!sem) {
      FAIL_MSG("Could not open the track list semaphore of %s", M.streamName.c_str());
      return;
    }
    // A process told to stop, or whose stream shuts down, gives up waiting: a holder that died
    // with the lock taken never releases it, and the stream's next generation has its own lock.
    while (!sem.tryWait(100)) {
      const bool stopped = Util::Config::stopRequested();
      if (stopped || (M.streamPage.mapped && M.stream.isExit())) {
        WARN_MSG("Gave up waiting for the track list lock of %s: %s", M.streamName.c_str(),
                 stopped ? "told to stop" : "the stream shuts down");
        return;
      }
    }
    isHeld = true;
    M.switchToReplacedStreamPage();
  }

  Meta::TrackListLock::~TrackListLock() {
    if (isHeld && !M.isMemBuf) { sem.post(); }
  }

  /// Either adds a track or resumes an existing track, if it can match track metadata to an unclaimed track.
  size_t Meta::addOrResumeDelayedTrack(const TrackMetadata & input) {
    const TrackMetadata trkDta = storedTrackForm(input);
    const std::string key = outputKey(outputKeyScope, trkDta.output);
    if (key.size()) { return addOrResumeKeyedTrack(trkDta, key, INVALID_TRACK_ID, true); }
    // Attempt to find an existing unclaimed track to resume
    std::set<size_t> V = getValidTracks();
    for (const auto & T : V) {
      if (isClaimed(T)) { continue; }
      // A process output belongs to its producer and is only ever resumed by its output key.
      if (getOutputKey(T).size()) { continue; }
      const std::string mismatch = resumeMismatch(T, trkDta);
      if (mismatch.size()) {
        INFO_MSG("T%zu: not resumed by this %s %s track: %s mismatch", T, trkDta.codec.c_str(), trkDta.type.c_str(),
                 mismatch.c_str());
        continue;
      }
      if (!claimTrack(T)) {
        WARN_MSG("Failed to claim track %zu (%s %s) for resuming! Creating instead...", T, trkDta.codec.c_str(),
                 trkDta.type.c_str());
        continue;
      }
      INFO_MSG("Resuming track %zu: %s %s", T, trkDta.codec.c_str(), trkDta.type.c_str());
      if (trkDta.type == "video" && trkDta.fpks) {
        setFpks(T, trkDta.fpks); // Set the fpks, in case it differs
      }
      // If we had a track ID, set it (it's never checked)
      if (trkDta.id) { setID(T, trkDta.id); }
      return T;
    }
    return createDescribedDelayedTrack(trkDta, "");
  }

  /// Creates a delayed (not yet valid) track with the given description and output key, in the
  /// reserved record reservedIdx when given.
  size_t Meta::createDescribedDelayedTrack(const TrackMetadata & trkDta, const std::string & key, size_t reservedIdx) {
    {
      // Create a new track and set the metadata
      size_t T = addTrackRecord(DEFAULT_FRAGMENT_COUNT, DEFAULT_KEY_COUNT, DEFAULT_PART_COUNT, DEFAULT_PAGE_COUNT,
                                false, 0, reservedIdx, key);
      if (T == INVALID_TRACK_ID) {
        FAIL_MSG("Could not create new (delayed) track: %s %s", trkDta.codec.c_str(), trkDta.type.c_str());
        return T;
      }
      INFO_MSG("Creating new (delayed) track %zu: %s %s", T, trkDta.codec.c_str(), trkDta.type.c_str());
      setType(T, trkDta.type);
      setCodec(T, trkDta.codec);
      setLang(T, trkDta.lang);
      setInit(T, trkDta.init);
      if (trkDta.id) { setID(T, trkDta.id); }
      if (trkDta.type == "audio") {
        setRate(T, trkDta.rate);
        setSize(T, trkDta.size);
        setChannels(T, trkDta.channels);
      }
      if (trkDta.type == "video") {
        setWidth(T, trkDta.width);
        setRotation(T, trkDta.rotation);
        setMirror(T, trkDta.mirror);
        setHeight(T, trkDta.height);
        setFpks(T, trkDta.fpks);
      }
      return T;
    }
  }

  /// Adds a track to the metadata structure.
  /// To be called from the various inputs/outputs whenever they want to add a track.
  size_t Meta::addTrack(size_t fragCount, size_t keyCount, size_t partCount, size_t pageCount, bool setValid, size_t frameSize){
    return addTrackRecord(fragCount, keyCount, partCount, pageCount, setValid, frameSize, INVALID_TRACK_ID, "");
  }

  /// Starts recording, while an input indexes its source, which video tracks have a keyframe (the
  /// index itself starts every track at a key, keyframe or not).
  void Meta::startIndexKeyframes() {
    inputLocalVars["keyframeids"] = ",";
  }

  /// Records that the indexed track has a keyframe; a no-op unless startIndexKeyframes was called.
  void Meta::noteIndexKeyframe(size_t trackIdx) {
    if (!inputLocalVars.isMember("keyframeids")) { return; }
    const std::string id = std::to_string(getID(trackIdx)) + ",";
    if (inputLocalVars["keyframeids"].asStringRef().find("," + id) == std::string::npos) {
      inputLocalVars["keyframeids"] = inputLocalVars["keyframeids"].asString() + id;
    }
  }

  /// Whether the index recorded a keyframe for this track: 1 when it did, 0 when it did not, -1
  /// when the index does not record keyframes.
  int Meta::indexHasKeyframe(size_t trackIdx) const {
    if (!inputLocalVars.isMember("keyframeids")) { return -1; }
    return inputLocalVars["keyframeids"].asStringRef().find("," + std::to_string(getID(trackIdx)) + ",") != std::string::npos;
  }

  /// Whether this track list record is an output reserved for its producer: it carries an output
  /// key, but no track page, claim or validity yet.
  bool Meta::isReservedTrack(size_t trackIdx) const {
    if (trackIdx < trackList.getDeleted() || trackIdx >= trackList.getEndPos()) { return false; }
    if (trackList.getInt(trackValidField, trackIdx) || trackList.getInt(trackPidField, trackIdx)) { return false; }
    const char *page = trackList.getPointer(trackPageField, trackIdx);
    return (!page || !*page) && getOutputKey(trackIdx).size();
  }

  /// The reserved record for an output key, or INVALID_TRACK_ID.
  size_t Meta::findReservedOutputTrack(const std::string & key) const {
    if (key.empty()) { return INVALID_TRACK_ID; }
    for (size_t i = trackList.getDeleted(); i < trackList.getEndPos(); ++i) {
      if (isReservedTrack(i) && getOutputKey(i) == key) { return i; }
    }
    return INVALID_TRACK_ID;
  }

  /// Every reserved output record.
  std::set<size_t> Meta::getReservedTracks() const {
    std::set<size_t> res;
    for (size_t i = trackList.getDeleted(); i < trackList.getEndPos(); ++i) {
      if (isReservedTrack(i)) { res.insert(i); }
    }
    return res;
  }

  /// Reserves a track index for a process output before its producer runs: a track list record
  /// with the output key and nothing else, invisible to every reader until the producer claims it
  /// (see addOrResumeKeyedTrack). Returns the existing track or reservation for the key if there
  /// is one.
  size_t Meta::reserveOutputTrack(const std::string & key) {
    if (key.empty()) { return INVALID_TRACK_ID; }
    allocateMemBufProcessOutputs();
    TrackListLock lock(*this);
    if (!lock.held()) { return INVALID_TRACK_ID; }
    size_t tNumber = findOutputKeyTrack(key);
    if (tNumber == INVALID_TRACK_ID) { tNumber = findReservedOutputTrack(key); }
    if (tNumber == INVALID_TRACK_ID) {
      // A reservation is only known by its key.
      if (!hasProcessOutput(trackList.getPresent())) { return INVALID_TRACK_ID; }
      if (trackList.getPresent() >= trackList.getRCount()) { resizeTrackList(trackList.getPresent() * 2); }
      tNumber = trackList.getPresent();
      trackList.setInt(trackValidField, 0, tNumber);
      trackList.setString(trackPageField, "", tNumber);
      trackList.setInt(trackPidField, 0, tNumber);
      trackList.setInt(trackSourceTidField, INVALID_TRACK_ID, tNumber);
      setOutputKey(tNumber, key);
      setResumeUntil(tNumber, 0);
      trackList.addRecords(1);
      INFO_MSG("Reserved track %zu for output %s", tNumber, key.c_str());
    }
    return tNumber;
  }

  /// Gives up a reservation whose producer will not run (any more): the record stays, without key.
  void Meta::releaseReservedTrack(size_t trackIdx) {
    if (!isReservedTrack(trackIdx)) { return; }
    INFO_MSG("Releasing reserved track %zu (output %s)", trackIdx, getOutputKey(trackIdx).c_str());
    setOutputKey(trackIdx, "");
  }

  /// Creates a track carrying the output key (empty for a track that is no process output): in a
  /// new track list record, appended while the track list is locked, or in the reserved record
  /// reservedIdx (which fails if that record is no longer a reservation).
  size_t Meta::addTrackRecord(size_t fragCount, size_t keyCount, size_t partCount, size_t pageCount, bool setValid,
                              size_t frameSize, size_t reservedIdx, const std::string & key) {
    char pageName[NAME_BUFFER_SIZE];
    TrackListLock lock(*this);
    if (!lock.held()) {
      FAIL_MSG("Could not lock the track list to add a track");
      return INVALID_TRACK_ID;
    }
    if (!isMemBuf && stream.isExit()) {
      FAIL_MSG("Not adding track: stream is shutting down");
      return INVALID_TRACK_ID;
    }

    if (reservedIdx != INVALID_TRACK_ID && !isReservedTrack(reservedIdx)) { return INVALID_TRACK_ID; }

    // Resize track list if we're running out of tracks
    if (reservedIdx == INVALID_TRACK_ID && trackList.getPresent() >= trackList.getRCount()) {
      resizeTrackList(trackList.getPresent() * 2);
      if (trackList.getPresent() >= trackList.getRCount()) {
        FAIL_MSG("Not adding track: the track list has no room for it");
        return INVALID_TRACK_ID;
      }
    }

    if (!frameSize) {
      // Records of a table without room for any would be written past its end, and a full table
      // grows by doubling its size.
      fragCount = std::max<size_t>(fragCount, 1);
      keyCount = std::max<size_t>(keyCount, 1);
      partCount = std::max<size_t>(partCount, 1);
      pageCount = std::max<size_t>(pageCount, 1);
    }
    const size_t pageSize = trackPageSize(fragCount, keyCount, partCount, pageCount, frameSize);
    if (!pageSize) {
      FAIL_MSG("Not adding track: its page would be too large (%zu fragments, %zu keys, %zu parts, %zu pages, %zu byte "
               "frames)",
               fragCount, keyCount, partCount, pageCount, frameSize);
      return INVALID_TRACK_ID;
    }

    size_t tNumber = reservedIdx != INVALID_TRACK_ID ? reservedIdx : trackList.getPresent();

    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_TM, streamName.c_str(), getpid(), tNumber);

    char *pageMem = 0;
    if (isMemBuf){
      // Zeroed on first use, so a raw track takes no memory for frames that never arrive.
      pageMem = (char *)calloc(1, pageSize);
      if (pageMem) {
        tMemBuf[tNumber] = pageMem;
        sizeMemBuf[tNumber] = pageSize;
      }
    }else{
      IPC::sharedPage & trackPage = tM[tNumber];
      trackPage.init(pageName, pageSize, true);
      pageMem = trackPage.mapped;
      if (pageMem) {
        trackPage.master = false;
      } else {
        // Still its master, so this removes the page that could not be sized or mapped.
        tM.erase(tNumber);
      }
    }
    if (!pageMem) {
      FAIL_MSG("Not adding track: could not create its page of %zu bytes: %s", pageSize, strerror(errno));
      return INVALID_TRACK_ID;
    }
    Track & t = tracks[tNumber];
    t.track = Util::RelAccX(pageMem, false);
    initializeTrack(t, fragCount, keyCount, partCount, pageCount, frameSize);
    t.track.setReady();
    trackList.setString(trackPageField, pageName, tNumber);
    trackList.setInt(trackPidField, getpid(), tNumber);
    trackList.setInt(trackSourceTidField, INVALID_TRACK_ID, tNumber);
    if (reservedIdx == INVALID_TRACK_ID) {
      setOutputKey(tNumber, key);
      setResumeUntil(tNumber, 0);
      trackList.addRecords(1);
    }
    if (setValid) { validateTrack(tNumber, trackValidDefault); }
    return tNumber;
  }

  bool Meta::isClaimed(size_t trackIdx) const{
    return (trackList.getInt(trackPidField, trackIdx) != 0);
  }

  void Meta::breakClaim(size_t trackIdx) {
    setSharedInt(&Meta::trackList, &Meta::trackPidField, trackIdx, 0);
  }

  uint64_t Meta::isClaimedBy(size_t trackIdx) const{
    return trackList.getInt(trackPidField, trackIdx);
  }

  bool Meta::claimTrack(size_t trackIdx, bool critical) {
    TrackListLock lock(*this);
    if (!lock.held()) {
      FAIL_MSG("Could not lock the track list to claim a track");
      return false;
    }
    if (!isMemBuf && stream.isExit()) {
      FAIL_MSG("Not claiming track: stream page is shutting down");
      return false;
    }
    if (trackList.getInt(trackPidField, trackIdx) != 0){
      if (critical) {
        FAIL_MSG("Cannot claim track: already claimed by PID %" PRIu64, trackList.getInt(trackPidField, trackIdx));
      }
      return false;
    }
    trackList.setInt(trackPidField, getpid(), trackIdx);
    return true;
  }

  void Meta::abandonTrack(size_t trackIdx){
    if (trackList.getInt(trackPidField, trackIdx) != getpid()){
      FAIL_MSG("Cannot abandon track: is claimed by PID %" PRIu64 ", not us", trackList.getInt(trackPidField, trackIdx));
      return;
    }
    setSharedInt(&Meta::trackList, &Meta::trackPidField, trackIdx, 0);
  }

  bool Meta::hasEmbeddedFrames(size_t trackIdx) const{
    return tracks.at(trackIdx).frames.isReady();
  }

  bool Meta::getEmbeddedData(size_t trackIdx, size_t num, char * & dataPtr, size_t & dataLen) const{
    const Track & t = tracks.at(trackIdx);
    const Util::RelAccX & R = t.frames;
    if (num == std::string::npos) {
      if (!R.getEndPos()) { return false; }
      num = R.getEndPos() - 1;
    }
    if (num < firstReadableFrame(R) || R.getEndPos() <= num) { return false; }
    dataPtr = R.getPointer(t.framesDataField, num);
    dataLen = t.framesDataField.size;
    return true;
  }

  bool Meta::getEmbeddedTime(size_t trackIdx, size_t num, uint64_t & time) const{
    const Track & t = tracks.at(trackIdx);
    const Util::RelAccX & R = t.frames;
    if (num < firstReadableFrame(R) || R.getEndPos() <= num) { return false; }
    time = R.getInt(t.framesTimeField, num);
    return true;
  }

  /// Internal function that is called whenever a track is (re)written to the memory structures.
  /// Adds the needed fields and sets all the RelAccXFieldData members to point to them.
  void Meta::initializeTrack(Track &t, size_t fragCount, size_t keyCount, size_t partCount, size_t pageCount, size_t frameSize){
    t.track.addField("id", RAX_32UINT);
    t.track.addField("type", RAX_STRING, 8);
    t.track.addField("codec", RAX_STRING, 8);
    t.track.addField("firstms", RAX_64UINT);
    t.track.addField("lastms", RAX_64UINT);
    t.track.addField("nowms", RAX_64UINT);
    t.track.addField("bps", RAX_32UINT);
    t.track.addField("maxbps", RAX_32UINT);
    t.track.addField("lang", RAX_STRING, 4);
    if (!frameSize){
      t.track.addField("init", RAX_RAW, 1 * 1024 * 1024); // 1megabyte init data
    }else{
      t.track.addField("init", RAX_RAW, 1); // 1 byte init data
    }
    t.track.addField("rate", RAX_16UINT);
    t.track.addField("size", RAX_16UINT);
    t.track.addField("channels", RAX_16UINT);
    t.track.addField("width", RAX_32UINT);
    t.track.addField("height", RAX_32UINT);
    t.track.addField("fpks", RAX_16UINT);
    t.track.addField("efpks", RAX_16UINT);
    t.track.addField("missedFrags", RAX_32UINT);
    t.track.addField("rotation", RAX_16UINT);
    t.track.addField("mirror", RAX_UINT);
    t.track.addField("codecdelay", RAX_64UINT);
    if (!frameSize){
      t.track.addField("parts", RAX_NESTED, TRACK_PART_OFFSET + (TRACK_PART_RECORDSIZE * partCount));
      t.track.addField("keys", RAX_NESTED, TRACK_KEY_OFFSET + (TRACK_KEY_RECORDSIZE * keyCount));
      t.track.addField("fragments", RAX_NESTED, TRACK_FRAGMENT_OFFSET + (TRACK_FRAGMENT_RECORDSIZE * fragCount));
      t.track.addField("pages", RAX_NESTED, TRACK_PAGE_OFFSET + (TRACK_PAGE_RECORDSIZE * pageCount));
    }else{
      // Nested RelAccX header and field definitions, followed by the frame records. For large
      // frames that is more than a field size can hold; nothing reads the size of this last field,
      // so it then holds the largest that keeps the record size within 32 bits.
      const uint64_t framesSize = RAW_FRAME_TABLE_OVERHEAD + (RAW_FRAME_TIME_SIZE + (uint64_t)frameSize) * RAW_FRAME_COUNT;
      t.track.addField("frames", RAX_NESTED, std::min<uint64_t>(framesSize, UINT32_MAX - TRACK_TRACK_RECORDSIZE));
    }

    t.track.setRCount(1);
    t.track.addRecords(1);

    t.trackIdField = t.track.getFieldData("id");
    t.trackTypeField = t.track.getFieldData("type");
    t.trackCodecField = t.track.getFieldData("codec");
    t.trackFirstmsField = t.track.getFieldData("firstms");
    t.trackLastmsField = t.track.getFieldData("lastms");
    t.trackNowmsField = t.track.getFieldData("nowms");
    // If there is no nowMs field, fall back to the lastMs field instead ( = old behaviour).
    if (!t.trackNowmsField){t.trackNowmsField = t.trackLastmsField;}
    t.trackBpsField = t.track.getFieldData("bps");
    t.trackMaxbpsField = t.track.getFieldData("maxbps");
    t.trackLangField = t.track.getFieldData("lang");
    t.trackInitField = t.track.getFieldData("init");
    t.trackRateField = t.track.getFieldData("rate");
    t.trackSizeField = t.track.getFieldData("size");
    t.trackChannelsField = t.track.getFieldData("channels");
    t.trackWidthField = t.track.getFieldData("width");
    t.trackHeightField = t.track.getFieldData("height");
    t.trackFpksField = t.track.getFieldData("fpks");
    t.trackEfpksField = t.track.getFieldData("efpks");
    t.trackMissedFragsField = t.track.getFieldData("missedFrags");
    t.trackRotationField = t.track.getFieldData("rotation");
    t.trackMirrorField = t.track.getFieldData("mirror");
    t.trackCodecDelayField = t.track.getFieldData("codecdelay");

    if (frameSize){
      t.frames = Util::RelAccX(t.track.getPointer("frames"), false);
      t.frames.addField("time", RAX_64UINT);
      t.frames.addField("data", RAX_RAW, frameSize);
      t.frames.setRCount(RAW_FRAME_COUNT);
      t.frames.setReady();
      t.framesTimeField = t.frames.getFieldData("time");
      t.framesDataField = t.frames.getFieldData("data");
      return;
    }

    t.parts = Util::RelAccX(t.track.getPointer("parts"), false);
    t.parts.addField("size", RAX_32UINT);
    // The duration holds the range of the 24-bit part fields of a DTSH file. Binaries of other
    // releases attach the same page during a rolling update, and those that read a 24-bit signed
    // field without sign extension read a 32-bit one correctly, so the offset takes 32 bits.
    t.parts.addField("duration", RAX_24UINT);
    t.parts.addField("offset", RAX_32INT);
    t.parts.setRCount(partCount);
    t.parts.setReady();
    t.partSizeField = t.parts.getFieldData("size");
    t.partDurationField = t.parts.getFieldData("duration");
    t.partOffsetField = t.parts.getFieldData("offset");

    t.keys = Util::RelAccX(t.track.getPointer("keys"), false);
    t.keys.addField("firstpart", RAX_64UINT);
    t.keys.addField("bpos", RAX_64UINT);
    t.keys.addField("duration", RAX_32UINT);
    t.keys.addField("number", RAX_32UINT);
    t.keys.addField("parts", RAX_32UINT);
    t.keys.addField("time", RAX_64UINT);
    t.keys.addField("size", RAX_32UINT);
    t.keys.setRCount(keyCount);
    t.keys.setReady();
    t.keyFirstPartField = t.keys.getFieldData("firstpart");
    t.keyBposField = t.keys.getFieldData("bpos");
    t.keyDurationField = t.keys.getFieldData("duration");
    t.keyNumberField = t.keys.getFieldData("number");
    t.keyPartsField = t.keys.getFieldData("parts");
    t.keyTimeField = t.keys.getFieldData("time");
    t.keySizeField = t.keys.getFieldData("size");

    t.fragments = Util::RelAccX(t.track.getPointer("fragments"), false);
    t.fragments.addField("duration", RAX_32UINT);
    t.fragments.addField("keys", RAX_16UINT);
    t.fragments.addField("firstkey", RAX_32UINT);
    t.fragments.addField("size", RAX_32UINT);
    t.fragments.setRCount(fragCount);
    t.fragments.setReady();
    t.fragmentDurationField = t.fragments.getFieldData("duration");
    t.fragmentKeysField = t.fragments.getFieldData("keys");
    t.fragmentFirstKeyField = t.fragments.getFieldData("firstkey");
    t.fragmentSizeField = t.fragments.getFieldData("size");

    t.pages = Util::RelAccX(t.track.getPointer("pages"), false);
    t.pages.addField("firstkey", RAX_32UINT);
    t.pages.addField("keycount", RAX_32UINT);
    t.pages.addField("parts", RAX_32UINT);
    t.pages.addField("size", RAX_32UINT);
    t.pages.addField("avail", RAX_32UINT);
    t.pages.addField("firsttime", RAX_64UINT);
    t.pages.addField("lastkeytime", RAX_64UINT);
    t.pages.setRCount(pageCount);
    t.pages.setReady();
    t.pageAvailField = t.pages.getFieldData("avail");
    t.pageFirstKeyField = t.pages.getFieldData("firstkey");
    t.pageFirstTimeField = t.pages.getFieldData("firsttime");
  }

  /// Sets the given track's init data.
  /// Simply calls setInit(size_t, const char *, size_t) using values from the referenced
  /// std::string.
  void Meta::setInit(size_t trackIdx, const std::string &init){
    setInit(trackIdx, init.data(), init.size());
  }

  /// Sets the given track's init data.
  void Meta::setInit(size_t trackIdx, const char *init, size_t initLen){
    DTSC::Track &t = tracks.at(trackIdx);
    std::string codec = t.track.getPointer(t.trackCodecField);
    if (codec == "FLAC") {
      const std::string fileHeader = FLAC::fileHeaderInit(std::string(init, initLen));
      if (fileHeader.size() != initLen) {
        setInit(trackIdx, fileHeader.data(), fileHeader.size());
        return;
      }
    }
    if (codec == "H264") {
      bool annexB = initLen >= 3 && !init[0] && !init[1] &&
                    (init[2] == 1 || (initLen >= 4 && !init[2] && init[3] == 1));
      if (annexB) {
        // Annex B style init data, should be converted
        return Meta::setInit(trackIdx, h264::initFromAnnexB(init, initLen));
      }
      h264::initData iData(init, initLen);
      if (!iData) {
        WARN_MSG("Invalid H264 init data received!");
      } else {
        if (!t.track.getInt(t.trackWidthField) || !t.track.getInt(t.trackHeightField)) {
          t.track.setInt(t.trackWidthField, iData.width);
          t.track.setInt(t.trackHeightField, iData.height);
        }
        if (iData.fps >= 1 && !t.track.getInt(t.trackFpksField)) {
          t.track.setInt(t.trackFpksField, iData.fps * 1000.0);
        }
      }
    }
    if (codec == "AAC") {
      setRate(trackIdx, aac::AudSpecConf::rate(std::string(init, initLen)));
      setChannels(trackIdx, aac::AudSpecConf::channels(std::string(init, initLen)));
    }
    if (codec == "opus") {
      setRate(trackIdx, 48000);
      setSize(trackIdx, 16);
      if (initLen >= 10) {
        setChannels(trackIdx, init[9]);
      } else {
        setChannels(trackIdx, 2);
      }
    }
    if (codec == "FLAC") {
      const std::string info = FLAC::streamInfo(std::string(init, initLen));
      if (info.size()) {
        setRate(trackIdx, Bit::btoh24(info.data() + 10) >> 4);
        setChannels(trackIdx, ((info[12] & 0x0e) >> 1) + 1);
        setSize(trackIdx, ((info[12] & 0x01) << 4) + ((info[13] & 0xf0) >> 4) + 1);
      }
    }
    if (codec == "HEVC") {
      h265::initData iData(std::string(init, initLen));
      h265::metaInfo mInfo = iData.getMeta();
      if (!t.track.getInt(t.trackWidthField) || !t.track.getInt(t.trackHeightField)) {
        t.track.setInt(t.trackWidthField, mInfo.width);
        t.track.setInt(t.trackHeightField, mInfo.height);
      }
      if (mInfo.fps >= 1 && !t.track.getInt(t.trackFpksField)) { t.track.setInt(t.trackFpksField, mInfo.fps * 1000.0); }
    }
    // The init data is stored after its 16-bit length. A raw track has no room for either.
    if (t.trackInitField.size < 2) { return; }
    const size_t initRoom = std::min<size_t>(t.trackInitField.size - 2, UINT16_MAX);
    if (initLen > initRoom) {
      FAIL_MSG("Attempting to store %zu bytes of init data, but we only have room for %zu bytes!", initLen, initRoom);
      initLen = initRoom;
    }
    char *_init = t.track.getPointer(t.trackInitField);
    Bit::htobs(_init, initLen);
    memcpy(_init + 2, init, initLen);
  }

  /// Retrieves the given track's init data as std::string.
  std::string Meta::getInit(size_t idx) const{
    const DTSC::Track &t = tracks.at(idx);
    char *src = t.track.getPointer(t.trackInitField);
    uint16_t size = Bit::btohs(src);
    return std::string(src + 2, size);
  }

  void Meta::setSource(const std::string & src) {
    setSharedString(&Meta::stream, &Meta::streamSourceField, 0, src);
  }
  std::string Meta::getSource() const{return stream.getPointer(streamSourceField);}

  void Meta::setID(size_t trackIdx, size_t id){
    setSharedInt(&Meta::trackList, &Meta::trackIdField, trackIdx, id);
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackIdField, id);
  }
  size_t Meta::getID(size_t trackIdx) const{return trackList.getInt(trackIdField, trackIdx);}

  /// Writes Util::bootSecs() to the track's last updated field.
  void Meta::markUpdated(size_t trackIdx){
    setSharedInt(&Meta::trackList, &Meta::trackLastUpdateField, trackIdx, Util::bootSecs());
  }

  /// Reads the track's last updated field, which should be the Util::bootSecs() value of the time
  /// of last update.
  uint64_t Meta::getLastUpdated(size_t trackIdx) const{
    return trackList.getInt(trackLastUpdateField, trackIdx);
  }

  /// Reads the most recently updated track last updated field, which should be the Util::bootSecs()
  /// value of the time of last update.
  uint64_t Meta::getLastUpdated() const{
    uint64_t ret = 0;
    std::set<size_t> validTracks = getValidTracks();
    for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
      uint64_t trackUp = getLastUpdated(*it);
      if (trackUp > ret){ret = trackUp;}
    }
    return ret;
  }

  void Meta::setChannels(size_t trackIdx, uint16_t channels){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackChannelsField, channels);
  }
  uint16_t Meta::getChannels(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackChannelsField);
  }

  void Meta::setRotation(size_t trackIdx, uint16_t rotation) {
    Track & track = tracks.at(trackIdx);
    if (track.trackRotationField) {
      track.track.setInt(track.trackRotationField, rotation < 360 && rotation % 90 == 0 ? rotation : 0);
    }
  }

  uint16_t Meta::getRotation(size_t trackIdx) const {
    const Track & track = tracks.at(trackIdx);
    return track.trackRotationField ? track.track.getInt(track.trackRotationField) : 0;
  }

  void Meta::setMirror(size_t trackIdx, bool mirror) {
    Track & track = tracks.at(trackIdx);
    if (track.trackMirrorField) { track.track.setInt(track.trackMirrorField, mirror ? 1 : 0); }
  }

  bool Meta::getMirror(size_t trackIdx) const {
    const Track & track = tracks.at(trackIdx);
    return track.trackMirrorField && track.track.getInt(track.trackMirrorField);
  }

  /// Sets the encoder delay of an audio track, in nanoseconds: how much of the start of its first
  /// packet's decoded output is priming that playback skips (AAC encoders prime 1024 or 2112
  /// samples). The packet times are those of the decoded output, priming included.
  void Meta::setCodecDelay(size_t trackIdx, uint64_t delayNs) {
    Track & track = tracks.at(trackIdx);
    if (track.trackCodecDelayField) { track.track.setInt(track.trackCodecDelayField, delayNs); }
  }

  uint64_t Meta::getCodecDelay(size_t trackIdx) const {
    const Track & track = tracks.at(trackIdx);
    return track.trackCodecDelayField ? track.track.getInt(track.trackCodecDelayField) : 0;
  }

  bool headerHasVideoRotation(const Scan & header) {
    bool complete = true;
    header.getMember("tracks").forEachMember([&complete](const Scan & track) {
      if (track.getMember("type").asString() == "video" && (!track.hasMember("rotation") || !track.hasMember("mirror"))) {
        complete = false;
      }
    });
    return complete;
  }

  void Meta::setWidth(size_t trackIdx, uint32_t width){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackWidthField, width);
  }
  uint32_t Meta::getWidth(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackWidthField);
  }

  void Meta::setHeight(size_t trackIdx, uint32_t height){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackHeightField, height);
  }
  uint32_t Meta::getHeight(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackHeightField);
  }

  void Meta::setRate(size_t trackIdx, uint32_t rate){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackRateField, rate);
  }
  uint32_t Meta::getRate(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackRateField);
  }

  void Meta::setSize(size_t trackIdx, uint16_t size){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackSizeField, size);
  }
  uint16_t Meta::getSize(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackSizeField);
  }

  void Meta::setType(size_t trackIdx, const std::string &type){
    setSharedString(&Meta::trackList, &Meta::trackTypeField, trackIdx, type);
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setString(t.trackTypeField, type);
  }
  std::string Meta::getType(size_t trackIdx) const{
    return trackList.getPointer(trackTypeField, trackIdx);
  }

  void Meta::setCodec(size_t trackIdx, const std::string &codec){
    setSharedString(&Meta::trackList, &Meta::trackCodecField, trackIdx, codec);
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setString(t.trackCodecField, codec);
  }
  std::string Meta::getCodec(size_t trackIdx) const{
    return trackList.getPointer(trackCodecField, trackIdx);
  }

  void Meta::setLang(size_t trackIdx, const std::string &lang){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setString(t.trackLangField, lang);
  }
  std::string Meta::getLang(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    if (!t.track.isReady()){return "";}
    return t.track.getPointer(t.trackLangField);
  }

  /// A limiter bound moved by a track's shift; an unbounded end stays unbounded.
  static uint64_t limitShifted(uint64_t limit, uint64_t shift) {
    return limit > UINT64_MAX - shift ? UINT64_MAX : limit + shift;
  }

  void Meta::setFirstms(size_t trackIdx, uint64_t firstms){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackFirstmsField, firstms);
  }
  uint64_t Meta::getFirstms(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    if (isLimited && limitShifted(limitMin, getLimiterShift(trackIdx)) > t.track.getInt(t.trackFirstmsField)) {
      return limitShifted(limitMin, getLimiterShift(trackIdx));
    }
    return t.track.getInt(t.trackFirstmsField);
  }

  void Meta::setLastms(size_t trackIdx, uint64_t lastms){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackLastmsField, lastms);
    if (t.trackNowmsField && t.track.getInt(t.trackNowmsField) < lastms){
      t.track.setInt(t.trackNowmsField, lastms);
    }
  }
  uint64_t Meta::getLastms(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    if (isLimited && limitShifted(limitMax, getLimiterShift(trackIdx)) < t.track.getInt(t.trackLastmsField)) {
      return limitShifted(limitMax, getLimiterShift(trackIdx));
    }
    return t.track.getInt(t.trackLastmsField);
  }

  void Meta::setNowms(size_t trackIdx, uint64_t nowms){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackNowmsField, nowms);
  }
  void Meta::upNowms(size_t trackIdx, uint64_t nowms) {
    DTSC::Track & t = tracks.at(trackIdx);
    if (t.track.getInt(t.trackNowmsField) < nowms) { t.track.setInt(t.trackNowmsField, nowms); }
  }
  uint64_t Meta::getNowms(size_t trackIdx) const{
    const std::map<size_t, Track>::const_iterator t = tracks.find(trackIdx);
    if (t == tracks.end()) { return 0; }
    return t->second.track.getInt(t->second.trackNowmsField);
  }

  /// Returns the end of the media of a track: the time just past its last packet, which is that
  /// packet's time plus its duration (at least 1 ms). getLastms is the time the last packet starts
  /// at, so an interval that ends there leaves that packet out. A track limited to a range ends at
  /// the end of that range.
  uint64_t Meta::getMediaEnd(size_t trackIdx) const {
    const uint64_t lastms = getLastms(trackIdx);
    const DTSC::Track & t = tracks.at(trackIdx);
    if (lastms < t.track.getInt(t.trackLastmsField)) { return lastms; }
    DTSC::Keys keys(t);
    DTSC::Parts parts(*this, trackIdx);
    if (!keys.getValidCount()) { return lastms + 1; }
    const size_t key = keys.getEndValid() - 1;
    uint64_t end = keys.getTime(key);
    const size_t endPart = std::min<size_t>(keys.getFirstPart(key) + keys.getParts(key), parts.getEndValid());
    for (size_t part = std::max<size_t>(keys.getFirstPart(key), parts.getFirstValid()); part < endPart; ++part) {
      end += parts.getDuration(part);
    }
    return end > lastms ? end : lastms + 1;
  }

  uint64_t Meta::getDuration(size_t trackIdx) const{
    if (isLimited){return getLastms(trackIdx) - getFirstms(trackIdx);}
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackLastmsField) - t.track.getInt(t.trackFirstmsField);
  }

  void Meta::setBps(size_t trackIdx, uint64_t bps){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackBpsField, bps);
  }
  uint64_t Meta::getBps(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackBpsField);
  }

  uint64_t Meta::getQuality(size_t trackIdx) const {
    const std::string type = trackList.getPointer(trackTypeField, trackIdx);
    const std::string codec = trackList.getPointer(trackCodecField, trackIdx);
    const DTSC::Track & t = tracks.at(trackIdx);
    if (type == "video") {
      uint64_t w = t.track.getInt(t.trackWidthField);
      if (!w) { w = 1920; }
      uint64_t h = t.track.getInt(t.trackHeightField);
      if (!h) { h = 1080; }
      uint64_t fpks = t.track.getInt(t.trackEfpksField);
      if (!fpks) { fpks = t.track.getInt(t.trackFpksField); }
      if (!fpks) { fpks = 1000; } // Default to 1 FPS if unknown
      uint64_t pxPerSec = w * h * fpks / 1000;
      // Compression factors compared to raw RGB pixels for equal visual quality
      if (codec == "UYVY") { pxPerSec *= 1.5; }
      if (codec == "YUYV") { pxPerSec *= 1.5; }
      if (codec == "JPEG") { pxPerSec *= 8; }
      if (codec == "VP8") { pxPerSec *= 85; }
      if (codec == "H264") { pxPerSec *= 100; }
      if (codec == "VP9") { pxPerSec *= 166; }
      if (codec == "HEVC") { pxPerSec *= 200; }
      if (codec == "AV1") { pxPerSec *= 250; }
      return pxPerSec;
    }
    if (type == "audio") {
      uint64_t s = t.track.getInt(t.trackSizeField);
      if (!s) { s = 32; }
      uint64_t c = t.track.getInt(t.trackChannelsField);
      if (!c) { c = 2; }
      uint64_t r = t.track.getInt(t.trackRateField);
      if (!r) { r = 48000; }
      uint64_t smpPerSec = s * c * r;
      if (codec == "FLAC") { smpPerSec *= 2; }
      if (codec == "ULAW") { smpPerSec *= 1.75; }
      if (codec == "ALAW") { smpPerSec *= 1.75; }
      if (codec == "MP2") { smpPerSec *= 7; }
      if (codec == "MP3") { smpPerSec *= 10; }
      if (codec == "Vorbis") { smpPerSec *= 14; }
      if (codec == "AAC") { smpPerSec *= 16; }
      if (codec == "Opus") { smpPerSec *= 40; }
      return smpPerSec;
    }
    return 0;
  }

  void Meta::setMaxBps(size_t trackIdx, uint64_t bps){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackMaxbpsField, bps);
  }
  uint64_t Meta::getMaxBps(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackMaxbpsField);
  }

  void Meta::setFpks(size_t trackIdx, uint64_t bps){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackFpksField, bps);
  }
  uint64_t Meta::getFpks(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackFpksField);
  }

  void Meta::setEfpks(size_t trackIdx, uint64_t bps){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackEfpksField, bps);
  }
  uint64_t Meta::getEfpks(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackEfpksField);
  }

  void Meta::setMissedFragments(size_t trackIdx, uint32_t bps){
    DTSC::Track &t = tracks.at(trackIdx);
    t.track.setInt(t.trackMissedFragsField, bps);
  }
  uint32_t Meta::getMissedFragments(size_t trackIdx) const{
    const DTSC::Track &t = tracks.at(trackIdx);
    return t.track.getInt(t.trackMissedFragsField);
  }

  void Meta::setMinKeepAway(size_t trackIdx, uint64_t minKeepAway){
    setSharedInt(&Meta::trackList, &Meta::trackMinKeepAwayField, trackIdx, minKeepAway);
  }

  uint64_t Meta::getMinKeepAway(size_t trackIdx) const{
    return trackList.getInt(trackMinKeepAwayField, trackIdx);
  }

  void Meta::setMaxKeepAway(uint64_t maxKeepAway){
    setSharedInt(&Meta::stream, &Meta::streamMaxKeepAwayField, 0, maxKeepAway);
  }

  uint64_t Meta::getMaxKeepAway() const{
    return stream.getInt(streamMaxKeepAwayField);
  }

  void Meta::setEncryption(size_t trackIdx, const std::string &encryption){
    setSharedString(&Meta::trackList, &Meta::trackEncryptionField, trackIdx, encryption);
  }
  std::string Meta::getEncryption(size_t trackIdx) const{
    return trackList.getPointer(trackEncryptionField, trackIdx);
  }

  void Meta::setWidevine(size_t trackIdx, const std::string &widevine){
    setSharedString(&Meta::trackList, &Meta::trackWidevineField, trackIdx, widevine);
  }
  std::string Meta::getWidevine(size_t trackIdx) const{
    return trackList.getPointer(trackWidevineField, trackIdx);
  }

  void Meta::setPlayReady(size_t trackIdx, const std::string &playReady){
    setSharedString(&Meta::trackList, &Meta::trackPlayreadyField, trackIdx, playReady);
  }
  std::string Meta::getPlayReady(size_t trackIdx) const{
    return trackList.getPointer(trackPlayreadyField, trackIdx);
  }

  void Meta::setIvec(size_t trackIdx, uint64_t ivec){
    setSharedInt(&Meta::trackList, &Meta::trackIvecField, trackIdx, ivec);
  }
  uint64_t Meta::getIvec(size_t trackIdx) const{
    return trackList.getInt(trackIvecField, trackIdx);
  }

  void Meta::setSourceTrack(size_t trackIdx, size_t sourceTrack){
    setSharedInt(&Meta::trackList, &Meta::trackSourceTidField, trackIdx, sourceTrack);
  }
  uint64_t Meta::getSourceTrack(size_t trackIdx) const{
    return trackList.getInt(trackSourceTidField, trackIdx);
  }

  void Meta::setVod(bool vod){
    setSharedInt(&Meta::stream, &Meta::streamVodField, 0, vod ? 1 : 0);
  }
  bool Meta::getVod() const{
    return isLimited || stream.getInt(streamVodField);
  }

  void Meta::setLive(bool live){
    setSharedInt(&Meta::stream, &Meta::streamLiveField, 0, live ? 1 : 0);
  }
  bool Meta::getLive() const{
    return (!isLimited || limitMax == 0xFFFFFFFFFFFFFFFFull) && stream.getInt(streamLiveField);
  }

  bool Meta::hasBFrames(size_t idx) const{
    std::set<size_t> vTracks = getValidTracks();
    for (std::set<size_t>::iterator it = vTracks.begin(); it != vTracks.end(); it++){
      if (idx != INVALID_TRACK_ID && idx != *it){continue;}
      if (getType(*it) != "video"){continue;}
      if (hasEmbeddedFrames(*it)){continue;}
      DTSC::Parts p(*this, *it);
      size_t ctr = 0;
      int64_t prevOffset = 0;
      bool firstOffset = true;
      for (size_t i = p.getFirstValid(); i < p.getEndValid(); ++i){
        if (firstOffset){
          firstOffset = false;
          prevOffset = p.getOffset(i);
        }
        if (p.getOffset(i) != prevOffset){return true;}
        if (++ctr >= 100){break;}
      }
    }
    return false;
  }

  void Meta::setBufferWindow(uint64_t bufferWindow){
    setSharedInt(&Meta::stream, &Meta::streamBufferWindowField, 0, bufferWindow);
  }
  uint64_t Meta::getBufferWindow() const{return stream.getInt(streamBufferWindowField);}

  void Meta::setBootMsOffset(int64_t bootMsOffset){
    DONTEVEN_MSG("Setting streamBootMsOffsetField to %" PRId64, bootMsOffset);
    setSharedInt(&Meta::stream, &Meta::streamBootMsOffsetField, 0, bootMsOffset);
  }
  int64_t Meta::getBootMsOffset() const{return stream.getInt(streamBootMsOffsetField);}

  void Meta::setUTCOffset(int64_t UTCOffset, uint8_t UTCSource) {
    setSharedInt(&Meta::stream, &Meta::streamUTCOffsetField, 0, UTCOffset);
    setSharedInt(&Meta::stream, &Meta::streamUTCSourceField, 0, UTCSource);
  }
  int64_t Meta::getUTCOffset() const{return stream.getInt(streamUTCOffsetField);}
  uint8_t Meta::getUTCSource() const {
    return stream.getInt(streamUTCSourceField);
  }

  /*LTS-START*/
  void Meta::setMinimumFragmentDuration(uint64_t fragmentDuration){
    setSharedInt(&Meta::stream, &Meta::streamMinimumFragmentDurationField, 0, fragmentDuration);
  }
  uint64_t Meta::getMinimumFragmentDuration() const{
    uint64_t res = stream.getInt(streamMinimumFragmentDurationField);
    if (res > 0){return res;}
    return DEFAULT_FRAGMENT_DURATION;
  }
  /*LTS-END*/

  std::set<size_t> Meta::getValidTracks(bool skipEmpty) const{
    std::set<size_t> res;
    if (!(*this) && !isMemBuf){
      INFO_MSG("Shared metadata not ready yet - no tracks valid");
      return res;
    }
    uint64_t myPid = getpid();
    uint64_t firstValid = trackList.getDeleted();
    uint64_t beyondLast = trackList.getEndPos();
    for (size_t i = firstValid; i < beyondLast; i++){
      if (!(trackList.getInt(trackValidField, i) & trackValidMask)) {
        if (trackList.getInt(trackPidField, i) != myPid || !trackList.getInt(trackValidField, i)) { continue; }
      }
      if (!tracks.count(i)){continue;}
      const Track & t = tracks.at(i);
      if (!t.track.isReady()){continue;}
      if (skipEmpty){
        if (t.frames.isReady() && !t.frames.getPresent()){continue;}
        if (t.parts.isReady() && !t.parts.getPresent()){continue;}
      }
      if (ignoredPid && trackList.getInt(trackPidField, i) == ignoredPid) { continue; }
      // Remove track this is based on, if this track is encrypted
      if (trackList.getInt(trackSourceTidField, i) != INVALID_TRACK_ID &&
          std::string(trackList.getPointer(trackEncryptionField, i)) != ""){
        res.erase(trackList.getInt(trackSourceTidField, i));
      }
      res.insert(i);
    }
    return res;
  }

  std::set<size_t> Meta::getMySourceTracks(size_t pid) const{
    std::set<size_t> res;
    if (!streamPage.mapped){return res;}
    uint64_t firstValid = trackList.getDeleted();
    uint64_t beyondLast = firstValid + trackList.getPresent();
    for (size_t i = firstValid; i < beyondLast; i++){
      if (trackList.getInt(trackValidField, i) && trackList.getInt(trackPidField, i) == pid){
        res.insert(i);
      }
    }
    return res;
  }

  /// Sets the track valid field to 1, also calling markUpdated()
  void Meta::validateTrack(size_t trackIdx, uint8_t validType){
    markUpdated(trackIdx);
    setSharedInt(&Meta::trackList, &Meta::trackValidField, trackIdx, validType);
  }

  void Meta::removeEmptyTracks(){
    reloadReplacedPagesIfNeeded();
    std::set<size_t> validTracks = getValidTracks();
    for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
      if (!tracks.at(*it).parts.getPresent()){removeTrack(*it);}
    }
  }

  /// Removes the track from the memory structure and caches.
  void Meta::removeTrack(size_t trackIdx){
    if (!getValidTracks().count(trackIdx)){return;}
    if (trackInvalidateCallback) { trackInvalidateCallback(trackIdx); }
    Track &t = tracks[trackIdx];
    if (t.pages.isReady()){
      for (uint64_t i = t.pages.getDeleted(); i < t.pages.getEndPos(); i++){
        if (t.pages.getInt(t.pageAvailField, i) == 0) { continue; }
        char thisPageName[NAME_BUFFER_SIZE];
        snprintf(thisPageName, NAME_BUFFER_SIZE, SHM_TRACK_DATA, streamName.c_str(), trackIdx,
                 (uint32_t)t.pages.getInt(t.pageFirstKeyField, i));
        IPC::sharedPage p(thisPageName, 20971520);
        p.master = true;
      }
    }
    tM[trackIdx].master = true;
    tM.erase(trackIdx);
    tracks.erase(trackIdx);

    setSharedInt(&Meta::trackList, &Meta::trackValidField, trackIdx, 0);
    // A reload keeps this process's own invalid tracks loaded (see refresh), so its claim goes.
    if (trackList.getInt(trackPidField, trackIdx) == (uint64_t)getpid()) { breakClaim(trackIdx); }
  }

  /// Removes the first key from the memory structure and caches.
  bool Meta::removeFirstKey(size_t trackIdx){
    if (!isMemBuf && reloadReplacedPagesIfNeeded()) {
      MEDIUM_MSG("Metadata just got replaced, delaying deletion of key a bit");
      return false;
    }
    Track &t = tracks[trackIdx];

    // Remove the parts that go with this key
    uint64_t deletedPartCount = t.keys.getInt(t.keyPartsField, t.keys.getDeleted());
    DONTEVEN_MSG("Deleting parts: %" PRIu64 "->%" PRIu64 " del'd, %zu pres", t.parts.getDeleted(), t.parts.getDeleted()+deletedPartCount, t.parts.getPresent());
    t.parts.deleteRecords(deletedPartCount);

    // Remove the key itself
    uint64_t deletedKeyNum = t.keys.getDeleted();
    DONTEVEN_MSG("Deleting key: %" PRIu64 "->%" PRIu64 " del'd, %zu pres", deletedKeyNum, deletedKeyNum+1, t.keys.getPresent());
    t.keys.deleteRecords(1);

    // If the first fragment no longer has all keys available, delete that, too
    if (t.fragments.getInt(t.fragmentFirstKeyField, t.fragments.getDeleted()) < t.keys.getDeleted()){
      t.fragments.deleteRecords(1);
      setMissedFragments(trackIdx, getMissedFragments(trackIdx) + 1);
    }

    // Update the firstms field to match the new first timestamp
    setFirstms(trackIdx, t.keys.getInt(t.keyTimeField, t.keys.getDeleted()));

    // Delete the first page if we no longer have any keys on it, or update it otherwise
    Util::RelAccX &tPages = pages(trackIdx);
    uint32_t firstPage = tPages.getDeleted();
    uint32_t keyCount = tPages.getInt("keycount", firstPage);
    uint32_t firstKey = tPages.getInt("firstkey", firstPage);
    if (firstKey + keyCount <= deletedKeyNum + 1){
      // Delete the page if this was the last key on it
      if (tPages.getInt("avail", firstPage)){
        // Open the page itself
        char pageId[NAME_BUFFER_SIZE];
        snprintf(pageId, NAME_BUFFER_SIZE, SHM_TRACK_DATA, streamName.c_str(), trackIdx, firstKey);
        std::string pageName(pageId);
        IPC::sharedPage toErase;
        toErase.init(pageName, 0, false, false);
        // Set the master flag so that the page will be destroyed once it leaves scope
        toErase.master = true;
      }
      // Remove the page from the pages list
      tPages.deleteRecords(1);
    } else if (tPages.getInt("avail", firstPage) == 0){
      // If not, then we need to update the page's info instead
      tPages.setInt("keycount", keyCount - 1, firstPage);
      tPages.setInt("parts", tPages.getInt("parts", firstPage) - deletedPartCount, firstPage);
      tPages.setInt("firstkey", deletedKeyNum + 1, firstPage);
    }
    return true;
  }

  ///\brief Updates a meta object given a DTSC::Packet with byte position override.
  void Meta::updatePosOverride(DTSC::Packet &pack, uint64_t bpos){
    char *data;
    size_t dataLen;
    pack.getString("data", data, dataLen);
    update(pack.getTime(), pack.getInt("offset"), pack.getTrackId(), dataLen, bpos,
           pack.getFlag("keyframe"), pack.getDataLen());
  }

  ///\brief Updates a meta object given a DTSC::Packet
  void Meta::update(const DTSC::Packet &pack){
    char *data;
    size_t dataLen;
    pack.getString("data", data, dataLen);
    update(pack.getTime(), pack.getInt("offset"), pack.getTrackId(), dataLen, pack.getInt("bpos"),
           pack.getFlag("keyframe"), pack.getDataLen());
  }

  jitterTimer::jitterTimer(){
    for (int i = 0; i < 8; ++i){
      trueTime[i] = 0;
      packTime[i] = 0;
      peaks[i] = 0;
    }
    maxJitter = 120;
    lastTime = 0;
    curJitter = 0;
    x = 0;
    fromSource = false;
    sourceMs = 0;
    sourceSeenMs = 0;
    sourceSeenAt = 0;
  }

  /// Measures the next packet against `_sourceMs`, the newest source time the writer had, instead
  /// of the wall clock. Measurements against the wall clock say nothing about lateness relative to
  /// a source, so the first call starts the measurement over.
  /// The clock moves towards the source time, but no faster than the wall clock. A source that runs
  /// ahead of real time, such as a file read faster or a source catching up after a feed pause,
  /// gives the writer more than it can work through at once: the time that takes is a backlog of
  /// that burst, not lateness of its tracks.
  /// It does not move past `_reachableMs` either: the source time where the writer last had to wait
  /// for its source, plus the time since that wait ended. The wall time of the wait itself is no time
  /// the writer could have spent on source it got only afterwards.
  void jitterTimer::setSourceClock(uint64_t _sourceMs, uint64_t _reachableMs) {
    const uint64_t now = Util::bootMS();
    if (!fromSource) {
      *this = jitterTimer();
      fromSource = true;
      sourceMs = _sourceMs;
    } else if (_sourceMs < sourceSeenMs) {
      // A replaced source starts over; addPack restarts the measurement on a clock that goes back.
      sourceMs = _sourceMs;
    } else {
      sourceMs = std::max(sourceMs, std::min(std::min(_sourceMs, _reachableMs), sourceMs + (now - sourceSeenAt)));
    }
    sourceSeenMs = _sourceMs;
    sourceSeenAt = now;
  }

  uint64_t jitterTimer::addPack(uint64_t t){
    if (veryUglyJitterOverride){return veryUglyJitterOverride;}
    // A writer that wrote time t had its source up to at least t. A burst it works through faster
    // than real time would otherwise leave the source clock behind its packets, and the clock
    // catching up on the next pause of the source would read as lateness of the packets written then.
    if (fromSource && t > sourceMs) { sourceMs = std::max(sourceMs, std::min(t, sourceSeenMs)); }
    uint64_t curMs = fromSource ? sourceMs : Util::bootMS();
    // A source clock goes back when the source tracks are replaced; measure from there on.
    if (x && curMs < trueTime[(x + 1) % 8]) { x = 0; }
    if (!x){
      // First call, set the whole array to this packet
      for (int i = 0; i < 8; ++i){
        trueTime[i] = curMs;
        packTime[i] = t;
      }
      ++x;
      trueTime[x % 8] = curMs;
      packTime[x % 8] = t;
      lastTime = t;
      curJitter = 0;
    }
    if (t >= lastTime + 2500) {
      ++x;
      trueTime[x % 8] = curMs;
      packTime[x % 8] = t;
      peaks[x % 8] = curJitter;
      lastTime = t;
      curJitter = 0;

      uint64_t totJitter = 0;
      uint64_t maxPeak = 0;
      for (int i = 0; i < 8; ++i) {
        totJitter += peaks[i];
        if (peaks[i] > maxPeak) { maxPeak = peaks[i]; }
      }
      uint64_t weighted = (totJitter / 8 + maxPeak * 2) / 3 + 1;
      // Limit lowering to max 250ms per step (10% of measurement window size)
      if (maxJitter > weighted + 500) { weighted = maxJitter - 500; }
      maxJitter = (maxJitter + weighted) / 2;
      HIGH_MSG("Average peak %" PRIu64 "ms, highest peak %" PRIu64 "ms, weighted %" PRIu64 "ms. New jitter %" PRIu64
               "ms",
               totJitter / 8, maxPeak, weighted, maxJitter);
    }
    uint64_t realTime = (curMs - trueTime[(x + 1) % 8]);
    uint64_t arriTime = (t - packTime[(x + 1) % 8]);
    int64_t jitter = (realTime - arriTime);
    if (jitter < 0){
      // Negative jitter = packets arriving too soon.
      // This is... ehh... not a bad thing? I guess..?
      // if (jitter < -1000){
      //  INFO_MSG("Jitter = %" PRId64 " ms (max: %" PRIu64 ")", jitter, maxJitter);
      //}
    }else{
      // Positive jitter = packets arriving too late.
      // We need to delay playback at least by this amount to account for it.
      if ((uint64_t)jitter > maxJitter){
        if (jitter - maxJitter > 420){
          INFO_MSG("Jitter increased from %" PRIu64 " to %" PRId64 " ms", maxJitter, jitter);
        }else{
          HIGH_MSG("Jitter increased from %" PRIu64 " to %" PRId64 " ms", maxJitter, jitter);
        }
        maxJitter = (uint64_t)jitter;
      }
      if (curJitter < (uint64_t)jitter){curJitter = (uint64_t)jitter;}
    }
    return maxJitter;
  }

  /// The duration to store for a part that lasts duration ms. A 16-bit field, as a page of an
  /// older binary has, keeps the low 16 bits, which every reader of such a page restores from the
  /// key table. A wider field holds at most its largest value: the part then lasts at least that
  /// long, and Parts::getDuration restores the final part of each key from the key times.
  static uint64_t storablePartDuration(const Util::RelAccXFieldData & field, uint64_t duration, size_t track, uint64_t packTime) {
    if (field.size < 3 || field.size >= 8) { return duration; }
    const uint64_t largest = (1ull << (8 * field.size)) - 1;
    if (duration <= largest) { return duration; }
    WARN_MSG("Track %zu has a gap of %" PRIu64 " ms before %" PRIu64 " ms; its part stores %" PRIu64 " ms", track,
             duration, packTime, largest);
    return largest;
  }

  /// Updates the metadata given the packet's properties.
  void Meta::update(uint64_t packTime, int64_t packOffset, uint32_t packTrack, uint64_t packDataSize,
                    uint64_t packBytePos, bool isKeyframe, uint64_t packSendSize){
    ///\todo warning Re-Implement Ivec
    if (getLive()){
      setMinKeepAway(packTrack, theJitters[packTrack].addPack(packTime));
    }

    DONTEVEN_MSG("Updating meta with: t=%" PRIu64 ", o=%" PRId64 ", s=%" PRIu64 ", t=%" PRIu32
                 ", p=%" PRIu64,
                 packTime, packOffset, packDataSize, packTrack, packBytePos);
    if (!packSendSize){
      // time and trackID are part of the 20-byte header.
      // the container object adds 4 bytes (plus 2+namelen for each content, see below)
      // offset, if non-zero, adds 9 bytes (integer type) and 8 bytes (2+namelen)
      // bpos, if >= 0, adds 9 bytes (integer type) and 6 bytes (2+namelen)
      // keyframe, if true, adds 9 bytes (integer type) and 10 bytes (2+namelen)
      // data adds packDataSize+5 bytes (string type) and 6 bytes (2+namelen)
      packSendSize = 24 + (packOffset ? 17 : 0) + (packBytePos > 0 ? 15 : 0) +
                     (isKeyframe ? 19 : 0) + packDataSize + 11;
    }

    if ((packBytePos > 0) && !getVod()){setVod(true);}

    size_t tNumber = packTrack;
    std::map<size_t, DTSC::Track>::iterator it = tracks.find(tNumber);
    if (it == tracks.end()){
      ERROR_MSG("Could not buffer packet for track %zu: track not found", tNumber);
      return;
    }

    Track &t = it->second;
    if (packTime < getLastms(tNumber)){
      static bool warned = false;
      if (!warned){
        ERROR_MSG("Received packets for track %zu in wrong order (%" PRIu64 " < %" PRIu64
                  ") - ignoring! Further messages on HIGH level.",
                  tNumber, packTime, getLastms(tNumber));
        warned = true;
      }else{
        HIGH_MSG("Received packets for track %zu in wrong order (%" PRIu64 " < %" PRIu64
                 ") - ignoring!",
                 tNumber, packTime, getLastms(tNumber));
      }
      return;
    }

    uint64_t newPartNum = t.parts.getEndPos();
    if ((newPartNum - t.parts.getDeleted()) >= t.parts.getRCount()){
      resizeTrack(tNumber, t.fragments.getRCount(), t.keys.getRCount(), t.parts.getRCount() * 2, t.pages.getRCount(), "not enough parts");
    }
    t.parts.setInt(t.partSizeField, packDataSize, newPartNum);
    t.parts.setInt(t.partOffsetField, packOffset, newPartNum);
    // The time since the previous packet of this track; the part before it lasts this long.
    const uint64_t sincePrevious = newPartNum ? packTime - getLastms(tNumber) : 0;
    if (newPartNum){
      const uint64_t partDuration = storablePartDuration(t.partDurationField, sincePrevious, tNumber, packTime);
      t.parts.setInt(t.partDurationField, partDuration, newPartNum - 1);
      t.parts.setInt(t.partDurationField, partDuration, newPartNum);
    }else{
      t.parts.setInt(t.partDurationField, 0, newPartNum);
      setFirstms(tNumber, packTime);
    }
    t.parts.addRecords(1);

    if (getType(tNumber) == "video" && t.fpsCalc.addTime(packTime)) { setEfpks(tNumber, t.fpsCalc.fpks); }

    uint64_t newKeyNum = t.keys.getEndPos();
    if (isKeyframe || newKeyNum == 0 ||
        (getType(tNumber) != "video" && packTime >= AUDIO_KEY_INTERVAL &&
         packTime - t.keys.getInt(t.keyTimeField, newKeyNum - 1) >= AUDIO_KEY_INTERVAL)){
      //keyframe, or non-video packet beyond AUDIO_KEY_INTERVAL
      if ((newKeyNum - t.keys.getDeleted()) >= t.keys.getRCount()){
        resizeTrack(tNumber, t.fragments.getRCount(), t.keys.getRCount() * 2, t.parts.getRCount(), t.pages.getRCount(), "not enough keys");
      }
      t.keys.setInt(t.keyBposField, packBytePos, newKeyNum);
      t.keys.setInt(t.keyTimeField, packTime, newKeyNum);
      t.keys.setInt(t.keyPartsField, 0, newKeyNum);
      t.keys.setInt(t.keyDurationField, 0, newKeyNum);
      t.keys.setInt(t.keySizeField, 0, newKeyNum);
      t.keys.setInt(t.keyNumberField, newKeyNum, newKeyNum);
      if (newKeyNum){
        t.keys.setInt(t.keyFirstPartField,
                      t.keys.getInt(t.keyFirstPartField, newKeyNum - 1) +
                          t.keys.getInt(t.keyPartsField, newKeyNum - 1),
                      newKeyNum);
        // Update duration of previous key too
        uint64_t prevKeyDuration = packTime - t.keys.getInt(t.keyTimeField, newKeyNum - 1);
        t.keys.setInt(t.keyDurationField, prevKeyDuration, newKeyNum - 1);
        // if (prevKeyDuration) {
        //   setEfpks(tNumber, (t.keys.getInt(t.keyPartsField, newKeyNum - 1) * 1000000) / prevKeyDuration);
        // }
      }else{
        t.keys.setInt(t.keyFirstPartField, 0, newKeyNum);
      }
      t.keys.addRecords(1);
      t.track.setInt(t.trackFirstmsField, t.keys.getInt(t.keyTimeField, t.keys.getDeleted()));

      uint64_t newFragNum = t.fragments.getEndPos();
      if (newFragNum == 0 ||
          (packTime >= getMinimumFragmentDuration() &&
           (packTime - getMinimumFragmentDuration()) >=
               t.keys.getInt(t.keyTimeField, t.fragments.getInt(t.fragmentFirstKeyField, newFragNum - 1)))){
        if ((newFragNum - t.fragments.getDeleted()) >= t.fragments.getRCount()){
          resizeTrack(tNumber, t.fragments.getRCount() * 2, t.keys.getRCount(), t.parts.getRCount(), t.pages.getRCount(), "not enough frags");
        }
        if (newFragNum){
          t.fragments.setInt(t.fragmentDurationField,
                             packTime - t.keys.getInt(t.keyTimeField, t.fragments.getInt(t.fragmentFirstKeyField,
                                                                                         newFragNum - 1)),
                             newFragNum - 1);

          uint64_t totalBytes = 0;
          uint64_t totalDuration = 0;

          for (size_t fragIdx = t.fragments.getStartPos(); fragIdx < newFragNum; fragIdx++){
            totalBytes += t.fragments.getInt(t.fragmentSizeField, fragIdx);
            totalDuration += t.fragments.getInt(t.fragmentDurationField, fragIdx);
          }
          setBps(tNumber, (totalDuration ? (totalBytes * 1000) / totalDuration : 0));

          setMaxBps(tNumber, std::max(getMaxBps(tNumber),
                                      (t.fragments.getInt(t.fragmentSizeField, newFragNum - 1) * 1000) /
                                          t.fragments.getInt(t.fragmentDurationField, newFragNum - 1)));
        }
        t.fragments.setInt(t.fragmentFirstKeyField, newKeyNum, newFragNum);
        t.fragments.setInt(t.fragmentDurationField, 0, newFragNum);
        t.fragments.setInt(t.fragmentSizeField, 0, newFragNum);
        t.fragments.setInt(t.fragmentKeysField, 1, newFragNum);
        t.fragments.setInt(t.fragmentFirstKeyField, t.keys.getInt(t.keyNumberField, newKeyNum), newFragNum);
        t.fragments.addRecords(1);
      }else{
        t.fragments.setInt(t.fragmentKeysField,
                           t.fragments.getInt(t.fragmentKeysField, newFragNum - 1) + 1, newFragNum - 1);
      }
    }else{
      //not a keyframe
      uint64_t lastKeyNum = t.keys.getEndPos() - 1;
      t.keys.setInt(t.keyDurationField, t.keys.getInt(t.keyDurationField, lastKeyNum) + sincePrevious, lastKeyNum);
    }

    uint64_t lastKeyNum = t.keys.getEndPos() - 1;
    t.keys.setInt(t.keyPartsField, t.keys.getInt(t.keyPartsField, lastKeyNum) + 1, lastKeyNum);
    t.keys.setInt(t.keySizeField, t.keys.getInt(t.keySizeField, lastKeyNum) + packSendSize, lastKeyNum);
    uint64_t lastFragNum = t.fragments.getEndPos() - 1;
    t.fragments.setInt(t.fragmentSizeField,
                       t.fragments.getInt(t.fragmentSizeField, lastFragNum) + packDataSize, lastFragNum);
    // Until its first fragment closes a track has no measured bitrate; a single long GOP (or a short
    // VOD that is one GOP) never closes it. Once that open fragment spans a second its average is
    // the bitrate, unless one is known already (a VOD header's). A closed fragment replaces it.
    if (t.fragments.getEndPos() - t.fragments.getDeleted() == 1 && (!getBps(tNumber) || t.bpsFromOpenFragment)) {
      const uint64_t fragStart = t.keys.getInt(t.keyTimeField, t.fragments.getInt(t.fragmentFirstKeyField, lastFragNum));
      if (packTime >= fragStart + 1000) {
        setBps(tNumber, t.fragments.getInt(t.fragmentSizeField, lastFragNum) * 1000 / (packTime - fragStart));
        t.bpsFromOpenFragment = true;
      }
    } else {
      t.bpsFromOpenFragment = false;
    }
    t.track.setInt(t.trackLastmsField, packTime);
    t.track.setInt(t.trackNowmsField, packTime);
    markUpdated(tNumber);
  }

  /// Prints the metadata and tracks in human-readable format
  std::string Meta::toPrettyString() const{
    std::stringstream r;
    r << "Metadata for stream " << streamName << std::endl;
    r << stream.toPrettyString();
    for (std::map<size_t, Track>::const_iterator it = tracks.begin(); it != tracks.end(); it++){
      r << "  Track " << it->first << ": " << it->second.track.toPrettyString() << std::endl;
    }
    return r.str();
  }

  /// Loops over the active tracks, returning the index of the track with the given ID for the given
  /// process.
  size_t Meta::trackIDToIndex(size_t trackID, size_t pid) const{
    for (size_t i = 0; i < trackList.getPresent(); i++){
      if (pid && trackList.getInt(trackPidField, i) != pid){continue;}
      if (trackList.getInt(trackIdField, i) == trackID){return i;}
    }
    return INVALID_TRACK_ID;
  }

  /// Returns a pretty-printed (optionally unique) name for the given track
  std::string Meta::getTrackIdentifier(size_t idx, bool unique) const{
    std::stringstream result;
    std::string type = getType(idx);
    if (type == ""){
      result << "metadata_" << idx;
      return result.str();
    }
    result << type << "_";
    result << getCodec(idx) << "_";
    if (type == "audio"){
      result << getChannels(idx) << "ch_";
      result << getRate(idx) << "hz";
    }else if (type == "video"){
      result << getWidth(idx) << "x" << getHeight(idx) << "_";
      result << (double)getFpks(idx) / 1000 << "fps";
    }
    if (getLang(idx) != "" && getLang(idx) != "und"){result << "_" << getLang(idx);}
    if (unique){result << "_" << idx;}
    return result.str();
  }

  /// The controller's systemBoot setting. Callers convert per packet, and reading the global
  /// configuration maps its shared page each time, so the value is reread at most once a second.
  static uint64_t globalSystemBoot() {
    thread_local uint64_t cachedBoot = 0;
    thread_local uint64_t cachedAtMs = 0;
    const uint64_t now = Util::bootMS();
    if (!cachedBoot || now < cachedAtMs || now >= cachedAtMs + 1000) {
      cachedBoot = Util::getGlobalConfig("systemBoot").asInt();
      cachedAtMs = now;
    }
    return cachedBoot;
  }

  uint64_t Meta::packetTimeToUnixMs(uint64_t pktTime, uint64_t systemBoot) const{
    if (getUTCOffset()){
      return pktTime + getUTCOffset();
    }
    if (getLive()){
      // Grab system boot time from global config file if possible
      if (!systemBoot) { systemBoot = globalSystemBoot(); }
      // fall back to local calculation if loading from global config fails
      if (!systemBoot){systemBoot = (Util::unixMS() - Util::bootMS());}
      return pktTime + systemBoot + getBootMsOffset();
    }
    return 0;
  }

  uint64_t Meta::unixMsToPacketTime(uint64_t unixTime, uint64_t systemBoot) const{
    if (getUTCOffset()){
      return unixTime - getUTCOffset();
    }
    if (getLive()){
      // Grab system boot time from global config file if possible
      if (!systemBoot) { systemBoot = globalSystemBoot(); }
      // fall back to local calculation if loading from global config fails
      if (!systemBoot){systemBoot = (Util::unixMS() - Util::bootMS());}
      return unixTime - (systemBoot + getBootMsOffset());
    }
    return 0;
  }

  const Util::RelAccX &Meta::parts(size_t idx) const{return tracks.at(idx).parts;}
  Util::RelAccX &Meta::keys(size_t idx){return tracks.at(idx).keys;}
  const Util::RelAccX &Meta::keys(size_t idx) const{return tracks.at(idx).keys;}

  const Keys Meta::getKeys(size_t trackIdx, bool applyLimiter) const {
    const Track & t = tracks.at(trackIdx);
    DTSC::Keys k(t);
    if (applyLimiter && isLimited) {
      const uint64_t shift = getLimiterShift(trackIdx);
      if (t.frames.isReady()) {
        k.applyLimiter(limitShifted(limitMin, shift), limitShifted(limitMax, shift));
      } else {
        k.applyLimiter(limitShifted(limitMin, shift), limitShifted(limitMax, shift), DTSC::Parts(t.parts, t.keys));
      }
    }
    return k;
  }

  frameRateCalculator::frameRateCalculator() {
    dataPoints = 0;
    fpks = 0;
  }

  /// Calculates fpks based on frame timings. Returns true whenever the (estimated) frame rate changes.
  bool frameRateCalculator::addTime(uint64_t t) {
    // We want 0.01 FPS precision around 30 and 60 FPS
    // We want 0.1 FPS precision everywhere else under 500 FPS
    // We want 1 FPS precision over 1000 FPS.
    // To calculate the needed frames for our wanted precision: (rate^2) / 5
    // (or use 50 instead of 5 for 0.1 FPS, or 500 instead of 5 for 1 FPS)

    // Ensure 5k data points fit: this is needed for 0.1 FPS precision at 500 FPS, our theoretical maximum wanted precision.
    if (data.size() < sizeof(uint64_t) * 5000) {
      data.allocate(sizeof(uint64_t) * 5000);
      data.append(0, data.rsize() - data.size());
    }

    uint64_t *times = (uint64_t *)(char *)data;

    // Ensure time never stalls or flows backwards. This is technically wrong, but we can't do any calculations otherwise.
    if (dataPoints && times[(dataPoints - 1) % 5000] >= t) { return false; }

    times[dataPoints % 5000] = t;
    ++dataPoints;

    if (dataPoints <= 1) { return false; }

    // Seed the fpks for the initial calculation (single-frame estimate)
    if (!fpks) { fpks = 1000000 * (dataPoints - 1) / (t - times[0]); }

    // Calculate how many frames we need to be precise
    size_t fps = fpks / 1000; // round to whole FPS
    size_t neededFrames = (fps * fps) / ((fps < 65) ? 5 : ((fps < 500) ? 50 : 500));
    if (neededFrames < 2) { neededFrames = 2; }

    // Less than needed frames? Update current estimate based on received frames so far.
    if (dataPoints < neededFrames) {
      uint64_t fpksOld = fpks;
      fpks = 1000000 * (dataPoints - 1) / (t - times[0]);
      if (fpks != fpksOld) {
        DONTEVEN_MSG("FPS calculation %zu%%: %" PRIu64 " fpks", (size_t)(dataPoints * 100 / neededFrames), fpks);
      }
      return false;
    }

    // Okay, we know we have a frame rate with the precision we want.
    // Reduce the shown decimals to our precision level, since we don't want to make it look like there is more
    // precision than there actually is.
    uint64_t fpksOld = fpks;
    fpks = 1000000 * (neededFrames - 1) / (t - times[(dataPoints - neededFrames) % 5000]);
    if (fps < 65) {
      fpks = (uint64_t)((fpks + 5) / 10) * 10;
    } else if (fps < 500) {
      fpks = (uint64_t)((fpks + 50) / 100) * 100;
    } else {
      fpks = (uint64_t)((fpks + 500) / 1000) * 1000;
    }
    if (!precise) {
      precise = true;
      HIGH_MSG("Frame rate calculated: %" PRIu64 " fpks", fpks);
      return true;
    }
    if (fpksOld != fpks) {
      int64_t diff = fpksOld - fpks;
      if (diff < 3000 && diff > -3000) {
        HIGH_MSG("Frame rate change: %" PRIu64 " -> %" PRIu64 " fpks", fpksOld, fpks);
      } else {
        INFO_MSG("Frame rate change: %" PRIu64 " -> %" PRIu64 " fpks", fpksOld, fpks);
      }
      return true;
    } else {
      return false;
    }
  }

  void Meta::storeFrame(size_t trackIdx, uint64_t time, const char * data, size_t dataSize){
    Track & t = tracks.at(trackIdx);

    if (time < getLastms(trackIdx)){
      static bool warned = false;
      if (!warned){
        ERROR_MSG("Received packets for track %zu in wrong order (%" PRIu64 " < %" PRIu64
                  ") - ignoring! Further messages on HIGH level.",
                  trackIdx, time, getLastms(trackIdx));
        warned = true;
      }else{
        HIGH_MSG("Received packets for track %zu in wrong order (%" PRIu64 " < %" PRIu64
                 ") - ignoring!",
                 trackIdx, time, getLastms(trackIdx));
      }
      return;
    }

    uint64_t endPos = t.frames.getEndPos();
    if (!endPos){
      setFirstms(trackIdx, time);
    }
    if ((endPos - t.frames.getDeleted()) >= t.frames.getRCount()){
      t.frames.deleteRecords(1);
      setFirstms(trackIdx, t.frames.getInt(t.framesTimeField, t.frames.getDeleted()));
    }
    t.frames.setInt(t.framesTimeField, time, endPos);
    if (t.framesDataField.size < dataSize){dataSize = t.framesDataField.size;}
    if (dataSize) { memcpy(t.frames.getPointer(t.framesDataField, endPos), data, dataSize); }
    t.frames.addRecords(1);

    setMinKeepAway(trackIdx, theJitters[trackIdx].addPack(time));
    t.track.setInt(t.trackLastmsField, time);
    t.track.setInt(t.trackNowmsField, time);
    if (t.fpsCalc.addTime(time)) { t.track.setInt(t.trackEfpksField, t.fpsCalc.fpks); }
    markUpdated(trackIdx);
  }

  const Util::RelAccX &Meta::fragments(size_t idx) const{return tracks.at(idx).fragments;}
  const Util::RelAccX &Meta::pages(size_t idx) const{return tracks.at(idx).pages;}
  Util::RelAccX &Meta::pages(size_t idx){return tracks.at(idx).pages;}

  /// Starts every track's jitter measurement over from the next packet. An input calls this after
  /// it deliberately left its source unread: the packets it then reads arrive late by the length
  /// of that wait, which is not network jitter and must not push readers away from the live point.
  void Meta::restartJitter() {
    theJitters.clear();
  }

  /// Starts the jitter measurement of one track over from its next packet. An input calls this when
  /// it takes up a track again after its source went silent for it: the next packet arrives late by
  /// that silence, which says nothing about how late packets arrive while the source sends.
  void Meta::restartJitter(size_t trackIdx) {
    theJitters.erase(trackIdx);
  }

  /// Measures the jitter of a track from its next packet on against `sourceMs`, the newest time of
  /// the source its writer had available, instead of the wall clock. `reachableMs` limits how far
  /// that clock moves, see jitterTimer::setSourceClock().
  void Meta::setJitterSourceClock(size_t trackIdx, uint64_t sourceMs, uint64_t reachableMs) {
    theJitters[trackIdx].setSourceClock(sourceMs, reachableMs);
  }

  /// Wipes internal structures, also marking as outdated and deleting memory structures if in
  /// master mode.
  void Meta::clear(){
    theJitters.clear();
    if (isMemBuf){
      isMemBuf = false;
      free(streamMemBuf);
      streamMemBuf = 0;
      for (std::map<size_t, char *>::iterator it = tMemBuf.begin(); it != tMemBuf.end(); it++){
        free(it->second);
      }
      tMemBuf.clear();
      sizeMemBuf.clear();
      processOutputs = Util::RelAccX();
      free(processOutputsMemBuf);
      processOutputsMemBuf = 0;
    }else if (isMaster){
      IPC::semaphore trackLock;
      if (streamName.size()){
        char pageName[NAME_BUFFER_SIZE];
        snprintf(pageName, NAME_BUFFER_SIZE, SEM_TRACKLIST, streamName.c_str());
        trackLock.open(pageName, O_CREAT|O_RDWR, ACCESSPERMS, 1);
        trackLock.tryWaitOneSecond();
      }
      // The exit flag goes on the newest list page, which another process may have grown.
      switchToReplacedStreamPage();
      std::set<size_t> toRemove;
      for (std::map<size_t, IPC::sharedPage>::iterator it = tM.begin(); it != tM.end(); it++){
        if (!it->second.mapped){continue;}
        toRemove.insert(it->first);
      }
      for (std::set<size_t>::iterator it = toRemove.begin(); it != toRemove.end(); it++){
        removeTrack(*it);
      }
      if (streamPage.mapped && stream.isReady()){stream.setExit();}
      streamPage.master = true;
      processOutputsPage.master = true;
      if (streamName.size()){
        //Wipe tracklist semaphore. This is not done anywhere else in the codebase.
        trackLock.unlink();
      }
    }
    stream = Util::RelAccX();
    trackList = Util::RelAccX();
    streamPage.close();
    replacementGivenUp = false;
    processOutputs = Util::RelAccX();
    processOutputsPage.close();
    if (trackInvalidateCallback) {
      for (auto & t : tracks) { trackInvalidateCallback(t.first); }
    }
    tM.clear();
    tracks.clear();
    isMaster = true;
    streamName = "";
  }

  /// Makes a minimally-sized copy of the given Meta object.
  /// Only used internally by the remap() function.
  void Meta::minimalFrom(const DTSC::Meta &src){
    clear();
    sBufMem();
    streamInit();
    stream.flowFrom(src.stream);

    for (int i = 0; i < src.trackList.getPresent(); i++){
      Track &t = tracks[i];
      tMemBuf[i] = (char *)malloc(SHM_STREAM_TRACK_LEN);
      sizeMemBuf[i] = SHM_STREAM_TRACK_LEN;
      memset(tMemBuf[i], 0, SHM_STREAM_TRACK_LEN);
      t.track = Util::RelAccX(tMemBuf[i], false);
      initializeTrack(t);
      t.track.flowFrom(src.tracks.at(i).track);
      t.track.setReady();
    }
  }

  /// Re-maps the current Meta object by making a minimal copy in a temporary object, then flowing
  /// the current object from the temporary object. Not currently used by anything...?
  void Meta::remap(const std::string &_streamName){
    Meta M;
    M.minimalFrom(*this);

    reInit(_streamName.size() ? _streamName : streamName);

    stream.flowFrom(M.stream);
    for (size_t i = 0; i < M.trackList.getPresent(); i++){
      Track &t = tracks[i];

      char pageName[NAME_BUFFER_SIZE];
      snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_TM, streamName.c_str(), getpid(), i);

      tM[i].init(pageName, SHM_STREAM_TRACK_LEN, true);
      tM[i].master = false;

      t.track = Util::RelAccX(tM[i].mapped, false);
      initializeTrack(t);
      t.track.flowFrom(M.tracks[i].track);
      t.track.setReady();
    }
  }

  ///\brief Determines the "packed" size of a Meta object
  uint64_t Meta::getSendLen(bool skipDynamic, std::set<size_t> selectedTracks, bool reID) const {
    if (selectedTracks.empty()) { selectedTracks = getValidTracks(); }
    uint64_t dataLen = 34; // + (merged ? 17 : 0) + (bufferWindow ? 24 : 0) + 21;
    if (getVod()){dataLen += 14;}
    if (getLive()){dataLen += 15;}
    if (getLive() || getUTCOffset()){dataLen += 19;} // unixzero field
    for (const auto & it : tracks) {
      if (selectedTracks.count(it.first)) {
        dataLen += (124 + getInit(it.first).size() + getCodec(it.first).size() + getType(it.first).size() +
                    getTrackIdentifier(it.first, true).size());
        if (!skipDynamic){
          dataLen += ((it.second.fragments.getPresent() * DTSH_FRAGMENT_SIZE) + 16);
          dataLen += ((it.second.keys.getPresent() * DTSH_KEY_SIZE) + 11);
          dataLen += ((it.second.keys.getPresent() * 4) + 15);
          dataLen += ((it.second.parts.getPresent() * DTSH_PART_SIZE) + 12);
          //          dataLen += ivecs.size() * 8 + 12; /*LTS*/
          if (it.second.track.getInt("missedFrags")) { dataLen += 23; }
        }
        if (reID && getSourceTrack(it.first) != INVALID_TRACK_ID) { dataLen += 17; }
        std::string lang = getLang(it.first);
        if (lang.size() && lang != "und"){dataLen += 11 + lang.size();}
        if (getType(it.first) == "audio") {
          dataLen += 49;
          if (getCodecDelay(it.first)) { dataLen += 21; }
        } else if (getType(it.first) == "video") {
          dataLen += 100;
        }
      }
    }
    /*
    if (sourceURI.size()){
      dataLen += 13 + sourceURI.size();
    }
    */
    return dataLen + 8; // add 8 bytes header
  }

  ///\brief Converts a short to a char*
  inline char *c16(short input){
    static char result[2];
    Bit::htobs(result, input);
    return result;
  }

  ///\brief Converts a short to a char*
  inline char *c24(int input){
    static char result[3];
    Bit::htob24(result, input);
    return result;
  }

  ///\brief Converts an integer to a char*
  inline char *c32(int input){
    static char result[4];
    Bit::htobl(result, input);
    return result;
  }

  ///\brief Converts a long long to a char*
  inline char *c64(long long int input){
    static char result[8];
    Bit::htobll(result, input);
    return result;
  }

  /// Converts the current Meta object to JSON format
  void Meta::toJSON(JSON::Value & res, bool skipDynamic, bool tracksOnly, bool privateData) const {
    res.null();
    if (!skipDynamic){
      WARN_MSG("Skipping dynamic stuff even though skipDynamic is set to false");
    }
    uint64_t jitter = 0;
    bool bframes = false;
    uint8_t oldMask = trackValidMask;
    if (privateData) { trackValidMask = TRACK_VALID_ALL; }
    std::set<size_t> validTracks = getValidTracks();
    trackValidMask = oldMask;
    for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
      JSON::Value &trackJSON = res["tracks"][getTrackIdentifier(*it, true)];
      std::string type = getType(*it);

      trackJSON["codec"] = getCodec(*it);
      trackJSON["codecstring"] = Util::codecString(getCodec(*it), getInit(*it));
      trackJSON["type"] = type;
      trackJSON["idx"] = (uint64_t)*it;
      trackJSON["trackid"] = (uint64_t)getID(*it);
      trackJSON["init"] = getInit(*it);
      trackJSON["init"].raw();
      trackJSON["firstms"] = getFirstms(*it);
      trackJSON["lastms"] = getLastms(*it);
      trackJSON["nowms"] = getNowms(*it);
      trackJSON["bps"] = getBps(*it);
      trackJSON["maxbps"] = getMaxBps(*it);
      if (privateData) {
        size_t src = getSourceTrack(*it);
        if (src != INVALID_TRACK_ID) { trackJSON["source"] = src; }
        trackJSON["pid"] = trackList.getInt(trackPidField, *it);
        trackJSON["mask"] = trackList.getInt(trackValidField, *it);
      }
      if (!skipDynamic && getLive()){
        if (getMissedFragments(*it)){trackJSON["missed_frags"] = getMissedFragments(*it);}
      }
      uint64_t trkJitter = getMinKeepAway(*it);
      if (trkJitter){
        trackJSON["jitter"] = trkJitter;
        if (trkJitter > jitter){jitter = trkJitter;}
      }

      if (getLang(*it) != "" && getLang(*it) != "und") {
        trackJSON["lang"] = getLang(*it);
        trackJSON["language"] = Encodings::ISO639::decode(trackJSON["lang"].asStringRef());
      }
      if (type == "audio"){
        trackJSON["rate"] = getRate(*it);
        trackJSON["size"] = getSize(*it);
        trackJSON["channels"] = getChannels(*it);
        if (getCodecDelay(*it)) { trackJSON["codecdelay"] = getCodecDelay(*it); }
      }else if (type == "video"){
        trackJSON["width"] = getWidth(*it);
        trackJSON["height"] = getHeight(*it);
        if (getRotation(*it)) { trackJSON["rotation"] = getRotation(*it); }
        if (getMirror(*it)) { trackJSON["mirror"] = true; }
        trackJSON["fpks"] = getFpks(*it);
        trackJSON["efpks"] = getEfpks(*it);
        trackJSON["fps"] = getFpks(*it) / 1000.0;
        trackJSON["efps"] = getEfpks(*it) / 1000.0;
        if (hasBFrames(*it)){
          bframes = true;
          trackJSON["bframes"] = 1;
        }
        if (getCodec(*it) == "H264"){
          MP4::AVCC avccbox;
          avccbox.setPayload(getInit(*it));
          h264::spsUnit sps(avccbox.getSPS(), avccbox.getSPSLen());
          trackJSON["h264_level"] = sps.level();
          trackJSON["h264_profile"] = sps.profile();
          trackJSON["h264_chroma"] = sps.chroma();
        }
        if (privateData) {
          if (hasEmbeddedFrames(*it)) {
            uint32_t shrtest_prt = 0xFFFFFFFFul;
            uint32_t longest_prt = 0;
            DTSC::Keys Mkeys(getKeys(*it));
            uint32_t firstKey = Mkeys.getFirstValid();
            uint32_t endKey = Mkeys.getEndValid();
            uint64_t prevTime = 0;
            for (uint32_t k = firstKey; k + 1 < endKey; k++) {
              uint64_t kTime = Mkeys.getTime(k);
              if (k != firstKey) {
                uint32_t dur = kTime - prevTime;
                if (dur > longest_prt) { longest_prt = dur; }
                if (dur < shrtest_prt) { shrtest_prt = dur; }
              }
              prevTime = kTime;
            }
            trackJSON["keys"]["ms_min"] = shrtest_prt;
            trackJSON["keys"]["ms_max"] = longest_prt;
            trackJSON["keys"]["frame_ms_min"] = shrtest_prt;
            trackJSON["keys"]["frame_ms_max"] = longest_prt;
            trackJSON["keys"]["frames_min"] = 1;
            trackJSON["keys"]["frames_max"] = 1;
          } else {
            uint32_t shrtest_key = 0xFFFFFFFFul;
            uint32_t longest_key = 0;
            uint32_t shrtest_prt = 0xFFFFFFFFul;
            uint32_t longest_prt = 0;
            uint32_t shrtest_cnt = 0xFFFFFFFFul;
            uint32_t longest_cnt = 0;
            DTSC::Keys Mkeys(getKeys(*it));
            uint32_t firstKey = Mkeys.getFirstValid();
            uint32_t endKey = Mkeys.getEndValid();
            for (uint32_t k = firstKey; k + 1 < endKey; k++) {
              uint64_t kDur = Mkeys.getDuration(k);
              uint64_t kParts = Mkeys.getParts(k);
              if (!kDur) { continue; }
              if (kDur > longest_key) { longest_key = kDur; }
              if (kDur < shrtest_key) { shrtest_key = kDur; }
              if (kParts > longest_cnt) { longest_cnt = kParts; }
              if (kParts < shrtest_cnt) { shrtest_cnt = kParts; }
              if ((kDur / kParts) > longest_prt) { longest_prt = (kDur / kParts); }
              if ((kDur / kParts) < shrtest_prt) { shrtest_prt = (kDur / kParts); }
            }
            trackJSON["keys"]["ms_min"] = shrtest_key;
            trackJSON["keys"]["ms_max"] = longest_key;
            trackJSON["keys"]["frame_ms_min"] = shrtest_prt;
            trackJSON["keys"]["frame_ms_max"] = longest_prt;
            trackJSON["keys"]["frames_min"] = shrtest_cnt;
            trackJSON["keys"]["frames_max"] = longest_cnt;
            if (longest_prt > 500) {
              trackJSON["issues"].append("unstable connection (" + std::to_string(longest_prt) + "ms frame)!");
            }
            if (shrtest_cnt < 6) {
              trackJSON["issues"].append("unstable connection (" + std::to_string(shrtest_cnt) + " frame(s) in key)!");
            }
            if (longest_key > shrtest_key * 1.30) {
              trackJSON["issues"].append("unstable key interval (" +
                                         std::to_string(((longest_key / shrtest_key) - 1) * 100) + "% variance)!");
            }
          }
        }
        if (getCodec(*it) == "HEVC") {
          h265::initData hevcInit(getInit(*it));
          h265::metaInfo mInfo = hevcInit.getMeta();
          trackJSON["h265_level"] = mInfo.level();
          trackJSON["h265_profile"] = mInfo.profile();
          trackJSON["h265_tier"] = mInfo.tier();
        }
      }
    }
    if (tracksOnly){
      JSON::Value v = res["tracks"];
      res = v;
      return;
    }
    if (jitter){res["jitter"] = jitter;}
    res["bframes"] = bframes?1:0;
    if (getMaxKeepAway()){res["maxkeepaway"] = getMaxKeepAway();}
    if (getLive()){
      res["live"] = 1u;
      if (getVod()) {
        res["type"] = "live+vod";
        res["vod"] = 1u;
      } else {
        res["type"] = "live";
      }
    }else{
      res["vod"] = 1u;
      res["type"] = "vod";
    }
    if (getLive()) {
      if (getUTCOffset()) {
        res["unixoffset"] = getUTCOffset();
      } else {
        res["unixoffset"] = getBootMsOffset() + (Util::unixMS() - Util::bootMS());
      }
    } else {
      if (getUTCOffset()) { res["unixoffset"] = getUTCOffset(); }
    }
    res["version"] = DTSH_VERSION;
    if (getBufferWindow()){res["buffer_window"] = getBufferWindow();}
    if (getSource() != ""){res["source"] = getSource();}
  }

  /// Returns why a DTSH file cannot hold the index of a track, or an empty string when it can. A DTSH
  /// file holds part offsets in 24 bits, and of the key counts of fragments, the durations and part
  /// counts of keys and the sizes of parts only the low bits that restoreDtshIndex restores the rest
  /// of. The index is checked by restoring every value it would store from what it stores.
  static std::string dtshUnrestorable(const Meta & M, size_t idx) {
    const Util::RelAccX & fragments = M.fragments(idx);
    const Util::RelAccX & keys = M.keys(idx);
    const Util::RelAccX & parts = M.parts(idx);
    if (!fragments.isReady() || !keys.isReady() || !parts.isReady()) { return ""; }
    const size_t fragBegin = fragments.getStartPos();
    const size_t keyBegin = keys.getStartPos();
    const size_t partBegin = parts.getStartPos();
    DtshIndex full;
    full.lastms = M.getLastms(idx);
    for (size_t i = fragBegin; i < fragBegin + fragments.getPresent(); ++i) {
      full.fragKeys.push_back(fragments.getInt("keys", i));
      full.fragFirstKey.push_back(fragments.getInt("firstkey", i));
    }
    for (size_t i = keyBegin; i < keyBegin + keys.getPresent(); ++i) {
      full.keyDuration.push_back(keys.getInt("duration", i));
      full.keyNumber.push_back(keys.getInt("number", i));
      full.keyParts.push_back(keys.getInt("parts", i));
      full.keyTime.push_back(keys.getInt("time", i));
      full.keySize.push_back(keys.getInt("size", i));
    }
    char reason[160];
    for (size_t i = partBegin; i < partBegin + parts.getPresent(); ++i) {
      full.partSize.push_back(parts.getInt("size", i));
      full.partDuration.push_back(parts.getInt("duration", i));
      const int64_t partOffset = parts.getInt("offset", i);
      if (partOffset < -0x800000 || partOffset > 0x7FFFFF) {
        snprintf(reason, sizeof(reason), "part %zu has an offset of %" PRId64 " ms", i, partOffset);
        return reason;
      }
    }
    DtshIndex stored = full;
    for (uint64_t & v : stored.fragKeys) { v &= 0xFF; }
    for (uint64_t & v : stored.keyDuration) { v &= 0xFFFFFF; }
    for (uint64_t & v : stored.keyNumber) { v &= 0xFFFFFFFF; }
    for (uint64_t & v : stored.keyParts) { v &= 0xFFFF; }
    for (uint64_t & v : stored.keySize) { v &= 0xFFFFFFFF; }
    for (uint64_t & v : stored.partSize) { v &= 0xFFFFFF; }
    for (uint64_t & v : stored.partDuration) { v &= 0xFFFFFF; }
    restoreDtshIndex(stored);
    for (size_t i = 0; i < full.fragKeys.size(); ++i) {
      if (stored.fragKeys[i] != full.fragKeys[i]) {
        snprintf(reason, sizeof(reason), "fragment %zu holds %" PRIu64 " keys", fragBegin + i, full.fragKeys[i]);
        return reason;
      }
    }
    for (size_t i = 0; i < full.keyTime.size(); ++i) {
      if (stored.keyParts[i] != full.keyParts[i]) {
        snprintf(reason, sizeof(reason), "key %zu holds %" PRIu64 " parts", keyBegin + i, full.keyParts[i]);
        return reason;
      }
      if (stored.keyDuration[i] != full.keyDuration[i]) {
        snprintf(reason, sizeof(reason), "key %zu lasts %" PRIu64 " ms", keyBegin + i, full.keyDuration[i]);
        return reason;
      }
    }
    for (size_t i = 0; i < full.partSize.size(); ++i) {
      if (stored.partSize[i] != full.partSize[i]) {
        snprintf(reason, sizeof(reason), "part %zu holds %" PRIu64 " bytes", partBegin + i, full.partSize[i]);
        return reason;
      }
    }
    return "";
  }

  /// Writes the current Meta object in DTSH format to the given uri
  void Meta::toFile(const std::string &uri) const{
    for (size_t idx : getValidTracks()) {
      const std::string reason = dtshUnrestorable(*this, idx);
      if (reason.size()) {
        // Without a header file the input reads its whole source on every boot; this process says
        // so once for each header file.
        static std::set<std::string> reported;
        if (reported.insert(uri).second) {
          ERROR_MSG("Not writing header file %s of stream %s: in track %zu, %s, which a DTSH file cannot hold; the "
                    "input reads its source again on every boot",
                    HTTP::logTarget(uri).c_str(), streamName.c_str(), idx, reason.c_str());
        }
        return;
      }
    }
    const HTTP::URL target = HTTP::localURIResolver().link(uri);
    if (!target.isLocalPath()) {
      Socket::Connection outFile;
      if (!Util::externalWriter(uri, outFile, false)) { return; }
      if (outFile) {
        send(outFile, false, getValidTracks(), false);
        Util::finishExternalWriter(uri, outFile);
      }
      return;
    }
    // Inputs trust a header file they can read and regenerating one means reading the whole
    // source, so a local header only ever appears whole: it is written under a name of this
    // process and renamed over the header once all of it is written. A reader, a crash or a
    // second input generating the same header at the same time then never leaves a partial one.
    const std::string path = target.getFilePath();
    const std::string staged = path + ".tmp." + std::to_string(getpid());
    Socket::Connection outFile;
    if (!Util::externalWriter(staged, outFile, false)) { return; }
    bool written = false;
    if (outFile) {
      send(outFile, false, getValidTracks(), false);
      written = outFile;
    }
    outFile.close();
    if (!written) {
      WARN_MSG("Could not write header file %s", path.c_str());
      unlink(staged.c_str());
      return;
    }
    if (rename(staged.c_str(), path.c_str())) {
      WARN_MSG("Could not move header file into place at %s: %s", path.c_str(), strerror(errno));
      unlink(staged.c_str());
    }
  }

  /// Collects the many small field writes of a DTSH header into blocks, so a
  /// chunked HTTP upload carries a few large chunks instead of one per field.
  class DTSHBlockWriter {
    public:
      explicit DTSHBlockWriter(Socket::Connection & sock) : sock(sock) {}
      ~DTSHBlockWriter() { flush(); }
      void SendNow(const char *data, size_t len) {
        buffer.append(data, len);
        if (buffer.size() >= 65536) { flush(); }
      }
      void SendNow(const char *data) { SendNow(data, strlen(data)); }
      void SendNow(const std::string & data) { SendNow(data.data(), data.size()); }
      void flush() {
        if (!buffer.size()) { return; }
        sock.SendNow(buffer);
        buffer.clear();
      }

    private:
      Socket::Connection & sock;
      std::string buffer;
  };

  /// Sends the current Meta object through a socket in DTSH format
  void Meta::send(Socket::Connection & sock, bool skipDynamic, std::set<size_t> selectedTracks, bool reID) const {
    if (selectedTracks.empty()) { selectedTracks = getValidTracks(); }
    DTSHBlockWriter conn(sock);
    std::string lVars;
    size_t lVarSize = 0;
    if (inputLocalVars.size()){
      lVars = inputLocalVars.toString();
      lVarSize = 2 + 14 + 5 + lVars.size();
    }

    conn.SendNow(DTSC::Magic_Header, 4);
    conn.SendNow(c32(lVarSize + getSendLen(skipDynamic, selectedTracks, reID) - 8), 4);
    conn.SendNow("\340", 1);
    if (getVod()){conn.SendNow("\000\003vod\001\000\000\000\000\000\000\000\001", 14);}
    if (getLive()){conn.SendNow("\000\004live\001\000\000\000\000\000\000\000\001", 15);}
    conn.SendNow("\000\007version\001", 10);
    conn.SendNow(c64(DTSH_VERSION), 8);
    if (getLive() || getUTCOffset()){
      conn.SendNow("\000\010unixzero\001", 11);
      // A rolling HLS source can have an authoritative UTC clock before its
      // boot-time mapping is set. Replicas must use the same clock as local playback.
      if (getUTCOffset()) {
        conn.SendNow(c64(getUTCOffset()), 8);
      } else {
        conn.SendNow(c64(Util::unixMS() - Util::bootMS() + getBootMsOffset()), 8);
      }
    }
    if (lVarSize){
      conn.SendNow("\000\016inputLocalVars\002", 17);
      conn.SendNow(c32(lVars.size()), 4);
      conn.SendNow(lVars.data(), lVars.size());
    }
    conn.SendNow("\000\006tracks\340", 9);
    for (std::set<size_t>::const_iterator it = selectedTracks.begin(); it != selectedTracks.end(); it++){
      std::string tmp = getTrackIdentifier(*it, true);
      conn.SendNow(c16(tmp.size()), 2);
      conn.SendNow(tmp.data(), tmp.size());
      conn.SendNow("\340", 1); // Begin track object

      if (!skipDynamic){
        const Util::RelAccX &fragments = tracks.at(*it).fragments;
        const Util::RelAccX &keys = tracks.at(*it).keys;
        const Util::RelAccX &parts = tracks.at(*it).parts;

        size_t fragBegin = fragments.getStartPos();
        size_t fragCount = fragments.getPresent();
        size_t keyBegin = keys.getStartPos();
        size_t keyCount = keys.getPresent();
        size_t partBegin = parts.getStartPos();
        size_t partCount = parts.getPresent();

        conn.SendNow("\000\011fragments\002", 12);
        conn.SendNow(c32(fragCount * DTSH_FRAGMENT_SIZE), 4);
        for (size_t i = 0; i < fragCount; i++){
          conn.SendNow(c32(fragments.getInt("duration", i + fragBegin)), 4);
          conn.SendNow(std::string(1, (char)fragments.getInt("keys", i + fragBegin)));

          conn.SendNow(c32(fragments.getInt("firstkey", i + fragBegin) + 1), 4);
          conn.SendNow(c32(fragments.getInt("size", i + fragBegin)), 4);
        }

        conn.SendNow("\000\004keys\002", 7);
        conn.SendNow(c32(keyCount * DTSH_KEY_SIZE), 4);
        for (size_t i = 0; i < keyCount; i++){
          conn.SendNow(c64(keys.getInt("bpos", i + keyBegin)), 8);
          conn.SendNow(c24(keys.getInt("duration", i + keyBegin)), 3);
          conn.SendNow(c32(keys.getInt("number", i + keyBegin)), 4);
          conn.SendNow(c16(keys.getInt("parts", i + keyBegin)), 2);
          conn.SendNow(c64(keys.getInt("time", i + keyBegin)), 8);
        }
        conn.SendNow("\000\010keysizes\002,", 11);
        conn.SendNow(c32(keyCount * 4), 4);
        for (size_t i = 0; i < keyCount; i++){
          conn.SendNow(c32(keys.getInt("size", i + keyBegin)), 4);
        }

        conn.SendNow("\000\005parts\002", 8);
        conn.SendNow(c32(partCount * DTSH_PART_SIZE), 4);
        for (size_t i = 0; i < partCount; i++){
          conn.SendNow(c24(parts.getInt("size", i + partBegin)), 3);
          conn.SendNow(c24(parts.getInt("duration", i + partBegin)), 3);
          conn.SendNow(c24(parts.getInt("offset", i + partBegin)), 3);
        }
      }

      const Util::RelAccX &track = tracks.at(*it).track;
      conn.SendNow("\000\007trackid\001", 10);
      if (reID){
        conn.SendNow(c64((*it) + 1), 8);
        if (getSourceTrack(*it) != INVALID_TRACK_ID) {
          conn.SendNow("\000\006source\001", 9);
          conn.SendNow(c64(getSourceTrack(*it) + 1), 8);
        }
      }else{
        conn.SendNow(c64(track.getInt("id")), 8);
      }

      if (!skipDynamic && track.getInt("missedFrags")){
        conn.SendNow("\000\014missed_frags\001", 15);
        conn.SendNow(c64(track.getInt("missedFrags")), 8);
      }

      conn.SendNow("\000\007firstms\001", 10);
      conn.SendNow(c64(track.getInt("firstms")), 8);
      conn.SendNow("\000\006lastms\001", 9);
      conn.SendNow(c64(track.getInt("lastms")), 8);

      conn.SendNow("\000\003bps\001", 6);
      conn.SendNow(c64(track.getInt("bps")), 8);

      conn.SendNow("\000\006maxbps\001", 9);
      conn.SendNow(c64(track.getInt("maxbps")), 8);

      tmp = getInit(*it);
      conn.SendNow("\000\004init\002", 7);
      conn.SendNow(c32(tmp.size()), 4);
      conn.SendNow(tmp.data(), tmp.size());

      tmp = getCodec(*it);
      conn.SendNow("\000\005codec\002", 8);
      conn.SendNow(c32(tmp.size()), 4);
      conn.SendNow(tmp.data(), tmp.size());

      tmp = getLang(*it);
      if (tmp.size() && tmp != "und"){
        conn.SendNow("\000\004lang\002", 7);
        conn.SendNow(c32(tmp.size()), 4);
        conn.SendNow(tmp.data(), tmp.size());
      }

      tmp = getType(*it);
      conn.SendNow("\000\004type\002", 7);
      conn.SendNow(c32(tmp.size()), 4);
      conn.SendNow(tmp.data(), tmp.size());

      if (tmp == "audio"){
        conn.SendNow("\000\004rate\001", 7);
        conn.SendNow(c64(track.getInt("rate")), 8);
        conn.SendNow("\000\004size\001", 7);
        conn.SendNow(c64(track.getInt("size")), 8);
        conn.SendNow("\000\010channels\001", 11);
        conn.SendNow(c64(track.getInt("channels")), 8);
        if (getCodecDelay(*it)) {
          conn.SendNow("\000\012codecdelay\001", 13);
          conn.SendNow(c64(getCodecDelay(*it)), 8);
        }
      }else if (tmp == "video"){
        conn.SendNow("\000\010rotation\001", 11);
        conn.SendNow(c64(getRotation(*it)), 8);
        conn.SendNow("\000\006mirror\001", 9);
        conn.SendNow(c64(getMirror(*it)), 8);
        conn.SendNow("\000\005width\001", 8);
        conn.SendNow(c64(track.getInt("width")), 8);
        conn.SendNow("\000\006height\001", 9);
        conn.SendNow(c64(track.getInt("height")), 8);
        conn.SendNow("\000\004fpks\001", 7);
        conn.SendNow(c64(track.getInt("fpks")), 8);
        conn.SendNow("\000\005efpks\001", 8);
        conn.SendNow(c64(track.getInt("efpks")), 8);
      }
      conn.SendNow("\000\000\356", 3); // End this track Object
    }
    conn.SendNow("\000\000\356", 3); // End tracks object
    conn.SendNow("\000\000\356", 3); // End global object
  }

  /// Returns true if the given track index is marked as valid and present in the tracks structure.
  bool Meta::trackLoaded(size_t idx) const{
    if (!trackValid(idx)){return false;}
    if (!tracks.count(idx)){
      INFO_MSG("Track %zu is not yet loaded", idx);
      return false;
    }
    return true;
  }

  /// Returns true if the given track index is marked as valid. For this the track does not have to
  /// be loaded as well
  uint8_t Meta::trackValid(size_t idx) const{
    if (idx >= trackList.getPresent()) { return 0; }
    return trackList.getInt(trackValidField, idx);
  }

  /// Returns the current highest track index (zero-based).
  size_t Meta::trackCount() const{return trackList.getPresent();}

  /// Returns the index of the first continuous video track, else the first audio track, else the
  /// first image track (JPEG/PNG thumbnails and sprites), else the first track. An image track
  /// carries a frame every few seconds, so it never paces a stream with a video or audio track.
  size_t Meta::mainTrack() const{
    if (!trackList.getPresent()){return INVALID_TRACK_ID;}
    std::set<size_t> validTracks = getValidTracks();
    if (validTracks.empty()) { return INVALID_TRACK_ID; }
    size_t audioTrack = INVALID_TRACK_ID;
    size_t imageTrack = INVALID_TRACK_ID;
    for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
      if (getType(*it) == "video") {
        const std::string codec = getCodec(*it);
        if (codec != "JPEG" && codec != "PNG") { return *it; }
        if (imageTrack == INVALID_TRACK_ID) { imageTrack = *it; }
      }
      if (audioTrack == INVALID_TRACK_ID && getType(*it) == "audio") { audioTrack = *it; }
    }
    if (audioTrack != INVALID_TRACK_ID) { return audioTrack; }
    if (imageTrack != INVALID_TRACK_ID) { return imageTrack; }
    return *validTracks.begin();
  }

  /// Returns the duration of the longest fragment in the given track.
  uint32_t Meta::biggestFragment(uint32_t idx) const{
    if (!trackList.getPresent()){return 0;}
    uint32_t trackIdx = (idx == INVALID_TRACK_ID ? mainTrack() : idx);
    if (!tM.count(trackIdx)){return 0;}
    const Util::RelAccX & fRela = tracks.at(trackIdx).fragments;
    if (!fRela.isReady()){return 0;}
    DTSC::Fragments fragments(fRela);
    uint64_t firstFragment = fragments.getFirstValid();
    uint64_t endFragment = fragments.getEndValid();
    uint32_t ret = 0;
    for (uint64_t i = firstFragment; i < endFragment; i++){
      uint32_t fragDur = fragments.getDuration(i);
      if (fragDur > ret){ret = fragDur;}
    }
    return ret;
  }

  bool Meta::tracksAlign(size_t idx1, size_t idx2) const{
    if (!tM.count(idx1) || !tM.count(idx2)){return false;}
    DTSC::Fragments frag1(tracks.at(idx1).fragments);
    DTSC::Fragments frag2(tracks.at(idx2).fragments);
    if (frag1.getFirstValid() >= frag2.getFirstValid()){
      size_t firstValid = frag1.getFirstValid();
      size_t firstTime = getTimeForFragmentIndex(idx1, firstValid);
      size_t secondIndex = getFragmentIndexForTime(idx2, firstTime);
      size_t count = std::min(frag1.getValidCount(), frag2.getEndValid() - secondIndex);
      if (count <= 2){
        INFO_MSG("Determining track alignment between track %zu and %zu  based on %zu fragments, "
                 "might be inaccurate",
                 idx1, idx2, count);
      }
      for (size_t i = 0; i < count; i++){
        if (getTimeForFragmentIndex(idx1, firstValid + i) != getTimeForFragmentIndex(idx2, secondIndex + i)){
          return false;
        }
      }
    }else{
      size_t firstValid = frag2.getFirstValid();
      size_t firstTime = getTimeForFragmentIndex(idx2, firstValid);
      size_t secondIndex = getFragmentIndexForTime(idx1, firstTime);
      size_t count = std::min(frag2.getValidCount(), frag1.getEndValid() - secondIndex);
      if (count <= 2){
        INFO_MSG("Determining track alignment between track %zu and %zu  based on %zu fragments, "
                 "might be inaccurate",
                 idx1, idx2, count);
      }
      for (size_t i = 0; i < count; i++){
        if (getTimeForFragmentIndex(idx2, firstValid + i) != getTimeForFragmentIndex(idx1, secondIndex + i)){
          return false;
        }
      }
    }
    return true;
  }

  /// Gets indice of the fragment containing timestamp, or last fragment if nowhere.
  uint32_t Meta::getFragmentIndexForTime(uint32_t idx, uint64_t timestamp) const{
    DTSC::Fragments fragments(tracks.at(idx).fragments);
    DTSC::Keys keys(getKeys(idx));
    uint32_t firstFragment = fragments.getFirstValid();
    uint32_t endFragment = fragments.getEndValid();
    // The first fragment that ends after the timestamp. Fragments follow each other, so their ends
    // never decrease and it is found by bisection.
    size_t lo = firstFragment;
    size_t hi = endFragment;
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (timestamp < keys.getTime(fragments.getFirstKey(mid)) + (uint32_t)fragments.getDuration(mid)) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    if (lo < endFragment) { return lo; }
    if (endFragment > firstFragment){
      if (timestamp < getLastms(idx)){return endFragment - 1;}
    }
    return endFragment;
  }

  /// Returns the timestamp for the given key index in the given track index
  uint64_t Meta::getTimeForKeyIndex(uint32_t idx, uint32_t keyIdx) const{
    return getKeys(idx).getTime(keyIdx);
  }

  /// Returns indice of the key containing timestamp, or the last valid key if timestamp lies past
  /// the track's end. A live track's newest key only lasts up to its newest part, so any time from
  /// the live edge on resolves to that key. Returns the end position only for a track without
  /// valid keys.
  uint32_t Meta::getKeyIndexForTime(uint32_t idx, uint64_t timestamp) const{
    DTSC::Keys keys(getKeys(idx));
    uint32_t firstKey = keys.getFirstValid();
    uint32_t endKey = keys.getEndValid();

    // The first key that starts at or ends after the timestamp. Keys follow each other without
    // overlap, so neither their starts nor their ends decrease and it is found by bisection.
    size_t lo = firstKey;
    size_t hi = endKey;
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      const uint64_t t = keys.getTime(mid);
      if (t >= timestamp || t + keys.getDuration(mid) > timestamp) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    if (lo < endKey) { return lo; }
    return endKey > firstKey ? endKey - 1 : endKey;
  }

  /// Returns the tiestamp for the given fragment index in the given track index.
  uint64_t Meta::getTimeForFragmentIndex(uint32_t idx, uint32_t fragmentIdx) const{
    DTSC::Fragments fragments(tracks.at(idx).fragments);
    return getKeys(idx).getTime(fragments.getFirstKey(fragmentIdx));
  }

  /// Returns the part index for the given timestamp.
  /// Assumes the Packet is for the given track, and assumes the metadata and track data are not out
  /// of sync. Works by looking up the key for the Packet's timestamp, then walking through the
  /// parts until the time matches or exceeds the time of the Packet. Returns zero if the track
  /// index is invalid or if the timestamp cannot be found.
  uint32_t Meta::getPartIndex(uint64_t timestamp, size_t idx) const{
    if (idx == INVALID_TRACK_ID){return 0;}

    uint32_t res = 0;
    uint32_t keyIdx = getKeyIndexForTime(idx, timestamp);
    DTSC::Keys Keys(getKeys(idx));
    DTSC::Parts Parts(*this, idx);
    if (keyIdx >= Keys.getEndValid()) { return Parts.getEndValid(); }
    // Past the final key's stored duration (which the final part's inferred duration may exceed),
    // keyIdx is the final valid key, whose parts resolve the remaining boundaries.
    uint64_t currentTime = Keys.getTime(keyIdx);
    res = Keys.getFirstPart(keyIdx);
    size_t endPart = Parts.getEndValid();
    for (size_t i = res; i < endPart; i++){
      if (currentTime >= timestamp){return res;}
      currentTime += Parts.getDuration(i);
      res++;
    }
    return res;
  }

  /// Returns the part timestamp for the given index.
  /// Assumes the Packet is for the given track, and assumes the metadata and track data are not out
  /// of sync. Works by looking up the packet's key's timestamp, then walking through the
  /// parts adding up durations until we reach the part we want. Returns zero if the track
  /// index is invalid or if the timestamp cannot be found.
  uint64_t Meta::getPartTime(uint32_t partIndex, size_t idx) const{
    if (idx == INVALID_TRACK_ID){return 0;}
    DTSC::Keys Keys(getKeys(idx));
    DTSC::Parts Parts(*this, idx);
    if (partIndex < Parts.getFirstValid() || partIndex >= Parts.getEndValid()) { return 0; }
    // The last key starting at or before the part; keys hold consecutive parts, so their first
    // parts increase and it is found by bisection.
    size_t lo = Keys.getFirstValid();
    size_t hi = Keys.getEndValid();
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (Keys.getFirstPart(mid) > partIndex) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    if (lo == Keys.getFirstValid()) { return 0; }
    const size_t kId = lo - 1;
    size_t keyPartId = Keys.getFirstPart(kId);
    if (keyPartId + Keys.getParts(kId) <= partIndex) { return 0; }
    //It's inside this key. Step through.
    uint64_t res = Keys.getTime(kId);
    while (keyPartId < partIndex){
      res += Parts.getDuration(keyPartId);
      ++keyPartId;
    }
    return res;
  }

  /// Given the current page, check if the next page is available. Returns true if it is.
  bool Meta::nextPageAvailable(uint32_t idx, size_t currentPage) const{
    const Track & t = tracks.at(idx);
    const Util::RelAccX & pages = t.pages;
    for (size_t i = pages.getStartPos(); i + 1 < pages.getEndPos(); ++i){
      if (pages.getInt(t.pageFirstKeyField, i) == currentPage) {
        return pages.getInt(t.pageAvailField, i + 1);
      }
    }
    return false;
  }

  /// Given a timestamp, returns the page number that timestamp can be found on.
  /// If the timestamp is not available, returns the closest page number that is.
  void Meta::getPageNumbersForTime(uint32_t idx, uint64_t time, size_t & currPage, size_t & nextPage) const {
    const Track & t = tracks.at(idx);
    const Util::RelAccX & pages = t.pages;
    uint32_t res = pages.getStartPos();
    uint64_t endPos = pages.getEndPos();
    for (uint64_t i = res; i < endPos; ++i){
      if (!pages.getInt(t.pageAvailField, i)) { continue; }
      if (pages.getInt(t.pageFirstTimeField, i) > time) {
        nextPage = pages.getInt(t.pageFirstKeyField, i);
        break;
      }
      res = i;
    }
    currPage = pages.getInt(t.pageFirstKeyField, res);
    DONTEVEN_MSG("Page number for time %" PRIu64 " on track %" PRIu32 " can be found on page %" PRIu64, time, idx,
                 pages.getInt("firstkey", res));
  }

  /// Given a key, returns the page number it can be found on.
  /// If the key is not available, returns the closest page that is.
  size_t Meta::getPageNumberForKey(uint32_t idx, uint64_t keyNum) const{
    const Track & t = tracks.at(idx);
    const Util::RelAccX & pages = t.pages;
    size_t res = pages.getStartPos();
    for (size_t i = pages.getStartPos(); i < pages.getEndPos(); ++i){
      if (pages.getInt(t.pageAvailField, i) == 0) { continue; }
      if (pages.getInt(t.pageFirstKeyField, i) > keyNum) { break; }
      res = i;
    }
    return pages.getInt(t.pageFirstKeyField, res);
  }

  /// Returns the key number containing a given time.
  /// Or, closest key if given time is not available.
  /// Or, INVALID_KEY_NUM if no keys are available at all.
  /// If the time is in the gap before a key, returns that next key instead.
  size_t Meta::getKeyNumForTime(uint32_t idx, uint64_t time) const{
    std::map<size_t, Track>::const_iterator trIt = tracks.find(idx);
    if (trIt == tracks.end()){return 0;}
    const Track &trk = trIt->second;
    if (trk.frames.isReady()){
      if (!trk.frames.getEndPos()){return INVALID_KEY_NUM;}
      size_t res = firstReadableFrame(trk.frames);
      for (size_t i = res; i < trk.frames.getEndPos(); i++){
        if (trk.frames.getInt(trk.framesTimeField, i) > time){
          return res;
        }
        res = i;
      }
      return res;
    }
    const Util::RelAccX &keys = trk.keys;
    const Util::RelAccX &parts = trk.parts;
    if (!keys.getEndPos()){return INVALID_KEY_NUM;}
    // Key times never decrease, so the last key at or before the time is found by bisection: this
    // runs for every few seconds of media a reader reads, over every key of a long track.
    size_t res = keys.getDeleted();
    size_t lo = res;
    size_t hi = keys.getEndPos();
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (keys.getInt(trk.keyTimeField, mid) > time) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    if (lo > res) { res = lo - 1; }
    // lo is the first key after the time. It's possible we overshot our timestamp, but the previous
    // key does not contain it. This happens when seeking to a timestamp past the last part of the
    // previous key, but before the first part of the next key. In this case, we should _not_ return
    // the previous key, but the next key. That prevents getting stuck at the end of the page,
    // waiting for a part to show up that never will. Only the first key after the time can start
    // right after it: every later key starts after the whole key before it.
    if (lo < keys.getEndPos() && keys.getInt(trk.keyFirstPartField, lo) > parts.getStartPos()) {
      uint64_t dur = DTSC::Parts(parts, keys).getDuration(keys.getInt(trk.keyFirstPartField, lo) - 1);
      if (keys.getInt(trk.keyTimeField, lo) - dur < time) { res = lo; }
    }
    DONTEVEN_MSG("Key number for time %" PRIu64 " on track %" PRIu32 " is %zu", time, idx, res);
    return res;
  }

  /// By reference, returns a JSON object with health information on the stream
  void Meta::getHealthJSON(JSON::Value &retRef) const{
    // clear the reference of old data, first
    retRef.null();
    bool hasH264 = false;
    bool hasAAC = false;
    std::stringstream issues;
    std::set<size_t> validTracks = getValidTracks();
    uint64_t jitter = 0;
    uint64_t buffer = 0;
    JSON::Value & trkLst = retRef["tracks"];
    for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
      size_t i = *it;
      const std::string trkIdent = getTrackIdentifier(i, true);
      const size_t srcTrk = getSourceTrack(i);
      JSON::Value & track = retRef[trkIdent];
      trkLst.append(trkIdent);
      track["idx"] = *it;
      track["id"] = getID(i);
      uint64_t minKeep = getMinKeepAway(*it);
      track["jitter"] = minKeep;
      std::string codec = getCodec(i);
      std::string type = getType(i);
      track["kbits"] = getBps(i) * 8 / 1024;
      track["codec"] = codec;
      if (hasEmbeddedFrames(*it)) {
        uint32_t shrtest_prt = 0xFFFFFFFFul;
        uint32_t longest_prt = 0;
        DTSC::Keys Mkeys(getKeys(i));
        uint32_t firstKey = Mkeys.getFirstValid();
        uint32_t endKey = Mkeys.getEndValid();
        uint64_t prevTime = 0;
        for (uint32_t k = firstKey; k + 1 < endKey; k++) {
          uint64_t kTime = Mkeys.getTime(k);
          if (k != firstKey) {
            uint32_t dur = kTime - prevTime;
            if (dur > longest_prt) { longest_prt = dur; }
            if (dur < shrtest_prt) { shrtest_prt = dur; }
          }
          prevTime = kTime;
        }
        track["keys"]["ms_min"] = shrtest_prt;
        track["keys"]["ms_max"] = longest_prt;
        track["keys"]["frame_ms_min"] = shrtest_prt;
        track["keys"]["frame_ms_max"] = longest_prt;
        track["keys"]["frames_min"] = 1;
        track["keys"]["frames_max"] = 1;
      } else {
        uint32_t shrtest_key = 0xFFFFFFFFul;
        uint32_t longest_key = 0;
        uint32_t shrtest_prt = 0xFFFFFFFFul;
        uint32_t longest_prt = 0;
        uint32_t shrtest_cnt = 0xFFFFFFFFul;
        uint32_t longest_cnt = 0;
        DTSC::Keys Mkeys(getKeys(i));
        uint32_t firstKey = Mkeys.getFirstValid();
        uint32_t endKey = Mkeys.getEndValid();
        for (uint32_t k = firstKey; k + 1 < endKey; k++) {
          uint64_t kDur = Mkeys.getDuration(k);
          uint64_t kParts = Mkeys.getParts(k);
          if (!kDur) { continue; }
          if (kDur > longest_key) { longest_key = kDur; }
          if (kDur < shrtest_key) { shrtest_key = kDur; }
          if (kParts > longest_cnt) { longest_cnt = kParts; }
          if (kParts < shrtest_cnt) { shrtest_cnt = kParts; }
          if ((kDur / kParts) > longest_prt) { longest_prt = (kDur / kParts); }
          if ((kDur / kParts) < shrtest_prt) { shrtest_prt = (kDur / kParts); }
        }
        track["keys"]["ms_min"] = shrtest_key;
        track["keys"]["ms_max"] = longest_key;
        track["keys"]["frame_ms_min"] = shrtest_prt;
        track["keys"]["frame_ms_max"] = longest_prt;
        track["keys"]["frames_min"] = shrtest_cnt;
        track["keys"]["frames_max"] = longest_cnt;
        // Stability heuristics describe continuous A/V ingest. Thumbnail
        // enrichment (a JPEG still every few seconds, its VTT index) is not
        // linked as a derived track by design (see the Thumbs note in
        // input_buffer.cpp), so exclude it here explicitly: a 5s JPEG "frame"
        // is not an unstable connection, and an issue flagged for it would
        // keep the buffer DRY and the publisher unclaimable for the whole
        // stream.
        const bool continuousMedia = (type == "video" || type == "audio") && codec != "JPEG";
        if (srcTrk == INVALID_TRACK_ID && continuousMedia) {
          if (jitter < minKeep) { jitter = minKeep; }
          if (longest_prt > 500) { issues << "unstable connection (" << longest_prt << "ms " << codec << " frame)! "; }
          if (shrtest_cnt < 6) {
            issues << "unstable connection (" << shrtest_cnt << " " << codec << " frame(s) in key)! ";
          }
          if (longest_key > shrtest_key * 1.30) {
            issues << "unstable key interval (" << (uint32_t)(((longest_key / shrtest_key) - 1) * 100) << "% " << codec << " variance)! ";
          }
        }
      }
      if (srcTrk != INVALID_TRACK_ID){
        // A valid source track whose page this reader has not loaded (its writer is replacing
        // the page) has no properties to describe it with yet.
        if (trackValid(srcTrk) && tracks.count(srcTrk)) {
          track["source"] = getTrackIdentifier(srcTrk);
        } else if (trackValid(srcTrk)) {
          track["source"] = "Unloaded track " + JSON::Value((uint64_t)srcTrk).asString();
        }else{
          track["source"] = "Invalid track " + JSON::Value((uint64_t)srcTrk).asString();
        }
      }
      uint64_t trBuffer = getLastms(i) - getFirstms(i);
      track["buffer"] = trBuffer;
      if (buffer < trBuffer){buffer = trBuffer;}
      if (codec == "AAC"){hasAAC = true;}
      if (codec == "H264"){hasH264 = true;}
      if (type == "video"){
        track["width"] = getWidth(i);
        track["height"] = getHeight(i);
        if (getRotation(i)) { track["rotation"] = getRotation(i); }
        if (getMirror(i)) { track["mirror"] = true; }
        track["fpks"] = getFpks(i);
        track["efpks"] = getEfpks(i);
        track["fps"] = getFpks(i) / 1000.0;
        track["efps"] = getEfpks(i) / 1000.0;
        track["bframes"] = hasBFrames(i);
      }
      if (type == "audio"){
        track["rate"] = getRate(i);
        track["channels"] = getChannels(i);
      }
    }
    if (jitter > 500){
      issues << "High jitter (" << jitter << "ms)! ";
    }
    retRef["jitter"] = jitter;
    retRef["buffer"] = buffer;
    if (getMaxKeepAway()){
      retRef["maxkeepaway"] = getMaxKeepAway();
    }
    if ((hasAAC || hasH264) && validTracks.size() > 1){
      if (!hasAAC){issues << "HLS no audio!";}
      if (!hasH264){issues << "HLS no video!";}
    }
    if (issues.str().size()){retRef["issues"] = issues.str();}
    // return is by reference
  }

  void Meta::removeLimiter(){
    isLimited = false;
    limitMin = 0;
    limitMax = 0;
    limitShifts.clear();
  }

  void Meta::setLimiterShift(size_t trackIdx, uint64_t shift) {
    if (shift) {
      limitShifts[trackIdx] = shift;
    } else {
      limitShifts.erase(trackIdx);
    }
  }

  uint64_t Meta::getLimiterShift(size_t trackIdx) const {
    const auto it = limitShifts.find(trackIdx);
    return it == limitShifts.end() ? 0 : it->second;
  }

  void Meta::applyLimiter(uint64_t min, uint64_t max){
    isLimited = true;
    limitMin = min;
    limitMax = max;
    INFO_MSG("Applied limiter from %" PRIu64 " to %" PRIu64, min, max);
  }

  void Meta::ignorePid(uint64_t ignPid) {
    ignoredPid = ignPid;
  }

  /// Returns true if the tracks idx1 and idx2 are keyframe aligned
  bool Meta::keyTimingsMatch(size_t idx1, size_t idx2) const {
    const DTSC::Track &t1 = tracks.at(idx1);
    const DTSC::Track &t2 = tracks.at(idx2);
    uint64_t t1Firstms = t1.track.getInt(t1.trackFirstmsField);
    uint64_t t2Firstms = t2.track.getInt(t2.trackFirstmsField);
    uint64_t firstms = t1Firstms > t2Firstms ? t1Firstms : t2Firstms;

    uint64_t t1Lastms = t1.track.getInt(t1.trackLastmsField);
    uint64_t t2Lastms = t2.track.getInt(t2.trackLastmsField);
    uint64_t lastms = t1Lastms < t2Lastms ? t1Lastms : t2Lastms;

    if (firstms > lastms) {
      WARN_MSG("Cannot check for timing alignment for tracks %zu and %zu: No overlap", idx1, idx2);
      return false;
    }

    uint32_t keyIdx1 = getKeyIndexForTime(idx1,firstms);
    uint32_t keyIdx2 = getKeyIndexForTime(idx2,firstms);

    DTSC::Keys keys1(tracks.at(idx1).keys);
    DTSC::Keys keys2(tracks.at(idx2).keys);

    while (keyIdx1 < keys1.getEndValid() && keyIdx2 < keys2.getEndValid()) {
      uint64_t time1 = keys1.getTime(keyIdx1);
      uint64_t time2 = keys2.getTime(keyIdx2);
      if (lastms < time1 || lastms < time2) { return true; }
      if (time1 != time2) { return false; }
      keyIdx1++;
      keyIdx2++;
    }
    return true;
  }

  Parts::Parts(const Meta & M, size_t trackIdx) : Parts(M.parts(trackIdx), M.keys(trackIdx)) {}

  Parts::Parts(const Util::RelAccX & _parts, const Util::RelAccX & _keys) : parts(_parts), keys(_keys) {
    sizeField = parts.getFieldData("size");
    durationField = parts.getFieldData("duration");
    offsetField = parts.getFieldData("offset");
    hasKeys = keys.isReady() && keys.hasField("firstpart");
    if (hasKeys) {
      keyFirstPartField = keys.getFieldData("firstpart");
      keyPartsField = keys.getFieldData("parts");
      keyTimeField = keys.getFieldData("time");
    }
    lastKey = 0;
  }

  size_t Parts::getFirstValid() const{return parts.getDeleted();}
  size_t Parts::getEndValid() const{return parts.getEndPos();}
  size_t Parts::getValidCount() const{return getEndValid() - getFirstValid();}
  size_t Parts::getSize(size_t idx) const{return parts.getInt(sizeField, idx);}
  int64_t Parts::getOffset(size_t idx) const{return parts.getInt(offsetField, idx);}

  /// The key holding part idx, or the key end position when no valid key holds it. Callers walk
  /// parts in order, so the key of the previous lookup and its successor are tried first.
  size_t Parts::keyForPart(size_t idx) const {
    const size_t first = keys.getDeleted();
    const size_t end = keys.getEndPos();
    const auto holds = [&](size_t k) {
      const uint64_t firstPart = keys.getInt(keyFirstPartField, k);
      return firstPart <= idx && idx < firstPart + keys.getInt(keyPartsField, k);
    };
    for (size_t k = lastKey; k < lastKey + 2; ++k) {
      if (k >= first && k < end && holds(k)) {
        lastKey = k;
        return k;
      }
    }
    size_t lo = first;
    size_t hi = end;
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (keys.getInt(keyFirstPartField, mid) > idx) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    if (lo == first || !holds(lo - 1)) { return end; }
    lastKey = lo - 1;
    return lastKey;
  }

  uint64_t Parts::getDuration(size_t idx) const {
    const uint64_t stored = parts.getInt(durationField, idx);
    if (!hasKeys) { return stored; }
    const size_t key = keyForPart(idx);
    // The final key only grows with its parts, so its parts keep their stored durations.
    if (key + 1 >= keys.getEndPos()) { return stored; }
    const uint64_t firstPart = keys.getInt(keyFirstPartField, key);
    if (idx + 1 != firstPart + keys.getInt(keyPartsField, key)) { return stored; }
    const uint64_t keyTime = keys.getInt(keyTimeField, key);
    const uint64_t nextKeyTime = keys.getInt(keyTimeField, key + 1);
    // A key shorter than 65536 ms holds no part whose duration did not fit its field.
    if (nextKeyTime < keyTime || nextKeyTime - keyTime <= 0xFFFFull) { return stored; }
    const uint64_t span = nextKeyTime - keyTime;
    // A field of 3 to 7 bytes holds its largest value for a part that lasts at least that long.
    const uint64_t largest = (durationField.size >= 3 && durationField.size < 8) ? (1ull << (8 * durationField.size)) - 1 : 0;
    uint64_t before = 0;
    bool heldLargest = false;
    for (size_t p = firstPart; p < idx; ++p) {
      const uint64_t duration = parts.getInt(durationField, p);
      before += duration;
      if (largest && duration == largest) { heldLargest = true; }
    }
    if (before > span) { return stored; }
    const uint64_t full = span - before;
    // The parts of a key last until the next key. Data that keeps that relation is returned as stored,
    // whatever the width of its field.
    if (full == stored) { return stored; }
    // A 16-bit part, as an older binary stores it in its pages and in the DTSH files it writes, keeps
    // the low 16 bits of its duration: the parts then sum to the key span modulo 65536.
    if (full > 0xFFFFull && (full & 0xFFFFull) == stored) { return full; }
    if (largest && (stored == largest || heldLargest) && full > stored) { return full; }
    return stored;
  }

  Keys::Keys(Util::RelAccX &_keys) : isConst(false), keys(_keys), cKeys(_keys){
    if (cKeys.hasField("firstpart")){
      isFrames = false;
      firstPartField = cKeys.getFieldData("firstpart");
      bposField = cKeys.getFieldData("bpos");
      durationField = cKeys.getFieldData("duration");
      numberField = cKeys.getFieldData("number");
      partsField = cKeys.getFieldData("parts");
      timeField = cKeys.getFieldData("time");
      sizeField = cKeys.getFieldData("size");
    }else{
      isFrames = true;
      timeField = cKeys.getFieldData("time");
      sizeField = cKeys.getFieldData("data");
    }
    isLimited = false;
  }

  Keys::Keys(const Util::RelAccX &_keys) : isConst(true), keys(empty), cKeys(_keys){
    if (cKeys.hasField("firstpart")){
      isFrames = false;
      firstPartField = cKeys.getFieldData("firstpart");
      bposField = cKeys.getFieldData("bpos");
      durationField = cKeys.getFieldData("duration");
      numberField = cKeys.getFieldData("number");
      partsField = cKeys.getFieldData("parts");
      timeField = cKeys.getFieldData("time");
      sizeField = cKeys.getFieldData("size");
    }else{
      isFrames = true;
      timeField = cKeys.getFieldData("time");
      sizeField = cKeys.getFieldData("data");
    }
    isLimited = false;
  }

  Keys::Keys(Track & _trk)
    : isConst(false), keys(_trk.frames.isReady() ? _trk.frames : _trk.keys),
      cKeys(_trk.frames.isReady() ? _trk.frames : _trk.keys) {
    if (_trk.frames.isReady()) {
      isFrames = true;
      timeField = _trk.framesTimeField;
      sizeField = _trk.framesDataField;
    } else {
      isFrames = false;
      firstPartField = _trk.keyFirstPartField;
      bposField = _trk.keyBposField;
      durationField = _trk.keyDurationField;
      numberField = _trk.keyNumberField;
      partsField = _trk.keyPartsField;
      timeField = _trk.keyTimeField;
      sizeField = _trk.keySizeField;
    }
    isLimited = false;
  }

  Keys::Keys(const Track & _trk)
    : isConst(true), keys(empty), cKeys(_trk.frames.isReady() ? _trk.frames : _trk.keys) {
    if (_trk.frames.isReady()) {
      isFrames = true;
      timeField = _trk.framesTimeField;
      sizeField = _trk.framesDataField;
    } else {
      isFrames = false;
      firstPartField = _trk.keyFirstPartField;
      bposField = _trk.keyBposField;
      durationField = _trk.keyDurationField;
      numberField = _trk.keyNumberField;
      partsField = _trk.keyPartsField;
      timeField = _trk.keyTimeField;
      sizeField = _trk.keySizeField;
    }
    isLimited = false;
  }

  size_t Keys::getFirstValid() const{
    if (isLimited) { return limMin; }
    return isFrames ? firstReadableFrame(cKeys) : cKeys.getDeleted();
  }
  size_t Keys::getEndValid() const{
    return isLimited ? limMax : cKeys.getEndPos();
  }
  size_t Keys::getValidCount() const{return getEndValid() - getFirstValid();}

  size_t Keys::getFirstPart(size_t idx) const{
    if (isFrames){return idx;}
    if (isLimited && idx == limMin){return limMinFirstPart;}
    return cKeys.getInt(firstPartField, idx);
  }
  size_t Keys::getBpos(size_t idx) const{
    if (isFrames){return 0;}
    return cKeys.getInt(bposField, idx);
  }
  uint64_t Keys::getDuration(size_t idx) const{
    if (isFrames){return 0;}
    if (isLimited && idx + 1 == limMax){return limMaxDuration;}
    if (isLimited && idx == limMin){return limMinDuration;}
    return cKeys.getInt(durationField, idx);
  }
  size_t Keys::getNumber(size_t idx) const{
    if (isFrames){return idx;}
    return cKeys.getInt(numberField, idx);
  }
  size_t Keys::getParts(size_t idx) const{
    if (isFrames){return 1;}
    if (isLimited && idx + 1 == limMax){return limMaxParts;}
    if (isLimited && idx == limMin){return limMinParts;}
    return cKeys.getInt(partsField, idx);
  }
  uint64_t Keys::getTime(size_t idx) const{
    if (!isFrames && isLimited && idx == limMin) { return limMinTime; }
    return cKeys.getInt(timeField, idx);
  }
  void Keys::setSize(size_t idx, size_t _size){
    if (isFrames){return;}
    if (isConst){return;}
    keys.setInt(sizeField, _size, idx);
  }
  size_t Keys::getSize(size_t idx) const{
    if (isFrames){return sizeField.size;}
    if (isLimited && idx + 1 == limMax){return limMaxSize;}
    if (isLimited && idx == limMin){return limMinSize;}
    return cKeys.getInt(sizeField, idx);
  }

  uint64_t Keys::getTotalPartCount(){
    if (isFrames){return getValidCount();}
    return getParts(getEndValid()-1) + getFirstPart(getEndValid()-1) - getFirstPart(getFirstValid());
  }
  
  uint32_t Keys::getIndexForTime(uint64_t timestamp){
    uint32_t firstKey = getFirstValid();
    uint32_t endKey = getEndValid();

    for (size_t i = firstKey; i < endKey; i++){
      const uint64_t t = getTime(i);
      if (t >= timestamp || t + getDuration(i) > timestamp){return i;}
    }
    return endKey ? (endKey - 1) : 0;
  }

  /// Returns the decode-order end position needed to retain every sample that presents before
  /// maxTime. Reordered streams may place a future reference sample before earlier-presenting
  /// samples, so limiting on decode-order time alone can silently lose the final displayed frame.
  static size_t presentationPartEnd(const DTSC::Parts & parts, size_t firstPart, size_t endPart, uint64_t keyTime, uint64_t maxTime) {
    size_t requiredEnd = firstPart;
    uint64_t decodeTime = keyTime;
    const int64_t firstOffset = parts.getOffset(firstPart);
    for (size_t partNo = firstPart; partNo < endPart; ++partNo) {
      const int64_t relativeOffset = parts.getOffset(partNo) - firstOffset;
      bool presentsBeforeMax = false;
      if (relativeOffset < 0) {
        const uint64_t offsetBack = (uint64_t)(-(relativeOffset + 1)) + 1;
        presentsBeforeMax = offsetBack > decodeTime || decodeTime - offsetBack < maxTime;
      } else {
        presentsBeforeMax = decodeTime < maxTime && (uint64_t)relativeOffset < maxTime - decodeTime;
      }
      if (presentsBeforeMax) { requiredEnd = partNo + 1; }
      decodeTime += parts.getDuration(partNo);
    }
    return requiredEnd;
  }

  /// The keys a limiter from _min to _max keeps: limMax is the first key at or after _max (the end
  /// position when there is none), limMin the last key at or before _min that is not after limMax
  /// (the first valid key when there is none). Key times never decrease, so both are found by
  /// bisection: every getKeys() of a limited stream, which readers call per packet, runs this.
  static void limitedKeyRange(const Keys & keys, uint64_t _min, uint64_t _max, size_t & limMin, size_t & limMax) {
    const size_t first = keys.getFirstValid();
    const size_t end = keys.getEndValid();
    size_t lo = first;
    size_t hi = end;
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (keys.getTime(mid) >= _max) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    limMax = lo;
    lo = first;
    hi = end;
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (keys.getTime(mid) > _min) {
        hi = mid;
      } else {
        lo = mid + 1;
      }
    }
    limMin = lo > first ? std::min(lo - 1, limMax) : first;
  }

  void Keys::applyLimiter(uint64_t _min, uint64_t _max, DTSC::Parts _p){
    // Determine first and last key available within the limits
    // Note: limMax replaces getEndValid(), and is thus one _past_ the end key index!
    limitedKeyRange(*this, _min, _max, limMin, limMax);
    // We can't have 0 keys, so force at least 1 key in cases where min >= max.
    if (limMin >= limMax){limMax = limMin + 1;}

    // If the first key is the last key, the override calculation is a little trickier
    if (limMin + 1 == limMax){
      //Calculate combined first/last key override
      {
        limMinDuration = 0;
        limMinParts = 0;
        limMinSize = 0;
        limMinFirstPart = getFirstPart(limMin);
        limMinTime = getTime(limMin);
        size_t partNo = limMinFirstPart;
        size_t truePartEnd = partNo + getParts(limMin);
        while (partNo < truePartEnd){
          if (limMinTime >= _min){
            if (limMinTime + limMinDuration >= _max){break;}
            ++limMinParts;
            limMinDuration += _p.getDuration(partNo);
            limMinSize += _p.getSize(partNo);
          }else{
            ++limMinFirstPart;
            limMinTime += _p.getDuration(partNo);
          }
          ++partNo;
        }
        const size_t presentationEnd = presentationPartEnd(_p, getFirstPart(limMin), truePartEnd, getTime(limMin), _max);
        partNo = limMinFirstPart + limMinParts;
        while (partNo < presentationEnd) {
          ++limMinParts;
          limMinDuration += _p.getDuration(partNo);
          limMinSize += _p.getSize(partNo);
          ++partNo;
        }
        limMaxSize = limMinSize;
        limMaxParts = limMinParts;
        limMaxDuration = limMinDuration;
      }
    }else{
      //Calculate first key overrides
      {
        limMinDuration = getDuration(limMin);
        limMinParts = getParts(limMin);
        limMinSize = getSize(limMin);
        limMinFirstPart = getFirstPart(limMin);
        limMinTime = getTime(limMin);
        size_t partNo = limMinFirstPart;
        size_t truePartEnd = partNo + limMinParts;
        while (partNo < truePartEnd){
          if (limMinTime >= _min){break;}
          --limMinParts;
          limMinDuration -= _p.getDuration(partNo);
          limMinSize -= _p.getSize(partNo);
          ++limMinFirstPart;
          limMinTime += _p.getDuration(partNo);
          ++partNo;
        }
      }
      //Calculate last key overrides
      {
        limMaxDuration = limMaxParts = limMaxSize = 0;
        size_t partNo = getFirstPart(limMax-1);
        size_t truePartEnd = partNo + getParts(limMax-1);
        uint64_t endTime = getTime(limMax-1);
        while (partNo < truePartEnd){
          if (endTime + limMaxDuration >= _max){break;}
          ++limMaxParts;
          limMaxDuration += _p.getDuration(partNo);
          limMaxSize += _p.getSize(partNo);
          ++partNo;
        }
        const size_t presentationEnd = presentationPartEnd(_p, getFirstPart(limMax - 1), truePartEnd, getTime(limMax - 1), _max);
        partNo = getFirstPart(limMax - 1) + limMaxParts;
        while (partNo < presentationEnd) {
          ++limMaxParts;
          limMaxDuration += _p.getDuration(partNo);
          limMaxSize += _p.getSize(partNo);
          ++partNo;
        }
      }
    }

    HIGH_MSG("Key limiter applied from %" PRIu64 " to %" PRIu64 ", key times %" PRIu64 " to %" PRIu64 ", %lld parts, %lld parts", _min, _max, getTime(limMin), getTime(limMax-1), (long long)limMinParts-(long long)getParts(limMin), (long long)limMaxParts-(long long)getParts(limMax-1));
    isLimited = true;
  }

  void Keys::applyLimiter(uint64_t _min, uint64_t _max){
    // Determine first and last key available within the limits
    // Note: limMax replaces getEndValid(), and is thus one _past_ the end key index!
    limitedKeyRange(*this, _min, _max, limMin, limMax);
    // We can't have 0 keys, so force at least 1 key in cases where min >= max.
    if (limMin >= limMax){limMax = limMin + 1;}

    HIGH_MSG("Frame limiter applied from %" PRIu64 " to %" PRIu64 ", key times %" PRIu64 " to %" PRIu64 ", %lld parts, %lld parts", _min, _max, getTime(limMin), getTime(limMax-1), (long long)limMinParts-(long long)getParts(limMin), (long long)limMaxParts-(long long)getParts(limMax-1));
    isLimited = true;
  }

  Fragments::Fragments(const Util::RelAccX &_fragments) : fragments(_fragments){}
  size_t Fragments::getFirstValid() const{return fragments.getDeleted();}
  size_t Fragments::getEndValid() const{return fragments.getEndPos();}
  size_t Fragments::getValidCount() const{return getEndValid() - getFirstValid();}
  uint64_t Fragments::getDuration(size_t idx) const{return fragments.getInt("duration", idx);}
  size_t Fragments::getKeycount(size_t idx) const{return fragments.getInt("keys", idx);}
  size_t Fragments::getFirstKey(size_t idx) const{return fragments.getInt("firstkey", idx);}
  size_t Fragments::getSize(size_t idx) const{return fragments.getInt("size", idx);}
}// namespace DTSC
