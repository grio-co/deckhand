// Linux video decoder and still-picture reader on the FFmpeg libraries the audio decoder already links (libavformat,
// libavcodec, libavutil) plus libswscale for the BGRA conversion. Seek plus sequential decode on the shared decoder
// thread (threaded_source.hpp): reverse play re-decodes from the key frame before the wanted time into the cache.
// The stream's display matrix (phone rotation) is applied through orientation.hpp. Pictures larger than 1280 on the long side are
// scaled down while converting.
#if defined(DECKHAND_VIDEO_FFMPEG)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libavutil/frame.h>
#include <libavutil/version.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>

#include "deckhand/video/source.hpp"
#include "deckhand/video/orientation.hpp"
#include "image_internal.hpp"
#include "threaded_source.hpp"

namespace deckhand::video {
namespace {

constexpr int kMaxLongSide = 1280;
constexpr int kMaxDamaged = 100;  // damaged pictures in a row before the decoder gives up

std::string av_err(int e) {
  char buf[128] = {0};
  av_strerror(e, buf, sizeof buf);
  return buf;
}

// The display matrix of a stream (nullptr when it has none). FFmpeg 6.1+ keeps it in the codec parameters' coded side data;
// older versions in the stream's own side data (removed again in FFmpeg 7, hence the version split).
const std::int32_t* stream_display_matrix(const AVStream* st) {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 102)
  const AVPacketSideData* sd = av_packet_side_data_get(st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data,
                                                       AV_PKT_DATA_DISPLAYMATRIX);
  if (sd && sd->size >= 9 * sizeof(std::int32_t)) return reinterpret_cast<const std::int32_t*>(sd->data);
  return nullptr;
#else
  std::size_t size = 0;
  const std::uint8_t* d = av_stream_get_side_data(st, AV_PKT_DATA_DISPLAYMATRIX, &size);
  if (d && size >= 9 * sizeof(std::int32_t)) return reinterpret_cast<const std::int32_t*>(d);
  return nullptr;
#endif
}

// 3x3 display matrix (16.16 fixed point, row-major, as in the MP4 track header) to an Orientation.
Orientation orientation_of_matrix(const std::int32_t* m) {
  if (!m) return {};
  constexpr double k = 1.0 / 65536.0;
  return orientation_from_matrix(m[0] * k, m[1] * k, m[3] * k, m[4] * k);
}

// Everything FFmpeg owns for one file; only the decoder thread touches it after open().
class FfmpegBackend {
 public:
  ~FfmpegBackend() {
    sws_freeContext(sws_);
    av_frame_free(&frame_);
    av_packet_free(&pkt_);
    avcodec_free_context(&ctx_);
    avformat_close_input(&fmt_);
  }

