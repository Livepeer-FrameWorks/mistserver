
#pragma once

#include "jpeg_framing.h"
#include "output.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace Mist {
  class OutJPEGReceiver : public Output {
    public:
      OutJPEGReceiver(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
      ~OutJPEGReceiver();
      static void init(Util::Config *cfg, JSON::Value & capa);
      void sendNext() {}
      static bool listenMode(Util::Config *config) { return true; }
      bool isReadyForPlay() { return true; }
      void requestHandler(bool readable);

    private:
      Util::ResizeablePointer bufferJPEG;
      Util::ResizeablePointer bufferH264;
      Util::ResizeablePointer ppsInfo;
      Util::ResizeablePointer spsInfo;
      size_t trkIdx;
      const AVCodec *codec_H264; ///< Output codec for libav
      const AVCodec *codec_JPEG; ///< Input codec for libav
      AVCodecContext *context_H264; ///< Output context for libav
      AVCodecContext *context_JPEG; ///< Input context for libav
      AVFrame *frame_JPEG; ///< Raw frame data for libav
      AVFrame *frame_H264; ///< frame_JPEG converted to the encoder's pixel format and size
      SwsContext *convert; ///< Converts decoded JPEG frames for the encoder
      uint64_t offset;
      bool isKey;

      std::string getStatsName();
      void printError(std::string preamble, int code);
      bool decodeJPEG(const uint8_t *data, size_t size);
      bool encodeH264();
      AVFrame *encoderFrame();
      bool retrievePacket();
      void sendH264();
      void setInit();

    protected:
      inline virtual bool keepGoing() { return config->is_active && (!listenMode(config) || myConn); }
  };
} // namespace Mist

typedef Mist::OutJPEGReceiver mistOut;
