#include "io.h"

#include "data_page_growth.h"

#include <mist/process_stream_state.h>

#include <mist/auth.h>
#include <mist/bitfields.h>
#include <mist/config.h>
#include <mist/encode.h>
#include <mist/h264.h>
#include <mist/http_parser.h>
#include <mist/json.h>
#include <mist/langcodes.h> //LTS
#include <mist/stream.h>
#include <mist/timing.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <mutex>
#include <signal.h>
#include <sstream>
#ifdef __linux__
#include <fcntl.h>
#include <sys/statvfs.h>
#endif

namespace Mist{

  static Comms::Users uList;

  /// In a process: what each of its readers reads, see publishProcessSource().
  static std::mutex processSourcesMutex;
  static std::map<const InOutBase *, InOutBase::ReadTracks> processSources;
  /// For each track a writer of the process writes: the lowest value that the source time read, less
  /// the boot time, had while a reader waited for its source since the last packet of the track.
  /// NOT_WAITED if none waited. Also guarded by processSourcesMutex.
  static const int64_t NOT_WAITED = INT64_MAX;
  static std::map<std::pair<const InOutBase *, uint32_t>, int64_t> processWriters;

  InOutBase::InOutBase() : M(meta){
    mainSelTrackCache = INVALID_TRACK_ID;
    videoPageReserve = 0;
    pageFullReason = FRAME_REFUSED_PAGE_FULL;
    thisData = 0;
    thisDataLen = 0;
  }

