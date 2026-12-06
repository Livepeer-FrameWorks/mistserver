#include "input_av.h"

#include "../../lib/av_codec_map.h"

#include <mist/ac3.h>
#include <mist/defines.h>
#include <mist/orientation.h>
#include <mist/stream.h>
#include <mist/urireader.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <tuple>
extern "C" {
#include <libavutil/aes.h>
#include <libavutil/display.h>
#include <libavutil/opt.h>
}

namespace {
  /// What libav reads as the "location" option of a resource: the URL that a redirect led to,
  /// against which libav resolves the relative URIs of a playlist (see sourceClass).
  struct SourceLocation {
      const AVClass *avClass = 0;
      char *location = 0;
  };

  /// libav reads a network source only through HTTP::URIReader, which applies the rules of
  /// HTTP::restrictToSource to every address it connects to, redirects included. libav's own
  /// network protocols resolve and connect without those rules.
  struct SourceIO {
      HTTP::URIReader reader;
      /// The position in the resource of the next byte libav reads.
      int64_t pos = 0;
      /// Where the part of the resource that was asked for ends, or -1 when it runs to the end.
      int64_t end = -1;
      /// For an AES-128 encrypted resource (an HLS segment): the cipher, the IV for the next block,
      /// the encrypted bytes that are not decrypted yet and the decrypted bytes libav has not read.
      AVAES *aes = 0;
      uint8_t iv[16];
      std::string encrypted;
      std::string decrypted;
      bool encryptedEnded = false;
      SourceLocation where;
      /// Whether this is an HLS playlist (-1 while that is not known yet), the text of its line that
      /// is not read to its end yet, and what its lines so far set for the segments that follow: the
      /// key (empty for none) and the byte range, as libav reads them.
      int playlist = -1;
      std::string line;
      std::string key;
      int64_t rangeSize = -1;
      int64_t rangeOffset = 0;
      ~SourceIO() {
        av_free(aes);
        av_free(where.location);
      }
  };

  const AVOption locationOptions[] = {
    {"location", "The URL a redirect led to", offsetof(SourceLocation, location), AV_OPT_TYPE_STRING, {0}, 0, 0, AV_OPT_FLAG_DECODING_PARAM},
    {0}};

  /// The class of a SourceLocation, which holds the location option.
  const AVClass *locationClass() {
    static AVClass cls = []() {
      AVClass c;
      memset(&c, 0, sizeof(c));
      c.class_name = "MistSourceLocation";
      c.item_name = av_default_item_name;
      c.option = locationOptions;
      c.version = LIBAVUTIL_VERSION_INT;
      return c;
    }();
    return &cls;
  }

  void *locationOf(void *obj, void *prev) {
    return prev ? 0 : &((SourceIO *)((AVIOContext *)obj)->opaque)->where;
  }

  /// The class of an AVIOContext that reads through a SourceIO. As for libav's own protocols, its
  /// "location" option is the URL a redirect led to: libav resolves the relative URIs of an HLS or
  /// DASH playlist against it, and so does scanPlaylist.
  const AVClass *sourceClass() {
    static AVClass cls = []() {
      AVClass c;
      memset(&c, 0, sizeof(c));
      c.class_name = "MistSource";
      c.item_name = av_default_item_name;
      c.version = LIBAVUTIL_VERSION_INT;
      c.child_next = locationOf;
      return c;
    }();
    return &cls;
  }

  /// A byte range of a resource that an HLS playlist names, as a segment (or initialization
  /// section) or as the key of a segment with that byte range. libav before 7.1.2 opens a key with
  /// the options of the segment it decrypts, so with the byte range of that segment.
  struct HlsRange {
      std::string url;
      int64_t offset;
      int64_t end;
      bool key;
      bool operator<(const HlsRange & other) const {
        return std::tie(url, offset, end, key) < std::tie(other.url, other.offset, other.end, other.key);
      }
  };
  /// The byte ranges the HLS playlists read so far name, and the order to forget them in.
  std::set<HlsRange> hlsRanges;
  std::deque<HlsRange> hlsRangeOrder;

  void rememberRange(const std::string & url, int64_t offset, int64_t end, bool key) {
    const HlsRange range = {url, offset, end, key};
    if (!hlsRanges.insert(range).second) { return; }
    hlsRangeOrder.push_back(range);
    if (hlsRangeOrder.size() > 4096) {
      hlsRanges.erase(hlsRangeOrder.front());
      hlsRangeOrder.pop_front();
    }
  }

