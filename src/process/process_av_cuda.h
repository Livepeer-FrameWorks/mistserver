#pragma once
#include "process_av_hardware.h"

#include <string>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}

namespace Mist {
  /// Whether a decoded device frame goes to the encoder without passing through system memory.
  /// The encoder's upload pool holds one software format, such as 8-bit 4:2:0, so a frame with
  /// another one (10-bit, 4:2:2) is converted in system memory first. VideoToolbox scales on the
  /// device, CUDA frames stay only at their decoded size.
  inline bool keepVideoOnDevice(const AVFrame *input, const AVCodecContext *encoder, bool unchanged) {
    if (!input || !encoder || input->format != encoder->pix_fmt) { return false; }
    if (input->format != AV_PIX_FMT_VIDEOTOOLBOX && (input->format != AV_PIX_FMT_CUDA || !unchanged)) { return false; }
    if (!input->hw_frames_ctx || !encoder->hw_frames_ctx) { return false; }
    const AVHWFramesContext *source = (const AVHWFramesContext *)input->hw_frames_ctx->data;
    const AVHWFramesContext *target = (const AVHWFramesContext *)encoder->hw_frames_ctx->data;
    return source->sw_format != AV_PIX_FMT_NONE && source->sw_format == target->sw_format;
  }
  inline int prepareHardwareEncodeFrame(AVFrame *input, AVCodecContext *encoder, AVFrame *upload, const AVFrame *& prepared,
                                        int (*acquire)(AVCodecContext *, AVFrame *) = acquireHardwareUploadFrame,
                                        int (*transfer)(AVFrame *, const AVFrame *, int) = av_hwframe_transfer_data) {
    prepared = 0;
    if (!input || !encoder || !upload) { return AVERROR(EINVAL); }
    if (input->format == encoder->pix_fmt && input->hw_frames_ctx && encoder->hw_frames_ctx &&
        input->hw_frames_ctx->data == encoder->hw_frames_ctx->data) {
      prepared = input;
      return 0;
    }
    int result = acquire(encoder, upload);
    if (result < 0) { return result; }
    const AVPixFmtDescriptor *description = av_pix_fmt_desc_get((AVPixelFormat)input->format);
    if (description && (description->flags & AV_PIX_FMT_FLAG_HWACCEL) && input->format != AV_PIX_FMT_CUDA) {
      if (!input->hw_frames_ctx) { return AVERROR(EINVAL); }
      const AVHWFramesContext *source = (const AVHWFramesContext *)input->hw_frames_ctx->data;
      AVFrame *download = av_frame_alloc();
      if (!download) { return AVERROR(ENOMEM); }
      download->format = source->sw_format;
      download->width = input->width;
      download->height = input->height;
      result = transfer(download, input, 0);
      if (result >= 0) { result = transfer(upload, download, 0); }
      av_frame_free(&download);
    } else {
      result = transfer(upload, input, 0);
    }
    if (result < 0) { return result; }
    result = av_frame_copy_props(upload, input);
    if (result < 0) { return result; }
    prepared = upload;
    return 0;
  }

  inline bool cudaDownloadFilters(const AVFrame *frame, std::string & filters) {
    filters.clear();
    if (!frame) { return false; }
    if (frame->format != AV_PIX_FMT_CUDA) { return true; }
    if (!frame->hw_frames_ctx) { return false; }
    const AVHWFramesContext *pool = (const AVHWFramesContext *)frame->hw_frames_ctx->data;
    const char *format = av_get_pix_fmt_name(pool->sw_format);
    if (!format) { return false; }
    filters = std::string("hwdownload,format=") + format;
    return true;
  }
} // namespace Mist