  bool open(const std::string& path, ClipInfo* info, std::string* err) {
    int r = avformat_open_input(&fmt_, path.c_str(), nullptr, nullptr);
    if (r < 0) return fail(err, "cannot read the video file");
    if (avformat_find_stream_info(fmt_, nullptr) < 0) return fail(err, "cannot read the video file");
    stream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_ < 0) return fail(err, "the file has no video track");
    AVStream* st = fmt_->streams[stream_];
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return fail(err, "no decoder for this video format");
    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_ || avcodec_parameters_to_context(ctx_, st->codecpar) < 0) return fail(err, "cannot set up the decoder");
    ctx_->thread_count = 0;  // let FFmpeg pick
    if ((r = avcodec_open2(ctx_, codec, nullptr)) < 0) return fail(err, "cannot open the decoder: " + av_err(r));
    frame_ = av_frame_alloc();
    pkt_ = av_packet_alloc();
    if (!frame_ || !pkt_) return fail(err, "out of memory");
    tb_ = av_q2d(st->time_base);
    start_s_ = st->start_time != AV_NOPTS_VALUE ? st->start_time * tb_ : 0.0;
    double dur = 0;
    if (st->duration != AV_NOPTS_VALUE) dur = st->duration * tb_;
    if (!(dur > 0) && fmt_->duration != AV_NOPTS_VALUE) dur = static_cast<double>(fmt_->duration) / AV_TIME_BASE;
    AVRational fr = av_guess_frame_rate(fmt_, st, nullptr);
    double fps = fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 0;
    info->path = path;
    info->duration = std::isfinite(dur) && dur > 0 ? dur : 0;
    info->fps = fps > 0 ? fps : 30.0;
    orient_ = orientation_of_matrix(stream_display_matrix(st));
    oriented_size(orient_, ctx_->width, ctx_->height, &info->width, &info->height);
    if (info->width <= 0 || info->height <= 0 || info->duration <= 0) return fail(err, "the video file has no usable size or duration");
    fps_ = info->fps;
    return true;
  }

  bool seek(double t, std::string* err) {
    const std::int64_t ts = static_cast<std::int64_t>(std::llround((t + start_s_) / tb_));
    if (av_seek_frame(fmt_, stream_, ts, AVSEEK_FLAG_BACKWARD) < 0) {
      // Some streams cannot seek backwards from the very start: rewind to the beginning instead.
      if (av_seek_frame(fmt_, stream_, fmt_->streams[stream_]->start_time == AV_NOPTS_VALUE ? 0 : fmt_->streams[stream_]->start_time,
                        AVSEEK_FLAG_BACKWARD) < 0) {
        if (err) *err = "cannot seek in the video file";
        return false;
      }
    }
    avcodec_flush_buffers(ctx_);
    draining_ = false;
    eof_ = false;
    return true;
  }

  int next(FramePtr* out, std::string* err) {
    int damaged = 0;
    for (;;) {
      int r = avcodec_receive_frame(ctx_, frame_);
      if (r == 0) {
        *out = convert();
        av_frame_unref(frame_);
        if (!*out) {
          if (err) *err = "cannot convert the picture";
          return -1;
        }
        return 1;
      }
      if (r == AVERROR_EOF) return 0;
      // Some decoders report a damaged packet here instead of on send: skip it, up to a limit.
      if (r == AVERROR_INVALIDDATA && ++damaged <= kMaxDamaged) continue;
      if (r != AVERROR(EAGAIN)) {
        if (err) *err = "decode error: " + av_err(r);
        return -1;
      }
      if (draining_) return 0;
      // feed one more packet of the video stream
      for (;;) {
        r = av_read_frame(fmt_, pkt_);
        if (r < 0) {
          if (r != AVERROR_EOF && fmt_->pb && fmt_->pb->error) {
            if (err) *err = "read error: " + av_err(r);
            return -1;
          }
          avcodec_send_packet(ctx_, nullptr);
          draining_ = true;
          break;
        }
        if (pkt_->stream_index != stream_) {
          av_packet_unref(pkt_);
          continue;
        }
        r = avcodec_send_packet(ctx_, pkt_);
        av_packet_unref(pkt_);
        if (r < 0 && r != AVERROR(EAGAIN) && r != AVERROR_INVALIDDATA) {
          if (err) *err = "decode error: " + av_err(r);
          return -1;
        }
        break;  // a damaged packet (INVALIDDATA) is skipped
      }
    }
  }

 private:
  static bool fail(std::string* err, const std::string& m) {
    if (err) *err = m;
    return false;
  }

  FramePtr convert() {
    const int w = frame_->width, h = frame_->height;
    if (w <= 0 || h <= 0) return nullptr;
    int ow = w, oh = h;
    if (std::max(w, h) > kMaxLongSide) {
      const double k = static_cast<double>(kMaxLongSide) / std::max(w, h);
      ow = std::max(2, static_cast<int>(w * k) & ~1);
      oh = std::max(2, static_cast<int>(h * k) & ~1);
    }
    sws_ = sws_getCachedContext(sws_, w, h, static_cast<AVPixelFormat>(frame_->format), ow, oh, AV_PIX_FMT_BGRA,
                                SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_) return nullptr;
    auto f = std::make_shared<Frame>();
    f->width = ow;
    f->height = oh;
    f->bgra.assign(static_cast<std::size_t>(ow) * oh * 4, 255);
    std::int64_t pts = frame_->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) pts = frame_->pts;
    f->time = pts == AV_NOPTS_VALUE ? last_time_ + 1.0 / fps_ : std::max(0.0, pts * tb_ - start_s_);
    last_time_ = f->time;
    std::uint8_t* dst[4] = {f->bgra.data(), nullptr, nullptr, nullptr};
    int dstride[4] = {ow * 4, 0, 0, 0};
    sws_scale(sws_, frame_->data, frame_->linesize, 0, h, dst, dstride);
    for (std::size_t i = 3; i < f->bgra.size(); i += 4) f->bgra[i] = 255;
    if (!orient_.identity()) {
      auto up = std::make_shared<Frame>();
      up->time = f->time;
      orient_pixels(f->bgra.data(), ow, oh, static_cast<std::size_t>(ow) * 4, orient_, up.get());
      return up;
    }
    return f;
  }

  AVFormatContext* fmt_ = nullptr;
  AVCodecContext* ctx_ = nullptr;
  SwsContext* sws_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* pkt_ = nullptr;
  int stream_ = -1;
  double tb_ = 1, start_s_ = 0, fps_ = 30, last_time_ = 0;
  bool draining_ = false, eof_ = false;
  Orientation orient_;
};

}  // namespace