  /// Whether libav opens url with the byte range of a segment to read it as that segment's key: a
  /// playlist names it as the key of a segment with that range, and none names that range of it as
  /// a segment. Such an open is byte for byte the one of a segment otherwise, so a resource that
  /// is a key in one place and a segment in another is read as each.
  bool isKeyOpen(const std::string & url, int64_t offset, int64_t end) {
    const std::string target = HTTP::URL(url).getUrl();
    return hlsRanges.count({target, offset, end, true}) && !hlsRanges.count({target, offset, end, false});
  }

  /// The value of an attribute of a playlist tag (NAME=value or NAME="value", comma separated).
  std::string attribute(const std::string & line, const std::string & name) {
    size_t pos = line.find(':');
    pos = pos == std::string::npos ? line.size() : pos + 1;
    while (pos < line.size()) {
      while (pos < line.size() && (line[pos] == ',' || line[pos] == ' ')) { ++pos; }
      const size_t equals = line.find('=', pos);
      if (equals == std::string::npos) { return ""; }
      const std::string attr = line.substr(pos, equals - pos);
      std::string value;
      pos = equals + 1;
      if (pos < line.size() && line[pos] == '"') {
        const size_t close = line.find('"', pos + 1);
        value = line.substr(pos + 1, close == std::string::npos ? std::string::npos : close - pos - 1);
        pos = close == std::string::npos ? line.size() : close + 1;
      } else {
        const size_t comma = line.find(',', pos);
        value = line.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = comma == std::string::npos ? line.size() : comma;
      }
      if (attr == name) { return value; }
    }
    return "";
  }

  /// A URI of a playlist, resolved as libav resolves it: against the location of the playlist.
  std::string resolve(const SourceIO & io, const std::string & uri) {
    return HTTP::URL(io.where.location ? io.where.location : "").link(uri).getUrl();
  }

  /// Remembers what a line of a playlist sets or names, as libav reads it (parse_playlist in
  /// libavformat/hls.c): a byte range runs on from the end of the previous one when it gives no
  /// offset, and a segment without one starts the next at offset 0.
  void scanLine(SourceIO & io, const std::string & line) {
    if (!line.compare(0, 11, "#EXT-X-KEY:")) {
      const std::string method = attribute(line, "METHOD");
      const std::string uri = attribute(line, "URI");
      io.key = (method == "AES-128" || method == "SAMPLE-AES") && uri.size() ? resolve(io, uri) : "";
      return;
    }
    if (!line.compare(0, 17, "#EXT-X-BYTERANGE:")) {
      io.rangeSize = strtoll(line.c_str() + 17, 0, 10);
      const size_t at = line.find('@', 17);
      if (at != std::string::npos) { io.rangeOffset = strtoll(line.c_str() + at + 1, 0, 10); }
      return;
    }
    if (!line.compare(0, 11, "#EXT-X-MAP:")) {
      const std::string uri = attribute(line, "URI");
      const std::string range = attribute(line, "BYTERANGE");
      if (uri.empty() || range.empty()) { return; }
      const int64_t size = strtoll(range.c_str(), 0, 10);
      const size_t at = range.find('@');
      const int64_t offset = at == std::string::npos ? 0 : strtoll(range.c_str() + at + 1, 0, 10);
      rememberRange(resolve(io, uri), offset, offset + size, false);
      if (io.key.size()) { rememberRange(io.key, offset, offset + size, true); }
      return;
    }
    if (line.empty() || line[0] == '#') { return; }
    if (io.rangeSize < 0) {
      io.rangeOffset = 0;
      return;
    }
    rememberRange(resolve(io, line), io.rangeOffset, io.rangeOffset + io.rangeSize, false);
    if (io.key.size()) { rememberRange(io.key, io.rangeOffset, io.rangeOffset + io.rangeSize, true); }
    io.rangeOffset += io.rangeSize;
    io.rangeSize = -1;
  }

