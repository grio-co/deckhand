// Test movie writer for the FFmpeg builds: a small MPEG-4 (or, failing that, Motion-JPEG) movie in an MP4/MOV container with
// FFmpeg's built-in encoders, so the decoder test needs no external tool. Frame i is solid grey 10 + 8*i. Short key frame
// interval (5) so seeks and reverse play cross several groups of pictures.
#if defined(DECKHAND_VIDEO_FFMPEG)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/version.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "deckhand/video/orientation.hpp"
#include "deckhand/video/testing.hpp"

namespace deckhand::video {
namespace {

struct Writer {
  AVFormatContext* oc = nullptr;
  AVCodecContext* ctx = nullptr;
  AVFrame* yuv = nullptr;
  AVPacket* pkt = nullptr;
  SwsContext* sws = nullptr;
  bool io_open = false;
  ~Writer() {
    sws_freeContext(sws);
    av_packet_free(&pkt);
    av_frame_free(&yuv);
    avcodec_free_context(&ctx);
    if (oc) {
      if (io_open) avio_closep(&oc->pb);
      avformat_free_context(oc);
    }
  }
};

bool drain(Writer& w, AVStream* st, AVFrame* frame, std::string* err) {
  int r = avcodec_send_frame(w.ctx, frame);
  if (r < 0) {
    *err = "encoder refused a picture";
    return false;
  }
  for (;;) {
    r = avcodec_receive_packet(w.ctx, w.pkt);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return true;
    if (r < 0) {
      *err = "encoder failed";
      return false;
    }
    av_packet_rescale_ts(w.pkt, w.ctx->time_base, st->time_base);
    w.pkt->stream_index = st->index;
    if (av_interleaved_write_frame(w.oc, w.pkt) < 0) {
      *err = "cannot write the movie";
      return false;
    }
  }
}

bool try_write(const char* codec_name, AVPixelFormat pix, const std::string& path, int width, int height, int frames,
               double fps, const Orientation* orient, std::string* err) {
  const AVCodec* enc = avcodec_find_encoder_by_name(codec_name);
  if (!enc) {
    *err = std::string("no ") + codec_name + " encoder";
    return false;
  }
  Writer w;
  if (avformat_alloc_output_context2(&w.oc, nullptr, nullptr, path.c_str()) < 0 || !w.oc) {
    *err = "no container for this file name";
    return false;
  }
  AVStream* st = avformat_new_stream(w.oc, nullptr);
  w.ctx = avcodec_alloc_context3(enc);
  w.pkt = av_packet_alloc();
  w.yuv = av_frame_alloc();
  if (!st || !w.ctx || !w.pkt || !w.yuv) {
    *err = "out of memory";
    return false;
  }
  const AVRational rate = av_d2q(fps, 100000);
  w.ctx->width = width;
  w.ctx->height = height;
  w.ctx->time_base = av_inv_q(rate);
  w.ctx->framerate = rate;
  w.ctx->pix_fmt = pix;
  w.ctx->gop_size = 5;
  w.ctx->max_b_frames = 0;
  w.ctx->bit_rate = 2000000;
  if (w.oc->oformat->flags & AVFMT_GLOBALHEADER) w.ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  if (avcodec_open2(w.ctx, enc, nullptr) < 0) {
    *err = std::string("cannot open the ") + codec_name + " encoder";
    return false;
  }
  if (avcodec_parameters_from_context(st->codecpar, w.ctx) < 0) {
    *err = "cannot set up the stream";
    return false;
  }
  if (orient) {
    // the container's display matrix (16.16 fixed point, row-major as in the MP4 track header)
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 102)
    AVPacketSideData* sd = av_packet_side_data_new(&st->codecpar->coded_side_data, &st->codecpar->nb_coded_side_data,
                                                   AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(std::int32_t), 0);
    std::int32_t* m = sd ? reinterpret_cast<std::int32_t*>(sd->data) : nullptr;
#else
    std::int32_t* m = reinterpret_cast<std::int32_t*>(av_stream_new_side_data(st, AV_PKT_DATA_DISPLAYMATRIX, 9 * sizeof(std::int32_t)));
#endif
    if (!m) {
      *err = "cannot store the rotation";
      return false;
    }
    const std::int32_t v[9] = {orient->a * 65536, orient->b * 65536, 0, orient->c * 65536, orient->d * 65536, 0, 0, 0, 1 << 30};
    for (int i = 0; i < 9; ++i) m[i] = v[i];
  }
  st->time_base = w.ctx->time_base;
  st->avg_frame_rate = rate;
  if (avio_open(&w.oc->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) {
    *err = "cannot create the file";
    return false;
  }
  w.io_open = true;
  if (avformat_write_header(w.oc, nullptr) < 0) {
    *err = "cannot write the movie header";
    return false;
  }
  w.yuv->format = pix;
  w.yuv->width = width;
  w.yuv->height = height;
  if (av_frame_get_buffer(w.yuv, 0) < 0) {
    *err = "out of memory";
    return false;
  }
  w.sws = sws_getContext(width, height, AV_PIX_FMT_BGRA, width, height, pix, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (!w.sws) {
    *err = "no colour conversion";
    return false;
  }
  std::vector<std::uint8_t> bgra(static_cast<std::size_t>(width) * height * 4, 255);
  for (int i = 0; i < frames; ++i) {
    const std::uint8_t g = static_cast<std::uint8_t>(std::min(255, 10 + 8 * i));
    if (orient) {
      // top left red, top right green, bottom left blue, bottom right white
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
          std::uint8_t* p = &bgra[(static_cast<std::size_t>(y) * width + x) * 4];
          const bool right = x >= width / 2, bottom = y >= height / 2;
          const bool white = right && bottom;
          p[0] = white || (bottom && !right) ? 255 : 0;
          p[1] = white || (right && !bottom) ? 255 : 0;
          p[2] = white || (!right && !bottom) ? 255 : 0;
        }
    } else {
      for (std::size_t k = 0; k < bgra.size(); k += 4) bgra[k] = bgra[k + 1] = bgra[k + 2] = g;
    }
    const std::uint8_t* src[4] = {bgra.data(), nullptr, nullptr, nullptr};
    const int sstride[4] = {width * 4, 0, 0, 0};
    if (av_frame_make_writable(w.yuv) < 0) {
      *err = "out of memory";
      return false;
    }
    sws_scale(w.sws, src, sstride, 0, height, w.yuv->data, w.yuv->linesize);
    w.yuv->pts = i;
    if (!drain(w, st, w.yuv, err)) return false;
  }
  if (!drain(w, st, nullptr, err)) return false;
  if (av_write_trailer(w.oc) < 0) {
    *err = "cannot finish the movie";
    return false;
  }
  return true;
}

}  // namespace

namespace {
bool write_any(const std::string& path, int width, int height, int frames, double fps, const Orientation* orient,
               std::string* error) {
  std::string err;
  if (try_write("mpeg4", AV_PIX_FMT_YUV420P, path, width, height, frames, fps, orient, &err)) return true;
  std::string err2;
  if (try_write("mjpeg", AV_PIX_FMT_YUVJ420P, path, width, height, frames, fps, orient, &err2)) return true;
  if (error) *error = err + "; " + err2;
  return false;
}
}  // namespace

bool write_test_video(const std::string& path, int width, int height, int frames, double fps, std::string* error) {
  return write_any(path, width, height, frames, fps, nullptr, error);
}

bool write_test_video_oriented(const std::string& path, int width, int height, int frames, double fps, int clockwise_degrees,
                               bool mirror, std::string* error) {
  const Orientation o = make_orientation(clockwise_degrees, mirror);
  return write_any(path, width, height, frames, fps, &o, error);
}

}  // namespace deckhand::video
#endif
