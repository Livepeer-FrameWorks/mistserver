#pragma once

#include <cstdint>

extern "C" {
#include "libavutil/frame.h"
}

namespace Mist {
  namespace ThumbnailPixels {
    /// Converts tightly packed RGB24 rows of width * height pixels into an
    /// allocated frame of the same size. Only those width * height * 3 bytes
    /// of rgb are read.
    bool fromRgb(const uint8_t *rgb, uint32_t width, uint32_t height, AVFrame *frame);
  } // namespace ThumbnailPixels
} // namespace Mist