  /// Reads the byte ranges and keys an HLS playlist names from the bytes libav reads of it. At the
  /// end of the resource (len 0) its last line is read as well.
  void scanPlaylist(SourceIO & io, const uint8_t *data, size_t len) {
    if (!io.playlist) { return; }
    io.line.append((const char *)data, len);
    if (io.playlist < 0) {
      if (io.line.size() < 7 && len) { return; }
      io.playlist = !io.line.compare(0, 7, "#EXTM3U");
      if (!io.playlist) {
        io.line.clear();
        return;
      }
    }
    size_t newline;
    while ((newline = io.line.find('\n')) != std::string::npos) {
      std::string text = io.line.substr(0, newline);
      if (text.size() && text[text.size() - 1] == '\r') { text.erase(text.size() - 1); }
      scanLine(io, text);
      io.line.erase(0, newline + 1);
    }
    if (!len) {
      scanLine(io, io.line);
      io.line.clear();
    }
  }

  /// Reads up to size bytes of the resource, never past its end. Returns 0 at the end.
  int readRaw(SourceIO & io, uint8_t *buf, int size) {
    if (io.end >= 0) {
      if (io.pos >= io.end) { return 0; }
      if (size > io.end - io.pos) { size = io.end - io.pos; }
    }
    char *data = 0;
    size_t len = 0;
    io.reader.readSome(data, len, size);
    if (!len) { return 0; }
    memcpy(buf, data, len);
    io.pos += len;
    return len;
  }

  /// Decrypts AES-128-CBC with PKCS#7 padding, as the HLS AES-128 method encrypts a segment. The
  /// last block is held back until the resource ends, because only that one carries the padding.
  int readDecrypted(SourceIO & io, uint8_t *buf, int size) {
    while (io.decrypted.empty() && !io.encryptedEnded) {
      uint8_t chunk[16384];
      const int got = readRaw(io, chunk, sizeof(chunk));
      if (got > 0) {
        io.encrypted.append((const char *)chunk, got);
      } else {
        io.encryptedEnded = true;
      }
      size_t blocks = io.encrypted.size() / 16;
      if (!io.encryptedEnded && blocks && io.encrypted.size() % 16 == 0) { --blocks; }
      if (io.encryptedEnded && io.encrypted.size() % 16) { return AVERROR_INVALIDDATA; }
      if (!blocks) { continue; }
      std::string plain(blocks * 16, '\0');
      av_aes_crypt(io.aes, (uint8_t *)&plain[0], (const uint8_t *)io.encrypted.data(), blocks, io.iv, 1);
      io.encrypted.erase(0, blocks * 16);
      if (io.encryptedEnded) {
        const uint8_t padding = plain[plain.size() - 1];
        if (!padding || padding > 16) { return AVERROR_INVALIDDATA; }
        plain.resize(plain.size() - padding);
      }
      io.decrypted.swap(plain);
    }
    if (io.decrypted.empty()) { return AVERROR_EOF; }
    const int len = std::min((size_t)size, io.decrypted.size());
    memcpy(buf, io.decrypted.data(), len);
    io.decrypted.erase(0, len);
    return len;
  }

  int sourceRead(void *opaque, uint8_t *buf, int size) {
    SourceIO & io = *(SourceIO *)opaque;
    if (io.aes) { return readDecrypted(io, buf, size); }
    const int len = readRaw(io, buf, size);
    scanPlaylist(io, buf, len);
    return len ? len : AVERROR_EOF;
  }

