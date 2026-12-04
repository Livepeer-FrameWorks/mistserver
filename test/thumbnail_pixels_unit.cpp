#include "../src/process/thumbnail_pixels.h"

#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

// The image ends on the last byte before a page that cannot be read, so a
// conversion that reads past its width * height * 3 bytes is killed.
static bool convertsWithinTheImage(uint32_t width, uint32_t height, AVPixelFormat pixels) {
  const size_t page = getpagesize();
  const size_t length = (size_t)width * height * 3;
  const size_t span = (length + page - 1) / page * page;
  uint8_t *mapping = (uint8_t *)mmap(0, span + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (mapping == MAP_FAILED || mprotect(mapping + span, page, PROT_NONE)) { return false; }
  uint8_t *rgb = mapping + span - length;
  for (size_t i = 0; i < length; ++i) { rgb[i] = (uint8_t)(i * 7); }

  AVFrame *frame = av_frame_alloc();
  if (!frame) { return false; }
  frame->width = width;
  frame->height = height;
  frame->format = pixels;
  bool converted = av_frame_get_buffer(frame, 0) >= 0 && Mist::ThumbnailPixels::fromRgb(rgb, width, height, frame);
  // The first pixel is (0, 7, 14); a conversion that read the image gives it a dark luma.
  converted = converted && frame->data[0][0] < 40;
  av_frame_free(&frame);
  munmap(mapping, span + page);
  return converted;
}

int main() {
  // Widths around the vector block sizes of the scaler, and the sprite tile
  // width that production thumbnails use.
  const uint32_t widths[] = {1, 15, 16, 17, 31, 33, 130, 133, 134, 135, 160, 426, 854};
  const AVPixelFormat formats[] = {AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUV420P, AV_PIX_FMT_NV12};
  for (uint32_t width : widths) {
    for (AVPixelFormat pixels : formats) {
      fprintf(stderr, "converting %ux90 to format %d\n", width, (int)pixels);
      if (!convertsWithinTheImage(width, 90, pixels)) {
        fprintf(stderr, "conversion of %ux90 to format %d failed\n", width, (int)pixels);
        return 1;
      }
    }
  }
  return 0;
}