bool video_decoding_available() { return true; }

std::unique_ptr<FrameSource> open_video_file(const std::string& path, std::string* error) {
  auto be = std::make_unique<FfmpegBackend>();
  ClipInfo info;
  std::string err;
  if (!be->open(path, &info, &err)) {
    if (error) *error = err;
    return nullptr;
  }
  return std::make_unique<detail::ThreadedVideoSource<FfmpegBackend>>(std::move(be), std::move(info));
}

namespace detail {

// Pictures through the same libraries (png, jpeg, bmp, gif, tiff where FFmpeg was built with them). Fills BGRA, opaque.
bool decode_image_platform(const std::string& path, Frame* out, std::string* error) {
  auto fail = [&](const char* m) {
    if (error) *error = m;
    return false;
  };
  AVFormatContext* fmt = nullptr;
  if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return fail("cannot open picture");
  bool ok = false;
  AVCodecContext* ctx = nullptr;
  AVFrame* fr = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  SwsContext* sws = nullptr;
  do {
    if (avformat_find_stream_info(fmt, nullptr) < 0) break;
    const int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (si < 0) break;
    const AVCodec* codec = avcodec_find_decoder(fmt->streams[si]->codecpar->codec_id);
    if (!codec) break;
    ctx = avcodec_alloc_context3(codec);
    if (!ctx || avcodec_parameters_to_context(ctx, fmt->streams[si]->codecpar) < 0 || avcodec_open2(ctx, codec, nullptr) < 0) break;
    bool got = false;
    while (!got && av_read_frame(fmt, pkt) >= 0) {
      if (pkt->stream_index == si && avcodec_send_packet(ctx, pkt) >= 0) got = avcodec_receive_frame(ctx, fr) == 0;
      av_packet_unref(pkt);
    }
    if (!got) {
      avcodec_send_packet(ctx, nullptr);
      got = avcodec_receive_frame(ctx, fr) == 0;
    }
    const int w = fr->width, h = fr->height;
    // Orientation of a picture: the stream's matrix, or the one the decoder exported on the frame (EXIF in JPEG/WebP/PNG)
    Orientation orient = orientation_of_matrix(stream_display_matrix(fmt->streams[si]));
    if (got) {
      if (const AVFrameSideData* fsd = av_frame_get_side_data(fr, AV_FRAME_DATA_DISPLAYMATRIX))
        if (fsd->size >= 9 * sizeof(std::int32_t)) orient = orientation_of_matrix(reinterpret_cast<const std::int32_t*>(fsd->data));
    }
    if (!got || w <= 0 || h <= 0 || w > 16384 || h > 16384) break;
    sws = sws_getContext(w, h, static_cast<AVPixelFormat>(fr->format), w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) break;
    out->width = w;
    out->height = h;
    out->bgra.assign(static_cast<std::size_t>(w) * h * 4, 255);
    std::uint8_t* dst[4] = {out->bgra.data(), nullptr, nullptr, nullptr};
    int dstride[4] = {w * 4, 0, 0, 0};
    sws_scale(sws, fr->data, fr->linesize, 0, h, dst, dstride);
    for (std::size_t i = 3; i < out->bgra.size(); i += 4) out->bgra[i] = 255;
    if (!orient.identity()) {
      Frame upright;
      orient_pixels(out->bgra.data(), w, h, static_cast<std::size_t>(w) * 4, orient, &upright);
      out->width = upright.width;
      out->height = upright.height;
      out->bgra = std::move(upright.bgra);
    }
    ok = true;
  } while (false);
  sws_freeContext(sws);
  av_packet_free(&pkt);
  av_frame_free(&fr);
  avcodec_free_context(&ctx);
  avformat_close_input(&fmt);
  if (!ok) return fail("cannot decode picture");
  return true;
}

}  // namespace detail

}  // namespace deckhand::video
#endif