  /// Returns the ID of the main selected track, or 0 if no tracks are selected.
  /// The main track is the first video track, if any, and otherwise the first other track.
  /// Returns INVALID_TRACK_ID if there are no valid selected tracks.
  /// Refreshes the metadata to make sure we don't return unloaded tracks.
  size_t InOutBase::getMainSelectedTrack(){
    // Check if cached value still valid, otherwise recalculate
    if (mainSelTrackCache != INVALID_TRACK_ID && meta.trackLoaded(mainSelTrackCache)){
      return mainSelTrackCache;
    }
    if (!userSelect.size()){return INVALID_TRACK_ID;}
    size_t bestSoFar = INVALID_TRACK_ID;
    meta.reloadReplacedPagesIfNeeded();
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      if (meta.trackLoaded(it->first)){
        if (meta.getType(it->first) == "video"){
          mainSelTrackCache = it->first;
          return it->first;
        }
        bestSoFar = it->first;
      }
    }
    mainSelTrackCache = bestSoFar;
    return bestSoFar;
  }

  void InOutBase::trackSelectionChanged(){
    mainSelTrackCache = INVALID_TRACK_ID;
  }

  /// Starts the buffering of a new page.
  ///
  /// Does not do any actual buffering, just sets the right bits for buffering to go right.
  ///
  /// Buffering itself is done by bufferNext().
  ///\param tid The trackid of the page to start buffering
  ///\param pageNumber The number of the page to start buffering
  bool InOutBase::shouldLogPacketDrop(uint32_t packTrack) {
    return packetDropLogLimiter.shouldLog(packTrack, Util::bootMS());
  }

  bool InOutBase::bufferStart(size_t idx, uint32_t pageNumber, IPC::sharedPage & page, DTSC::Meta & aMeta){
    VERYHIGH_MSG("bufferStart for stream %s, track %zu, page %" PRIu32, streamName.c_str(), idx, pageNumber);
    // Initialize the stream metadata if it does not yet exist
#ifndef TSLIVE_INPUT
    if (!aMeta){aMeta.reInit(streamName);}
#endif

    pageLoadHadNoRoom = false;
    if (!aMeta.getValidTracks().size()){
      aMeta.clear();
      return false;
    }

    // If we are currently buffering a page, abandon it completely and print a message about this
    // This page will NEVER be deleted, unless we open it again later.
    if (page){
      WARN_MSG("Abandoning current page (%s) for track %zu", page.name.c_str(), idx);
      page.close();
    }

    Util::RelAccX &tPages = aMeta.pages(idx);

    uint32_t pageIdx = INVALID_KEY_NUM;
    Util::RelAccXFieldData firstKeyAccx = tPages.getFieldData("firstkey");
    for (uint32_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
      if (tPages.getInt(firstKeyAccx, i) == pageNumber){
        pageIdx = i;
        break;
      }
    }

    // If this is not a valid page number on this track, stop buffering this page.
    if (pageIdx == INVALID_KEY_NUM){
      WARN_MSG("Aborting page buffer start: %" PRIu32 " is not a valid page number on track %zu.", pageNumber, idx);
      std::stringstream test;
      for (uint32_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
        test << tPages.getInt("firstkey", i) << " ";
      }
      INFO_MSG("Valid page numbers: %s", test.str().c_str());
      ///\return false if the pagenumber is not valid for this track
      return false;
    }

    // If the page is already buffered, ignore this request
    if (isBuffered(idx, pageNumber, aMeta)){
      INFO_MSG("Page %" PRIu32 " on track %zu already buffered", pageNumber, idx);
      ///\return false if the page was already buffered.
      return false;
    }

    // Open the correct page for the data
    char pageId[NAME_BUFFER_SIZE];
    snprintf(pageId, NAME_BUFFER_SIZE, SHM_TRACK_DATA, streamName.c_str(), idx, pageNumber);
    uint64_t pageSize = tPages.getInt("size", pageIdx);
    std::string pageName(pageId);
    page.init(pageName, pageSize, true);

    if (!page){
      ERROR_MSG("Could not open page %s", pageId);
      return false;
    }
#ifdef __linux__
    // The page of a file is sparse: writing to it once shared memory ran out kills this input with
    // SIGBUS, and its readers wait for a page that never comes. Taking all of its memory now turns
    // that into a load that fails here, which readers answer and retry once other pages made room.
    // A live page takes its memory as frames arrive instead (see backLivePage). Like a growing live
    // page, a file page leaves the shared memory past dataPageGrowthLimit free: every other page,
    // of every process, is written without checking what is left, and dies by SIGBUS when nothing is.
    int reserved = 0;
    int reason = 0;
    if (!aMeta.getLive()) {
      struct statvfs shm;
      const auto overLimit = [&](uint64_t extra) {
        if (fstatvfs(page.handle, &shm)) { return false; }
        const uint64_t total = (uint64_t)shm.f_blocks * shm.f_frsize;
        const uint64_t used = (uint64_t)(shm.f_blocks - shm.f_bfree) * shm.f_frsize;
        const uint64_t limit = dataPageGrowthLimit(total, pageSize);
        return limit && used + extra > limit;
      };
      if (overLimit(pageSize)) {
        reserved = -1;
        reason = ENOSPC;
      } else {
        do { reserved = fallocate(page.handle, 0, 0, pageSize); } while (reserved && errno == EINTR);
        reason = reserved ? errno : 0;
        // Others may have taken memory at the same time: the check counts theirs once this page has its own.
        if (!reserved && overLimit(0)) {
          reserved = -1;
          reason = ENOSPC;
        }
      }
    }
    if (reserved && reason != EOPNOTSUPP) {
      // Readers keep asking for the page until it loads: one failure line per page until then.
      if (pagesWithoutRoom.insert(pageName).second) {
        FAIL_MSG("Could not load page %s: shared memory has no room for its %" PRIu64 " bytes (%s)", pageId, pageSize,
                 strerror(reason));
      }
      pageLoadHadNoRoom = true;
      page.master = true;
      page.close();
      return false;
    }
    if (pagesWithoutRoom.erase(pageName)) {
      INFO_MSG("Loading page %s now that shared memory has room for it", pageId);
    }
#endif

    // Make sure the data page is not destroyed when we are done buffering it later on.
    page.master = false;

    // Set the current offset to 0, to allow for using it in bufferNext()
    tPages.setInt("avail", 0, pageIdx);

    HIGH_MSG("Start buffering page %" PRIu32 " on track %zu successful", pageNumber, idx);
    return true;
  }

  /// Checks whether a given page was recently being written to
  /// \return True if the page is in the current live window, and thus not safe to remove
  bool InOutBase::isRecentLivePage(size_t idx, uint32_t pageNumber, uint64_t maxAge){
    // Base case: for nonlive situations no new data will be added
    if (!M.getLive()){
      return false;
    }
    // All pages at or after the current live page should not get removed. A track's first page is
    // number 0, so whether there is a current page depends on the entry, not on its number.
    const auto current = curPageNum.find(idx);
    if (current != curPageNum.end() && current->second <= pageNumber) { return true; }
    // Compare last timestamp on the track with the time of the first key of the page
    uint64_t lastMs = meta.getNowms(idx);
    uint64_t thisTime = meta.getTimeForKeyIndex(idx, pageNumber);
    if (lastMs - thisTime < maxAge) {
      return true;
    }
    // If there is no set curPageNum we are definitely not writing to it
    return false;
  }

  /// Removes a fully buffered page
  ///
  /// Does not do anything if the process is not standalone, in this case the master process will have an overloaded version of this function.
  ///\param tid The trackid to remove the page from
  ///\param pageNumber The number of the page to remove
  void InOutBase::bufferRemove(size_t idx, uint32_t pageNumber, uint32_t pageIdx){
    if (!standAlone){return;}// A different process will handle this for us

    Util::RelAccX &tPages = meta.pages(idx);
    Util::RelAccXFieldData firstKey = tPages.getFieldData("firstkey");

    if (pageIdx == INVALID_KEY_NUM){
      for (uint32_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
        if (tPages.getInt(firstKey, i) == pageNumber){
          pageIdx = i;
          break;
        }
      }
    }
    // If the given pagenumber is not a valid page on this track, do nothing
    if (pageIdx == INVALID_KEY_NUM){
      INFO_MSG("Can't remove page %" PRIu32 " on track %zu as the page has already been unloaded", pageNumber, idx);
      return;
    }

    HIGH_MSG("Removing page %" PRIu32 " on track %zu from the corresponding metaPage", pageNumber, idx);
    tPages.setInt("avail", 0, pageIdx);

    // Open the correct page
    char pageId[NAME_BUFFER_SIZE];
    snprintf(pageId, NAME_BUFFER_SIZE, SHM_TRACK_DATA, streamName.c_str(), idx, pageNumber);
    std::string pageName(pageId);
    IPC::sharedPage toErase;
    toErase.init(pageName, tPages.getInt("size", pageIdx), false, false);
    // Set the master flag so that the page will be destroyed once it leaves scope
    toErase.master = true;
    // Update the page on the tracks index page if needed
    uint64_t firstKeyNum = tPages.getInt(firstKey, pageIdx);
    uint64_t keyCount = tPages.getInt("keycount", pageIdx);
    uint64_t newFirstKey = M.getKeys(idx).getFirstValid();
    if (firstKeyNum + keyCount <= newFirstKey){
      HIGH_MSG("Page %" PRIu64 " track %zu has expired during the time it was kept cached in memory (contains up to key %" PRIu64 ", but the earliest key is %" PRIu64 "). Removing it now", firstKeyNum, idx, firstKeyNum + keyCount, newFirstKey);
      tPages.setInt("keycount", 0, pageIdx); //< Force removal by having avail and keycount both 0
    }else if (firstKeyNum < newFirstKey){
      uint64_t newPartCount = 0;
      DTSC::Keys keys = M.getKeys(idx);
      for (uint32_t i = newFirstKey; i < firstKeyNum + keyCount; i++){
        newPartCount += keys.getParts(i);
      }
      uint64_t partCount = tPages.getInt("parts", pageIdx);
      HIGH_MSG("Adjusting meta info for page %" PRIu64 " track %zu before unloading it. First key %" PRIu64
               " -> %" PRIu64 ". Key count %" PRIu64 " -> %" PRIu64 ". Part count %" PRIu64 " -> %" PRIu64,
               firstKeyNum, idx, firstKeyNum, newFirstKey, keyCount, keyCount - (newFirstKey - firstKeyNum), partCount, newPartCount);
      tPages.setInt("keycount", keyCount - (newFirstKey - firstKeyNum), pageIdx);
      tPages.setInt("parts", newPartCount, pageIdx);
      tPages.setInt("firstkey", newFirstKey, pageIdx);
    }
    // Delete pages from the tracks index page that will never contain any more
    for (uint32_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
      // An empty page at the live key boundary may still be receiving its first packet.
      if (tPages.getInt("keycount", i) || tPages.getInt("avail", i) || tPages.getInt(firstKey, i) >= newFirstKey) {
        break;
      }
      tPages.deleteRecords(1);
    }
    // Leaving scope here, the page will now be destroyed
  }

  /// Checks whether a key is buffered
  ///\param tid The trackid on which to locate the key
  ///\param keyNum The number of the keyframe to find
  bool InOutBase::isBuffered(size_t idx, uint32_t keyNum, DTSC::Meta & aMeta){
    ///\return The result of bufferedOnPage(tid, keyNum)
    return bufferedOnPage(idx, keyNum, aMeta) != INVALID_KEY_NUM;
  }

  /// Returns the pagenumber where this key is buffered on
  ///\param tid The trackid on which to locate the key
  ///\param keyNum The number of the keyframe to find
  uint32_t InOutBase::bufferedOnPage(size_t idx, uint32_t keyNum, DTSC::Meta & aMeta){
    Util::RelAccX &tPages = aMeta.pages(idx);

    for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
      uint64_t pageNum = tPages.getInt("firstkey", i);
      if (pageNum > keyNum) continue;
      uint64_t keyCount = tPages.getInt("keycount", i);
      if (!keyCount || pageNum + keyCount - 1 < keyNum) continue;
      uint64_t avail = tPages.getInt("avail", i);
      return avail ? pageNum : INVALID_KEY_NUM;
    }
    return INVALID_KEY_NUM;
  }

  /// Buffers the next packet on the currently opened page
  ///\param pack The packet to buffer
  bool InOutBase::bufferNext(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData, size_t packDataSize,
                             uint64_t packBytePos, bool isKeyframe, IPC::sharedPage & page, uint64_t duration) {
    return bufferNext(packTime, packOffset, packTrack, packData, packDataSize, packBytePos, isKeyframe, page, meta, duration);
  }

  /// Buffers the next packet on the currently opened page
  ///\param pack The packet to buffer
  bool InOutBase::bufferNext(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData,
                             size_t packDataSize, uint64_t packBytePos, bool isKeyframe, IPC::sharedPage & page,
                             DTSC::Meta & aMeta, uint64_t duration) {
    size_t packDataLen = DTSC::Packet::genericSize(packOffset, packBytePos, isKeyframe, packDataSize, duration);

    static bool multiWrong = false;
    // Save the trackid of the track for easier access
    if (packTrack == INVALID_TRACK_ID){
      WARN_MSG("Packet with id %" PRIu32 " has an invalid track", packTrack);
      return false;
    }

    // these checks were already done in bufferSinglePacket, but we check again just to be sure
    if (!aMeta.getVod() && packTime < aMeta.getLastms(packTrack)){
      DEBUG_MSG(((multiWrong == 0) ? DLVL_WARN : DLVL_HIGH),
                "Wrong order on track %" PRIu32 " ignored: %" PRIu64 " < %" PRIu64, packTrack,
                packTime, aMeta.getLastms(packTrack));
      multiWrong = true;
      return false;
    }
    // Do nothing if no page is opened for this track
    if (!page){
      INFO_MSG("Trying to buffer a packet on track %" PRIu32 ", but no page is initialized", packTrack);
      return false;
    }
    multiWrong = false;

    Util::RelAccX &tPages = aMeta.pages(packTrack);
    uint32_t pageIdx = 0;
    uint32_t currPagNum = atoi(page.name.data() + page.name.rfind('_') + 1);
    Util::RelAccXFieldData firstkey = tPages.getFieldData("firstkey");
    for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
      if (tPages.getInt(firstkey, i) == currPagNum){
        pageIdx = i;
        break;
      }
    }
    // Save the current write position
    uint64_t pageOffset = tPages.getInt("avail", pageIdx);
    uint64_t pageSize = tPages.getInt("size", pageIdx);
    INSANE_MSG("Current packet %" PRIu64 " on track %" PRIu32 " has an offset on page %s of %" PRIu64, packTime, packTrack, page.name.c_str(), pageOffset);
    // Do nothing when there is not enough free space on the page to add the packet.
    if (pageSize - pageOffset < packDataLen){
      FAIL_MSG("Track %" PRIu32 "p%" PRIu32 " : Pack %" PRIu64 "ms of %zub exceeds size %" PRIu64 " @ bpos %" PRIu64,
               packTrack, currPagNum, packTime, packDataLen, pageSize, pageOffset);
      if (!aMeta.getVod()) { markFrameRefused(pageFullReason, packTime, aMeta.getLastms(packTrack)); }
      return false;
    }
    if (!aMeta.getVod() && (pageOffset + packDataLen > DEFAULT_DATA_PAGE_SIZE || pageBacking.count(packTrack))) {
      const uint8_t refused = backLivePage(packTrack, page, pageSize, pageOffset, pageOffset + packDataLen, isKeyframe);
      if (refused != FRAME_REFUSED_NONE) {
        markFrameRefused(refused, packTime, aMeta.getLastms(packTrack));
        return false;
      }
    }

    // First generate only the payload on the correct destination
    // Leaves the 20 bytes in between empty to ensure the data is not accidentally read before it is
    // complete
    char *data = page.mapped + pageOffset;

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
    memcpy(data + offset + 11, packData ? packData : 0, packDataSize);
    // finish container with 0x0000EE
    memcpy(data + offset + 11 + packDataSize, "\000\000\356", 3);

    // Copy the remaining values in reverse order:
    // 8 byte timestamp
    Bit::htobll(page.mapped + pageOffset + 12, packTime);
    // The mapped track id
    Bit::htobl(page.mapped + pageOffset + 8, packTrack);
    // Write the size
    Bit::htobl(page.mapped + pageOffset + 4, packDataLen - 8);
    // write the 'DTP2' bytes to conclude the packet and allow for reading it
    memcpy(page.mapped + pageOffset, "DTP2", 4);

    DONTEVEN_MSG("Setting page %" PRIu32 " available to %" PRIu64, pageIdx, pageOffset + packDataLen);
    tPages.setInt("avail", pageOffset + packDataLen, pageIdx);
    return true;
  }

  /// Wraps up the buffering of a shared memory data page
  /// \param idx The track index of the page to finalize
  void InOutBase::liveFinalize(size_t idx){
    if (!livePage.count(idx)){return;}
    livePage[idx].close();
  }

  /// Buffers a live packet to a page.
  /// Calls bufferLivePacket with full arguments internally.
  void InOutBase::bufferLivePacket(const DTSC::Packet &packet){
    size_t idx = M.trackIDToIndex(packet.getTrackId(), getpid());
    if (idx == INVALID_TRACK_ID){
      INFO_MSG("Packet for track %zu has no valid index!", packet.getTrackId());
      return;
    }
    char *data;
    size_t dataLen;
    packet.getString("data", data, dataLen);
    bufferLivePacket(packet.getTime(), packet.getInt("offset"), idx, data, dataLen, packet.getInt("bpos"),
                     packet.getFlag("keyframe"), packet.getInt("duration"));
    /// \TODO META Build something that should actually be able to deal with "extra" values
  }

  /// Calls bufferLivePacket with additional argument for internal metadata reference internally.
  void InOutBase::bufferLivePacket(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData,
                                   size_t packDataSize, uint64_t packBytePos, bool isKeyframe, uint64_t duration) {
    bufferLivePacket(packTime, packOffset, packTrack, packData, packDataSize, packBytePos, isKeyframe, meta, duration);
  }

  ///Buffers the given packet data into the given metadata structure.
  ///Uses class member variables livePage and curPageNum internally for bookkeeping.
  ///These member variables are not (and should not, in the future) be accessed anywhere else.
  ///\param keySize For a keyframe: the bytes its whole key takes on a data page, or zero if unknown.
  void InOutBase::bufferLivePacket(uint64_t packTime, int64_t packOffset, uint32_t packTrack, const char *packData, size_t packDataSize,
                                   uint64_t packBytePos, bool isKeyframe, DTSC::Meta & aMeta,
                                   uint64_t duration, uint64_t keySize) {
    aMeta.reloadReplacedPagesIfNeeded();
    if (!aMeta) {
      if (shouldLogPacketDrop(packTrack)) {
        WARN_MSG("Dropping packet(s) on track %" PRIu32 ": stream metadata gone (rate-limited warning)", packTrack);
      }
      return;
    }
    aMeta.setLive(true);

    // Store the trackid for easier access
    // Do nothing if the trackid is invalid
    if (packTrack == INVALID_TRACK_ID){return;}

    if (Util::Config::binaryType.load(std::memory_order_relaxed) == Util::PROCESS) {
      measureJitterAgainstSource(packTrack, aMeta);
    }

    if (aMeta.hasEmbeddedFrames(packTrack)){
      aMeta.storeFrame(packTrack, packTime, packData, packDataSize);
      return;
    }

    // Store the trackid for easier access
    Util::RelAccX &tPages = aMeta.pages(packTrack);

    if (aMeta.getType(packTrack) != "video"){
      isKeyframe = false;
      if (!tPages.getEndPos() || !livePage[packTrack]){
        // Assume this is the first packet on the track
        isKeyframe = true;
      }else{
        if (packTime - tPages.getInt("lastkeytime", tPages.getEndPos() - 1) >= AUDIO_KEY_INTERVAL){
          isKeyframe = true;
        }
      }
    }

    // For live streams, ignore packets that make no sense
    // This also happens in bufferNext, with the same rules
    if (aMeta.getLive()){
      if (packTime < aMeta.getLastms(packTrack)){
        // Silent data loss otherwise — a writer whose clock disagrees with
        // the track's lastms loses every packet here. Warn, rate-limited.
        if (shouldLogPacketDrop(packTrack)) {
          WARN_MSG("Dropping out-of-order packet(s) on track %" PRIu32 ": %" PRIu64 " < %" PRIu64
                   " (rate-limited warning, more may follow silently)",
                   packTrack, packTime, aMeta.getLastms(packTrack));
        }
        noteLostFrame(packTime, packTime);
        return;
      }
      if (packTime > aMeta.getNowms(packTrack) + 30000 && aMeta.getNowms(packTrack)) {
        WARN_MSG("Sudden jump in timestamp from %" PRIu64 " to %" PRIu64, aMeta.getNowms(packTrack), packTime);
      }
    }
    
    uint64_t keyPage = 0; ///< For a keyframe, the entry in the page list of the page it goes on
    // Determine if we need to open the next page
    if (isKeyframe){
      updateTrackFromKeyframe(packTrack, packData, packDataSize, aMeta);
      // Pages only start at a keyframe and cannot grow while readers have them mapped, so a key of
      // known size is never started on a page it does not fit. A keyframe itself always has a known size.
      keySize = std::max<uint64_t>(keySize, DTSC::Packet::genericSize(packOffset, packBytePos, isKeyframe, packDataSize, duration));
      uint64_t newPageSize = std::max<uint64_t>(DEFAULT_DATA_PAGE_SIZE, keySize);
      if (aMeta.getType(packTrack) == "video") { newPageSize = std::max(newPageSize, videoPageReserve); }
      newPageSize = std::min<uint64_t>(newPageSize, UINT32_MAX); // The track's page list holds 32-bit sizes
      uint64_t endPage = tPages.getEndPos();
      size_t curPage = 0;
      size_t currPagNum = atoi(livePage[packTrack].name.data() + livePage[packTrack].name.rfind('_') + 1);
      Util::RelAccXFieldData firstkey = tPages.getFieldData("firstkey");
      for (uint64_t i = tPages.getDeleted(); i < tPages.getEndPos(); i++){
        if (tPages.getInt(firstkey, i) == currPagNum){
          curPage = i;
          break;
        }
      }

      // If there is no page, create it
      if (!livePage[packTrack]){
        size_t keyNum = aMeta.getKeyNumForTime(packTrack, packTime);
        if (keyNum == INVALID_KEY_NUM){
          curPageNum[packTrack] = 0;
        }else{
          curPageNum[packTrack] = aMeta.getKeyNumForTime(packTrack, packTime) + 1;
        }

        if ((tPages.getEndPos() - tPages.getDeleted()) >= tPages.getRCount()){
          aMeta.resizeTrack(packTrack, aMeta.fragments(packTrack).getRCount(), aMeta.keys(packTrack).getRCount(), aMeta.parts(packTrack).getRCount(), tPages.getRCount() * 2, "not enough pages");
        }

        // A page that could not be created is still the last one in the list: try that one again.
        const bool retry = endPage > tPages.getDeleted() && tPages.getInt("firstkey", endPage - 1) == curPageNum[packTrack] &&
          !tPages.getInt("keycount", endPage - 1) && !tPages.getInt("avail", endPage - 1);
        if (retry) { --endPage; }
        curPage = endPage;
        tPages.setInt("firstkey", curPageNum[packTrack], endPage);
        tPages.setInt("firsttime", packTime, endPage);
        tPages.setInt("size", newPageSize, endPage);
        tPages.setInt("keycount", 0, endPage);
        tPages.setInt("avail", 0, endPage);
        if (!retry) { tPages.addRecords(1); }
        DONTEVEN_MSG("Opening new page #%zu to track %" PRIu32, curPageNum[packTrack], packTrack);
        if (!bufferStart(packTrack, curPageNum[packTrack], livePage[packTrack], aMeta)){
          // if this fails, return instantly without actually buffering the packet
          WARN_MSG("Dropping packet %s:%" PRIu32 "@%" PRIu64, streamName.c_str(), packTrack, packTime);
          markFrameRefused(FRAME_REFUSED_NO_PAGE, packTime, aMeta.getLastms(packTrack));
          return;
        }
      }else{
        uint64_t prevPageTime = tPages.getInt("firsttime", curPage);
        const uint64_t pageUsed = tPages.getInt("avail", curPage);
        // Compare on 8 mb boundary, target duration and whether a key of known size still fits. Pages
        // are named after their first key, so one without a key cannot be followed by another.
        const bool hasKey = tPages.getInt("keycount", curPage);
        if (hasKey &&
            (pageUsed > FLIP_DATA_PAGE_SIZE || packTime - prevPageTime > FLIP_TARGET_DURATION ||
             pageUsed + keySize > tPages.getInt("size", curPage))) {
          // Create the book keeping data for the new page
          curPageNum[packTrack] = tPages.getInt("firstkey", curPage) + tPages.getInt("keycount", curPage);
          DONTEVEN_MSG("Live page transition from %" PRIu32 ":%" PRIu64 " to %" PRIu32 ":%zu", packTrack,
                  tPages.getInt("firstkey", curPage), packTrack, curPageNum[packTrack]);

          if ((tPages.getEndPos() - tPages.getDeleted()) >= tPages.getRCount()){
            aMeta.resizeTrack(packTrack, aMeta.fragments(packTrack).getRCount(), aMeta.keys(packTrack).getRCount(), aMeta.parts(packTrack).getRCount(), tPages.getRCount() * 2, "not enough pages");
          }
          // Finalize part count of the previous live page. packTrack indexes
          // aMeta, which differs from M when a provider input buffers into
          // the stream's live meta.
          uint64_t newPartCount = 0;
          DTSC::Keys keys = aMeta.getKeys(packTrack);
          uint64_t lastKey = tPages.getInt("firstkey", curPage) + tPages.getInt("keycount", curPage);
          for (uint32_t i = tPages.getInt("firstkey", curPage); i < lastKey; i++){
            newPartCount += keys.getParts(i);
          }
          tPages.setInt("parts", newPartCount, curPage);
          curPage = endPage;
          tPages.setInt("firstkey", curPageNum[packTrack], endPage);
          tPages.setInt("firsttime", packTime, endPage);
          tPages.setInt("size", newPageSize, endPage);
          tPages.setInt("keycount", 0, endPage);
          tPages.setInt("avail", 0, endPage);
          tPages.setInt("parts", 0, endPage);
          tPages.setInt("lastkeytime", 0, endPage);
          tPages.addRecords(1);
          if (livePage[packTrack]){livePage[packTrack].close();}
          DONTEVEN_MSG("Opening new page #%zu to track %" PRIu32, curPageNum[packTrack], packTrack);
          if (!bufferStart(packTrack, curPageNum[packTrack], livePage[packTrack], aMeta)){
            // if this fails, return instantly without actually buffering the packet
            WARN_MSG("Dropping packet %s:%" PRIu32 "@%" PRIu64, streamName.c_str(), packTrack, packTime);
            markFrameRefused(FRAME_REFUSED_NO_PAGE, packTime, aMeta.getLastms(packTrack));
            return;
          }
        }
      }
      keyPage = curPage;
    }
    if (!livePage[packTrack]) {
      if (shouldLogPacketDrop(packTrack)) {
        WARN_MSG("Dropping packet(s) on track %" PRIu32
                 ": page %zu not starting with a keyframe (rate-limited warning)",
                 packTrack, curPageNum[packTrack]);
      }
      if (aMeta.getLive()) { noteLostFrame(packTime, aMeta.getLastms(packTrack)); }
      return;
    }

    if (!livePage[packTrack].exists()){
      WARN_MSG("Data page '%s' was deleted - forcing source shutdown to prevent unstable state", livePage[packTrack].name.c_str());
      Util::logExitReason(ER_SHM_LOST, "data page was deleted, forcing shutdown to prevent unstable state");
      livePage[packTrack].close();
      kill(getpid(), SIGINT);
      return;
    }

    // Buffer the packet
    DONTEVEN_MSG("Buffering live packet (%zuB) @%" PRIu64 " ms on track %" PRIu32 " with offset %" PRIu64, packDataSize, packTime, packTrack, packOffset);
    // Readers find packets through the index, so it only lists packets that are on a page.
    if (!bufferNext(packTime, packOffset, packTrack, packData, packDataSize, packBytePos, isKeyframe,
                    livePage[packTrack], aMeta, duration)) {
      return;
    }
    if (isKeyframe) {
      DONTEVEN_MSG("Setting page %" PRIu64 " lastkeyTime to %" PRIu64 " and keycount to %" PRIu64,
                   tPages.getInt("firstkey", keyPage), packTime, tPages.getInt("keycount", keyPage) + 1);
      tPages.setInt("lastkeytime", packTime, keyPage);
      tPages.setInt("keycount", tPages.getInt("keycount", keyPage) + 1, keyPage);
    }
    aMeta.update(packTime, packOffset, packTrack, packDataSize, packBytePos, isKeyframe,
                 DTSC::Packet::genericSize(packOffset, packBytePos, isKeyframe, packDataSize, duration));
  }

  /// Gives a live data page memory up to end before a frame is written there. The page itself is
  /// sparse: writing to it once shared memory ran out kills the writer, and leaves nothing for the
  /// writers of any other stream either. This is done for a track from the first frame that needs a
  /// page larger than the default size, on that page and all its later ones (see
  /// dataPageGrowthLimit). The memory is taken before its total use is checked, so writers that do
  /// this at the same time all see each other's.
  /// \return FRAME_REFUSED_NONE if the page has the memory, otherwise why it does not.
  uint8_t InOutBase::backLivePage(uint32_t packTrack, IPC::sharedPage & page, uint64_t pageSize, uint64_t begin,
                                  uint64_t end, bool isKeyframe) {
#ifdef __linux__
    PageBacking & backing = pageBacking[packTrack];
    if (backing.name != page.name) {
      backing = PageBacking();
      backing.name = page.name;
      backing.end = begin;
    }
    // The frames after a refused one depend on it, up to the next key.
    if (backing.refused != FRAME_REFUSED_NONE && !isKeyframe) { return backing.refused; }
    backing.refused = FRAME_REFUSED_NONE;
    // Readers check the four bytes after the last frame for another one, and reading space that has
    // no memory takes memory as well.
    const uint64_t wanted = std::min<uint64_t>(pageSize, end + 4);
    if (wanted <= backing.end) { return FRAME_REFUSED_NONE; }

    const uint64_t steps = (wanted - backing.end + DATA_PAGE_GROWTH - 1) / DATA_PAGE_GROWTH;
    const uint64_t grown = std::min<uint64_t>(pageSize, backing.end + steps * DATA_PAGE_GROWTH);
    uint64_t total = 0, used = 0;
    const auto shmUsage = [&]() {
      struct statvfs shm;
      if (fstatvfs(page.handle, &shm)) { return false; }
      total = (uint64_t)shm.f_blocks * shm.f_frsize;
      used = (uint64_t)(shm.f_blocks - shm.f_bfree) * shm.f_frsize;
      return true;
    };
    // Without a reservation a page larger than the default has exactly the size its key needs.
    const uint64_t needed = (videoPageReserve || end <= DEFAULT_DATA_PAGE_SIZE) ? end : pageSize;
    if (!shmUsage()) {
      backing.refused = FRAME_REFUSED_SHM_BUSY;
    } else if (dataPageGrowthRefusal(total, used, needed) == FRAME_REFUSED_SHM_SMALL) {
      backing.refused = FRAME_REFUSED_SHM_SMALL;
    } else {
      int result;
      do { result = fallocate(page.handle, 0, backing.end, grown - backing.end); } while (result && errno == EINTR);
      if (result || !shmUsage()) {
        backing.refused = FRAME_REFUSED_SHM_BUSY;
      } else {
        backing.refused = dataPageGrowthRefusal(total, used, end);
      }
      if (!result && backing.refused != FRAME_REFUSED_NONE) {
        fallocate(page.handle, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, backing.end, grown - backing.end);
      }
    }
    if (backing.refused != FRAME_REFUSED_NONE) {
      FAIL_MSG("Track %" PRIu32 ": page %s cannot get memory up to %" PRIu64 " bytes: %" PRIu64 " of %" PRIu64
               " bytes of shared memory are in use and the limit is %" PRIu64,
               packTrack, page.name.c_str(), end, used, total, dataPageGrowthLimit(total, needed));
      return backing.refused;
    }
    backing.end = grown;
#endif
    return FRAME_REFUSED_NONE;
  }

  /// Records on the stream state page that a frame is missing from the stream, so that a
  /// processing recording of it cannot end as complete. The first reason is kept. The frame also
  /// counts as lost (noteLostFrame), with prevMs the newest time stored on its track.
  void InOutBase::markFrameRefused(uint8_t reason, uint64_t packTime, uint64_t prevMs) {
    noteLostFrame(packTime, prevMs);
    if (!lostFrameState || lostFrameState.len <= STRMSTATE_FRAME_REFUSED_OFFSET) { return; }
    if (lostFrameState.mapped[STRMSTATE_FRAME_REFUSED_OFFSET] == FRAME_REFUSED_NONE) {
      lostFrameState.mapped[STRMSTATE_FRAME_REFUSED_OFFSET] = reason;
    }
  }

  /// Adds a frame of the live stream that was not stored to the runs of lost frames on its state
  /// page (Mist::MediaGaps), so a recording can report what it misses. The hole starts at prevMs,
  /// the newest time stored on the track of the frame, when that is shortly before it.
  void InOutBase::noteLostFrame(uint64_t packTime, uint64_t prevMs) {
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_STATE, streamName.c_str());
    // A restarted buffer makes a new page under the same name.
    if (!lostFrameState || lostFrameState.name != pageName || !lostFrameState.exists()) {
      lostFrameState.init(pageName, STRMSTATE_PAGE_LEN, false, false);
    }
    if (!lostFrameState) { return; }
    const bool holeFromPrev = prevMs < packTime && packTime - prevMs <= MediaGaps::mergeMs;
    MediaGaps::record(lostFrameState.mapped, lostFrameState.len, holeFromPrev ? prevMs : packTime, packTime);
  }

  /// In a process: called by a reader of the process to record which tracks of which stream it
  /// reads and how far, for measureJitterAgainstSource(). `waited` tells that the reader had read all
  /// its source had since the previous call, and waited for more until now.
  void InOutBase::publishProcessSource(uint64_t readMs, bool waited) {
    std::set<size_t> tracks;
    for (const auto & it : userSelect) {
      if (it.first != INVALID_TRACK_ID) { tracks.insert(it.first); }
    }
    if (!waited && tracks == publishedSource.tracks && streamName == publishedSource.stream && readMs == publishedSource.readMs) {
      return;
    }
    publishedSource.stream = streamName;
    publishedSource.tracks = tracks;
    publishedSource.readMs = readMs;
    std::lock_guard<std::mutex> guard(processSourcesMutex);
    processSources[this] = publishedSource;
    if (!waited || !readMs) { return; }
    // Writers go by the reader that is furthest; one that waits behind it holds nothing up.
    for (const auto & source : processSources) {
      if (source.second.readMs > readMs) { return; }
    }
    const int64_t lead = (int64_t)readMs - (int64_t)Util::bootMS();
    for (auto & writer : processWriters) { writer.second = std::min(writer.second, lead); }
  }

  /// A process writes what it makes from the tracks it reads, so its tracks can only be as late as
  /// its source made them. A source that went silent, or whose feed the buffer paused, leaves the
  /// process nothing to work on: what it writes next arrives late by that gap, which is lateness
  /// of the source (measured on the source tracks) and no jitter of the tracks of the process.
  /// Their jitter is therefore measured against the source time the process has read up to
  /// instead of the wall clock. A source that resumes after a feed pause can hand over seconds at
  /// once; the newest time it made available then runs ahead of what the process could work on
  /// yet, so the newest available time only counts for readers that have read nothing. The reader
  /// can be seconds into such a burst by the time the first packet made of it is written. That packet
  /// is late by the time since the source came back, so the clock goes on from where the reader
  /// waited, from the moment that wait ended. A live source advances at real time, so the delay of
  /// the processing itself and its variation still count.
  void InOutBase::measureJitterAgainstSource(uint32_t packTrack, DTSC::Meta & aMeta) {
    std::map<const InOutBase *, ReadTracks> sources;
    uint64_t reachableMs = UINT64_MAX;
    {
      std::lock_guard<std::mutex> guard(processSourcesMutex);
      sources = processSources;
      followsProcessSource = true;
      int64_t & lead = processWriters.insert(std::make_pair(std::make_pair(this, packTrack), NOT_WAITED)).first->second;
      if (lead != NOT_WAITED) { reachableMs = lead + (int64_t)Util::bootMS(); }
      lead = NOT_WAITED;
    }
    bool known = false;
    uint64_t newestMs = 0;
    for (const auto & source : sources) {
      if (source.first == this || !source.second.readMs) { continue; }
      known = true;
      newestMs = std::max(newestMs, source.second.readMs);
    }
    if (known) {
      aMeta.setJitterSourceClock(packTrack, newestMs, reachableMs);
      return;
    }
    for (const auto & source : sources) {
      if (source.first == this) { continue; }
      DTSC::Meta *srcMeta = &aMeta;
      if (source.second.stream != aMeta.getStreamName()) {
        srcMeta = &sourceMetas[source.second.stream];
        if (*srcMeta) {
          srcMeta->reloadReplacedPagesIfNeeded();
        } else {
          srcMeta->reInit(source.second.stream, false);
        }
        if (!*srcMeta) { continue; }
      }
      const std::set<size_t> valid = srcMeta->getValidTracks();
      for (const size_t track : source.second.tracks) {
        if (track == packTrack || !valid.count(track)) { continue; }
        known = true;
        newestMs = std::max(newestMs, srcMeta->getLastms(track));
      }
    }
    // Without a reader the process gets nothing new: the clock stays where the source last was.
    if (known) { aMeta.setJitterSourceClock(packTrack, newestMs); }
  }

  InOutBase::~InOutBase() {
    if (publishedSource.stream.empty() && !followsProcessSource) { return; }
    std::lock_guard<std::mutex> guard(processSourcesMutex);
    processSources.erase(this);
    auto writer = processWriters.lower_bound(std::make_pair(this, 0));
    while (writer != processWriters.end() && writer->first.first == this) { writer = processWriters.erase(writer); }
  }

  ///Handles updating track metadata from a new keyframe, if applicable
  void InOutBase::updateTrackFromKeyframe(uint32_t packTrack, const char *packData, size_t packDataSize, DTSC::Meta & aMeta){
    if (aMeta.getCodec(packTrack) == "H264"){
      //H264 packets are 4-byte size-prepended NAL units
      size_t offset = 0;
      while (offset+4 < packDataSize){
        uint32_t nalLen = Bit::btohl(packData+offset);
        if (nalLen+offset+4 > packDataSize){
          FAIL_MSG("Corrupt H264 keyframe packet: NAL unit of size %" PRIu32 " at position %zu exceeds packet size of %zu", nalLen, offset, packDataSize);
          return;
        }
        uint8_t nalType = (packData[offset+4] & 0x1F);
        if (nalType == 7){//SPS, update width/height/FPS
          h264::sequenceParameterSet sps = h264::sequenceParameterSet(packData + offset + 4, nalLen);
          if (sps) {
            aMeta.setWidth(packTrack, sps.chars.width);
            aMeta.setHeight(packTrack, sps.chars.height);
            aMeta.setFpks(packTrack, sps.chars.fps * 1000);
          }
        }
        offset += nalLen+4;
      }
    }
    if (aMeta.getCodec(packTrack) == "VP8" && packDataSize >= 10) {
      //VP8 packets have a simple header for keyframes
      //Reference: https://www.rfc-editor.org/rfc/rfc6386.html#section-9.1
      if (packData[3] == 0x9d && packData[4] == 0x01 && packData[5] == 0x2a){
        //Probably a valid key frame
        uint16_t pixWidth = Bit::btohs_le(packData+6);
        uint16_t pixHeight = Bit::btohs_le(packData+8);
        uint32_t w = pixWidth & 0x3fff;
        uint32_t h = pixHeight & 0x3fff;
        switch (pixWidth >> 14){
          case 1: w *= 5/4; break;
          case 2: w *= 5/3; break;
          case 3: w *= 2; break;
        }
        switch (pixHeight >> 14){
          case 1: h *= 5/4; break;
          case 2: h *= 5/3; break;
          case 3: h *= 2; break;
        }
        aMeta.setWidth(packTrack, w);
        aMeta.setHeight(packTrack, h);
      }
    }
  }



}// namespace Mist
