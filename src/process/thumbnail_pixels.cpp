#include "thumbnail_pixels.h"

#include <cstring>

extern "C" {
#include "libswscale/swscale.h"
}

namespace Mist {
  namespace ThumbnailPixels {
    bool fromRgb(const uint8_t *rgb, uint32_t width, uint32_t height, AVFrame *frame) {
      if (!rgb || !width || !height || !frame) { return false; }
      // The scaler's vector code reads whole blocks, which run past the last
      // pixel of a row. A frame buffer has that room after every row and after
      // the last one; the caller's tightly packed image does not.
      AVFrame *source = av_frame_alloc();
      if (!source) { return false; }
      source->width = width;
      source->height = height;
      source->format = AV_PIX_FMT_RGB24;
      SwsContext *converter = NULL;
      bool converted = false;
      if (av_frame_get_buffer(source, 0) >= 0) {
        const size_t rowBytes = (size_t)width * 3;
        for (uint32_t row = 0; row < height; ++row) {
          memcpy(source->data[0] + (size_t)row * source->linesize[0], rgb + row * rowBytes, rowBytes);
        }
        converter = sws_getContext(width, height, AV_PIX_FMT_RGB24, width, height, (AVPixelFormat)frame->format,
                                   SWS_BILINEAR, NULL, NULL, NULL);
        converted =
          converter && sws_scale(converter, source->data, source->linesize, 0, height, frame->data, frame->linesize) > 0;
      }
      if (converter) { sws_freeContext(converter); }
      av_frame_free(&source);
      return converted;
    }
  } // namespace ThumbnailPixels
} // namespace Mist