  int64_t sourceSeek(void *opaque, int64_t offset, int whence) {
    SourceIO & io = *(SourceIO *)opaque;
    // A decrypted resource is read once, from its start to its end.
    if (io.aes) { return -1; }
    const size_t size = io.reader.getSize();
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) { return size == std::string::npos ? -1 : (int64_t)size; }
    int64_t target = offset;
    if (whence == SEEK_CUR) {
      target += io.pos;
    } else if (whence == SEEK_END) {
      if (size == std::string::npos) { return -1; }
      target += size;
    } else if (whence != SEEK_SET) {
      return -1;
    }
    if (target < 0 || !io.reader.seek(target)) { return -1; }
    io.pos = target;
    return target;
  }

  /// The integer value of a libav option, or fallback when it is not set.
  int64_t intOption(AVDictionary *options, const char *name, int64_t fallback) {
    const AVDictionaryEntry *entry = options ? av_dict_get(options, name, 0, 0) : 0;
    return entry ? strtoll(entry->value, 0, 10) : fallback;
  }

  /// Fills 16 bytes from the 32 hexadecimal digits of a libav option. False if it is not that.
  bool hexOption(AVDictionary *options, const char *name, uint8_t *out) {
    const AVDictionaryEntry *entry = options ? av_dict_get(options, name, 0, 0) : 0;
    if (!entry || strlen(entry->value) != 32) { return false; }
    for (size_t i = 0; i < 16; ++i) {
      unsigned int byte = 0;
      if (!isxdigit((unsigned char)entry->value[2 * i]) || !isxdigit((unsigned char)entry->value[2 * i + 1]) ||
          sscanf(entry->value + 2 * i, "%2x", &byte) != 1) {
        return false;
      }
      out[i] = byte;
    }
    return true;
  }

  /// Opens a URL through HTTP::URIReader, as an AVIOContext for libav. The options are those libav
  /// gives its own protocols: "offset" and "end_offset" ask for a part of the resource (the byte
  /// range of an HLS segment), and a "crypto+" or "crypto:" URL asks for the resource behind it,
  /// decrypted with the "key" and "iv" options. A key that libav opens with the byte range of the
  /// segment it decrypts is read whole (see isKeyOpen).
  int openSource(const std::string & url, SourceIO *& io, AVIOContext *& pb, AVDictionary *options = 0) {
    std::string inner = url;
    const bool encrypted = !url.compare(0, 7, "crypto+") || !url.compare(0, 7, "crypto:");
    if (encrypted) { inner = url.substr(7); }
    io = new SourceIO;
    if (encrypted) {
      uint8_t key[16];
      io->aes = av_aes_alloc();
      if (!io->aes || !hexOption(options, "key", key) || !hexOption(options, "iv", io->iv) || av_aes_init(io->aes, key, 128, 1)) {
        delete io;
        io = 0;
        return AVERROR(EINVAL);
      }
    }
    int64_t offset = intOption(options, "offset", 0);
    io->end = intOption(options, "end_offset", -1);
    if (!encrypted && isKeyOpen(inner, offset, io->end)) {
      offset = 0;
      io->end = -1;
    }
    if (offset < 0 || (io->end >= 0 && io->end < offset) || !io->reader.open(HTTP::URL(inner))) {
      delete io;
      io = 0;
      return AVERROR(EACCES);
    }
    io->where.avClass = locationClass();
    io->where.location = av_strdup(io->reader.getReadURI().getUrl().c_str());
    if (offset && !io->reader.seek(offset)) {
      // Without range requests, the bytes before the part that was asked for are read and dropped.
      while (io->pos < offset) {
        uint8_t skipped[16384];
        const int got = readRaw(*io, skipped, std::min((int64_t)sizeof(skipped), offset - io->pos));
        if (!got) {
          delete io;
          io = 0;
          return AVERROR(EIO);
        }
      }
    }
    io->pos = offset;
    const int bufferSize = 32768;
    unsigned char *buffer = (unsigned char *)av_malloc(bufferSize);
    pb = buffer ? avio_alloc_context(buffer, bufferSize, 0, io, sourceRead, 0, sourceSeek) : 0;
    if (!pb) {
      av_free(buffer);
      delete io;
      io = 0;
      return AVERROR(ENOMEM);
    }
    pb->av_class = sourceClass();
    pb->seekable = !io->aes && io->reader.isSeekable() ? AVIO_SEEKABLE_NORMAL : 0;
    return 0;
  }

  void closeSource(SourceIO *& io, AVIOContext *& pb) {
    if (pb) {
      av_freep(&pb->buffer);
      avio_context_free(&pb);
    }
    delete io;
    io = 0;
  }

  /// What a demuxer opens besides the source itself (such as HLS playlists, segments and keys) is
  /// read the same way, so the same rules apply to it.
  int nestedOpen(AVFormatContext *, AVIOContext **pb, const char *url, int flags, AVDictionary **options) {
    if (flags & AVIO_FLAG_WRITE) { return AVERROR(EACCES); }
    SourceIO *io = 0;
    *pb = 0;
    return openSource(url, io, *pb, options ? *options : 0);
  }

  int nestedClose(AVFormatContext *, AVIOContext *pb) {
    if (!pb) { return 0; }
    SourceIO *io = (SourceIO *)pb->opaque;
    closeSource(io, pb);
    return 0;
  }

#if LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(59, 10, 100)
  void nestedCloseVoid(AVFormatContext *s, AVIOContext *pb) {
    nestedClose(s, pb);
  }
