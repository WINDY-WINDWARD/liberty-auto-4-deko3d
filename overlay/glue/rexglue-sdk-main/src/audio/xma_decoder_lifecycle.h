#pragma once

#include <cerrno>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
}

#if defined(__SWITCH__)
// thirdparty/ffmpeg-switch/wmaprodec_rex.c: restores the post-init decode
// state of an open xmaframes decoder (same format) without reopening it.
extern "C" int rex_xmaframes_reset(AVCodecContext* avctx);
#endif

namespace rex::audio {

// Called under the owning XmaContext lock, never from the CoreAudio callback.
// The bundled raw-frame XMA codec has no complete flush callback. An explicit
// guest context clear/release therefore requires a fresh codec, even when the
// next voice uses the same format. Buffer refills, pause/resume and loop wraps
// are stream continuations and must not set reset_pending.
//
// Returns 1 for a new decoder, 0 for continuation, or a negative FFmpeg error.
// A failed replacement keeps reset_pending set: the old stream cannot be used
// as a fallback. Construct before replacing so partial init cannot leak state.
inline int PrepareXmaDecoderForStream(AVCodec* codec, AVCodecContext*& current,
                                     AVFrame* frame, bool& reset_pending,
                                     int sample_rate, int channels,
                                     bool soft_reset = false) {
  if (!codec || !frame || sample_rate <= 0 || channels < 1 || channels > 2) {
    reset_pending = true;
    return AVERROR(EINVAL);
  }
  if (!reset_pending && current && avcodec_is_open(current) &&
      current->sample_rate == sample_rate && current->channels == channels) {
    return 0;
  }

#if defined(__SWITCH__)
  if (soft_reset && reset_pending && current && avcodec_is_open(current) &&
      current->sample_rate == sample_rate && current->channels == channels) {
    avcodec_flush_buffers(current);
    if (rex_xmaframes_reset(current) == 0) {
      av_frame_unref(frame);
      reset_pending = false;
      return 1;
    }
  }
#endif
  reset_pending = true;
  AVCodecContext* replacement = avcodec_alloc_context3(codec);
  if (!replacement) return AVERROR(ENOMEM);
  replacement->sample_rate = sample_rate;
  replacement->channels = channels;
  const int result = avcodec_open2(replacement, codec, nullptr);
  if (result < 0) {
    avcodec_free_context(&replacement);
    return result;
  }

  av_frame_unref(frame);
  avcodec_free_context(&current);
  current = replacement;
  reset_pending = false;
  return 1;
}

}  // namespace rex::audio