#endif

  /// The scheme of a source, or an empty string for a local path.
  std::string sourceScheme(const std::string & source) {
    const size_t colon = source.find(':');
    if (colon == std::string::npos || !colon) { return ""; }
    for (size_t i = 0; i < colon; ++i) {
      const char c = source[i];
      if (!isalnum((unsigned char)c) && c != '+' && c != '-' && c != '.') { return ""; }
    }
    return source.substr(0, colon);
  }
} // namespace

namespace Mist{
  InputAV::InputAV(Util::Config *cfg) : Input(cfg){
    pFormatCtx = 0;
    sourceIO = 0;
    sourcePB = 0;
    capa["name"] = "AV";
    capa["desc"] =
        "This input uses libavformat to read any type of file. Unfortunately this input cannot be "
        "redistributed, but it is a great tool for testing the other file-based inputs against.";
    capa["source_match"] = "/*";
    capa["source_prefill"] = "/";
    capa["source_syntax"] = "/[path/to/][file_name]";
    capa["source_help"] = "Location where MistServer can find the input file.";
    capa["source_file"] = "$source";
    capa["priority"] = 1;
    capa["codecs"].null();
#if (LIBAVFORMAT_VERSION_MAJOR < 59)
    av_register_all();
#endif
    const AVCodec *cInfo = 0;
#if (LIBAVCODEC_VERSION_MAJOR < 59)
    while ((cInfo = av_codec_next(cInfo)) != 0){
#else
    void *i = 0;
    while ((cInfo = av_codec_iterate(&i))) {
#endif
      if (cInfo->type == AVMEDIA_TYPE_VIDEO){capa["codecs"]["video"].append(cInfo->name);}
      if (cInfo->type == AVMEDIA_TYPE_AUDIO){capa["codecs"]["audio"].append(cInfo->name);}
      if (cInfo->type == AVMEDIA_TYPE_SUBTITLE){capa["codecs"]["subtitle"].append(cInfo->name);}
    }
  }

  InputAV::~InputAV(){
    if (pFormatCtx){avformat_close_input(&pFormatCtx);}
    closeSource();
  }

  void InputAV::closeSource() {
    SourceIO *io = (SourceIO *)sourceIO;
    ::closeSource(io, sourcePB);
    sourceIO = 0;
  }

  bool InputAV::checkArguments(){
    if (config->getString("input") == "-"){
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Input from stdin not yet supported");
      return false;
    }
    if (!config->getString("streamname").size()){
      if (config->getString("output") == "-"){
        Util::logExitReason(ER_FORMAT_SPECIFIC, "Output to stdout not yet supported");
        return false;
      }
    }else{
      if (config->getString("output") != "-"){
        Util::logExitReason(ER_FORMAT_SPECIFIC, "File output in player mode not supported");
        return false;
      }
    }
    return true;
  }

  bool InputAV::preRun(){
    // make sure all av inputs are registered properly, just in case
    // the constructor already does this, but under windows it doesn't remember that it has.
    // Very sad, that. We may need to get windows some medication for it.
#if (LIBAVFORMAT_VERSION_MAJOR < 59)
    av_register_all();
#endif

    // close any already open files
    if (pFormatCtx){
      avformat_close_input(&pFormatCtx);
      pFormatCtx = 0;
    }
    closeSource();

    // A local path is opened by libav itself. An HTTP(S) source, and everything its demuxer opens
    // besides it, is read through HTTP::URIReader. libav would open any other scheme with its own
    // protocols, which the source rules cannot check, so those are refused.
    const std::string source = config->getString("input");
    const std::string scheme = sourceScheme(source);
    AVDictionary *options = 0;
    if (scheme.size()) {
      if (scheme != "http" && scheme != "https") {
        Util::logExitReason(ER_READ_START_FAILURE, "This input only reads local files and HTTP(S) sources");
        return false;
      }
      pFormatCtx = avformat_alloc_context();
      if (!pFormatCtx) {
        Util::logExitReason(ER_READ_START_FAILURE, "Could not allocate a format context");
        return false;
      }
      SourceIO *io = 0;
      if (openSource(source, io, sourcePB)) {
        avformat_free_context(pFormatCtx);
        pFormatCtx = 0;
        Util::logExitReason(ER_READ_START_FAILURE, "Could not open %s", HTTP::logTarget(source).c_str());
        return false;
      }
      sourceIO = io;
      pFormatCtx->pb = sourcePB;
      pFormatCtx->io_open = nestedOpen;
#if LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(59, 10, 100)
      pFormatCtx->io_close = nestedCloseVoid;
#else
      pFormatCtx->io_close2 = nestedClose;
#endif
      // Nothing may open a network or local resource around these callbacks (such as the RTP
      // streams of an SDP description): no protocol matches this list.
      av_dict_set(&options, "protocol_whitelist", "none", 0);
      // The HLS demuxer reuses a connection only through libav's own HTTP protocol.
      av_dict_set(&options, "http_persistent", "0", 0);
    }

    // Open video file
    int ret = avformat_open_input(&pFormatCtx, source.c_str(), NULL, &options);
    av_dict_free(&options);
    if (ret != 0){
      char errstr[300];
      av_strerror(ret, errstr, 300);
      Util::logExitReason(ER_READ_START_FAILURE, "Could not open file: %s", errstr);
      return false; // Couldn't open file
    }

    // Retrieve stream information
    ret = avformat_find_stream_info(pFormatCtx, NULL);
    if (ret < 0){
      char errstr[300];
      av_strerror(ret, errstr, 300);
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Could not find stream info: %s", errstr);
      return false;
    }
    return true;
  }

  bool InputAV::readHeader(){
    if (!meta || (needsLock() && isSingular())){
      meta.reInit(isSingular() ? streamName : "");
    }
    for (unsigned int i = 0; i < pFormatCtx->nb_streams;++i){
      AVStream *strm = pFormatCtx->streams[i];
      size_t idx = meta.addTrack();
      meta.setID(idx, i);
      const char *mappedCodec = AVCodecMap::mistCodec(strm->codecpar->codec_id);
      if (*mappedCodec) {
        meta.setCodec(idx, mappedCodec);
      } else {
        const AVCodecDescriptor *desc = avcodec_descriptor_get(strm->codecpar->codec_id);
        meta.setCodec(idx, desc && desc->name ? desc->name : "?");
      }
      if (strm->codecpar->extradata_size){
        meta.setInit(idx, std::string((char *)strm->codecpar->extradata, strm->codecpar->extradata_size));
      }
      if (strm->codecpar->codec_type == AVMEDIA_TYPE_VIDEO){
        meta.setType(idx, "video");
        if (strm->avg_frame_rate.den && strm->avg_frame_rate.num){
          meta.setFpks(idx, (strm->avg_frame_rate.num * 1000) / strm->avg_frame_rate.den);
        }else{
          meta.setFpks(idx, 0);
        }
        const uint8_t *matrix = 0;
#if LIBAVFORMAT_VERSION_MAJOR >= 61
        const AVPacketSideData *side =
          av_packet_side_data_get(strm->codecpar->coded_side_data, strm->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
        if (side && side->size >= 9 * sizeof(int32_t)) { matrix = side->data; }
#elif LIBAVFORMAT_VERSION_MAJOR >= 59
        size_t matrixSize = 0;
        matrix = av_stream_get_side_data(strm, AV_PKT_DATA_DISPLAYMATRIX, &matrixSize);
        if (matrixSize < 9 * sizeof(int32_t)) { matrix = 0; }
#else
        int matrixSize = 0;
        matrix = av_stream_get_side_data(strm, AV_PKT_DATA_DISPLAYMATRIX, &matrixSize);
        if (matrixSize < 9 * sizeof(int32_t)) { matrix = 0; }
#endif
        if (matrix) {
          const int32_t *display = (const int32_t *)matrix;
          Mist::Orientation orientation;
          if (Mist::Orientation::fromMatrix(display[0], display[1], display[3], display[4], orientation)) {
            meta.setRotation(idx, orientation.rotation);
            meta.setMirror(idx, orientation.mirror);
          } else {
            WARN_MSG("Ignoring non-D4 video display matrix");
          }
        }
        meta.setWidth(idx, strm->codecpar->width);
        meta.setHeight(idx, strm->codecpar->height);
      }
      if (strm->codecpar->codec_type == AVMEDIA_TYPE_AUDIO){
        meta.setType(idx, "audio");
        meta.setRate(idx, strm->codecpar->sample_rate);
        meta.setSize(idx, strm->codecpar->frame_size);
#if (LIBAVUTIL_VERSION_MAJOR < 57 || (LIBAVUTIL_VERSION_MAJOR == 57 && LIBAVUTIL_VERSION_MINOR < 24))
        meta.setChannels(idx, strm->codecpar->channels);
#else
        meta.setChannels(idx, strm->codecpar->ch_layout.nb_channels);
#endif
      }
    }

    AVPacket packet;
    while (av_read_frame(pFormatCtx, &packet) >= 0){
      AVStream *strm = pFormatCtx->streams[packet.stream_index];
      long long packTime = (packet.dts * 1000 * strm->time_base.num / strm->time_base.den);
      long long packOffset = 0;
      bool isKey = false;
      if (packTime < 0){packTime = 0;}
      size_t idx = meta.trackIDToIndex(packet.stream_index);
      if (packet.flags & AV_PKT_FLAG_KEY && M.getType(idx) != "audio"){
        isKey = true;
      }
      if (packet.pts != AV_NOPTS_VALUE && packet.pts != packet.dts){
        const long long presentationTime = packet.pts * 1000 * strm->time_base.num / strm->time_base.den;
        packOffset = (presentationTime < 0 ? 0 : presentationTime) - packTime;
      }
      if (M.getCodec(idx) == "EAC-3" && !AC3::validDEC3(M.getInit(idx))) {
        const AC3::Header header = AC3::parse(packet.data, packet.size);
        if (header.valid && header.enhanced && header.streamType != 1) {
          meta.setInit(idx, AC3::makeDEC3(header));
          meta.setRate(idx, header.rate);
          meta.setChannels(idx, header.channels);
        }
      }
      meta.update(packTime, packOffset, idx, packet.size, packet.pos, isKey);
      av_packet_unref(&packet);
    }
    return true;
  }

  void InputAV::getNext(size_t wantIdx){
    AVPacket packet;
    while (av_read_frame(pFormatCtx, &packet) >= 0){
      // filter tracks we don't care about
      size_t idx = meta.trackIDToIndex(packet.stream_index);
      if (idx == INVALID_TRACK_ID){continue;}
      if (wantIdx != INVALID_TRACK_ID && idx != wantIdx){continue;}
      AVStream *strm = pFormatCtx->streams[packet.stream_index];
      long long packTime = (packet.dts * 1000 * strm->time_base.num / strm->time_base.den);
      long long packOffset = 0;
      bool isKey = false;
      if (packTime < 0){packTime = 0;}
      if (packet.flags & AV_PKT_FLAG_KEY && M.getType(idx) != "audio"){
        isKey = true;
      }
      if (packet.pts != AV_NOPTS_VALUE && packet.pts != packet.dts){
        const long long presentationTime = packet.pts * 1000 * strm->time_base.num / strm->time_base.den;
        packOffset = (presentationTime < 0 ? 0 : presentationTime) - packTime;
      }
      thisTime = packTime;
      thisIdx = idx;
      thisPacket.genericFill(packTime, packOffset, packet.stream_index,
                             (const char *)packet.data, packet.size, 0, isKey);
      av_packet_unref(&packet);
      return; // success!
    }
    thisPacket.null();
    preRun();
    // failure :-(
    Util::logExitReason(ER_UNKNOWN, "getNext failed");
  }

  void InputAV::seek(uint64_t seekTime, size_t idx){
    int stream_index = av_find_default_stream_index(pFormatCtx);
    // Convert ts to frame
    unsigned long long reseekTime =
        av_rescale(seekTime, pFormatCtx->streams[stream_index]->time_base.den,
                   pFormatCtx->streams[stream_index]->time_base.num);
    reseekTime /= 1000;
    unsigned long long seekStreamDuration = pFormatCtx->streams[stream_index]->duration;
    int flags = AVSEEK_FLAG_BACKWARD;
    if (reseekTime > 0 && reseekTime < seekStreamDuration){
      flags |= AVSEEK_FLAG_ANY; // H.264 I frames don't always register as "key frames" in FFmpeg
    }
    int ret = av_seek_frame(pFormatCtx, stream_index, reseekTime, flags);
    if (ret < 0){ret = av_seek_frame(pFormatCtx, stream_index, reseekTime, AVSEEK_FLAG_ANY);}
  }

}// namespace Mist
