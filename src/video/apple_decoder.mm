// macOS/iOS video decoder: AVAssetReader (hardware decode through VideoToolbox) on its own thread, with a small cache of
// decoded frames. frame_at never waits for the decoder. Video only; never touches audio tracks.
#if defined(__APPLE__)
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "deckhand/video/orientation.hpp"
#include "deckhand/video/source.hpp"
#include "deckhand/video/testing.hpp"
#include "image_internal.hpp"

namespace deckhand::video {
namespace {

constexpr std::size_t kMaxCache = 16;     // frames kept per clip
constexpr double kLook = 0.25;            // seconds decoded ahead of the play direction
constexpr double kForwardRange = 4.0;     // seconds one forward reader covers
constexpr int kMaxLongSide = 1280;        // decoded pictures are scaled down to this

class AppleVideoSource final : public FrameSource {
 public:
  AppleVideoSource(AVURLAsset* asset, AVAssetTrack* track, ClipInfo info, Orientation orient)
      : asset_(asset), track_(track), info_(std::move(info)), orient_(orient) {
    thread_ = std::thread([this] { worker(); });
  }
  ~AppleVideoSource() override {
    {
      std::lock_guard<std::mutex> lk(m_);
      stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
  }

  const ClipInfo& info() const override { return info_; }

  FramePtr frame_at(double t, double velocity, bool jumped) override {
    std::lock_guard<std::mutex> lk(m_);
    target_ = t;
    velocity_ = velocity;
    if (jumped) jumped_ = true;
    wake_ = true;
    cv_.notify_one();
    // Best frame at or before t; when t precedes everything cached, the earliest one.
    if (cache_.empty()) return nullptr;
    auto it = cache_.upper_bound(to_us(t));
    if (it != cache_.begin()) --it;
    const double gap = std::fabs(t - it->second->time);
    if (gap > 1.5) return nullptr;  // far from anything decoded: show the previous picture until the decoder catches up
    return it->second;
  }

  std::string error() const override {
    std::lock_guard<std::mutex> lk(m_);
    return error_;
  }

 private:
  static std::int64_t to_us(double s) { return static_cast<std::int64_t>(std::llround(s * 1e6)); }

  // ---- worker thread ----
  void worker() {
    @autoreleasepool {
      for (;;) {
        double t, vel;
        bool jumped, need;
        {
          std::unique_lock<std::mutex> lk(m_);
          cv_.wait_for(lk, std::chrono::milliseconds(empty_pause_ ? 100 : 15), [&] { return stop_ || wake_; });
          if (stop_) break;
          wake_ = false;
          t = target_;
          vel = velocity_;
          jumped = jumped_;
          jumped_ = false;
          need = needs_more(t, vel);
        }
        if (jumped) failed_ = false;  // a damaged part must not stop the video for good: a seek tries again
        if (!need || failed_) continue;
        @autoreleasepool { decode_step(t, vel, jumped); }
      }
    }
    reader_ = nil;
    output_ = nil;
  }

  // Called with m_ held.
  bool needs_more(double t, double vel) const {
    if (cache_.empty()) return true;
    auto it = cache_.upper_bound(to_us(t));
    const bool have_at = it != cache_.begin();
    double at = 0;
    if (have_at) {
      at = std::prev(it)->first / 1e6;
      if (t - at > 2.5 / std::max(1.0, info_.fps) + 0.02) return true;  // nothing close enough: a seek
    } else if (cache_.begin()->first / 1e6 > t + 0.05 && t > 0.05) {
      return true;
    }
    if (vel < 0) {
      const double lowest = cache_.begin()->first / 1e6;
      return lowest > std::max(0.0, t - kLook) + 1e-3 && lowest > 0.0;
    }
    if (eof_forward_) return false;
    if (vel == 0) return false;
    return cache_.rbegin()->first / 1e6 < t + kLook;
  }

  bool reader_suitable(double t, bool reverse) const {
    if (!reader_ || reverse_ != reverse || reverse) return false;
    return reader_last_ >= t - 0.5 && reader_last_ <= t + kLook + 1.0;
  }

  void start_reader(double t, bool reverse) {
    reader_ = nil;
    output_ = nil;
    double start, dur;
    const double total = info_.duration;
    if (reverse) {
      start = std::max(0.0, t - kLook - 0.05);
      dur = (t - start) + 2.0 / std::max(1.0, info_.fps);
    } else {
      start = std::max(0.0, t - 2.0 / std::max(1.0, info_.fps) - 0.02);
      dur = kForwardRange;
    }
    if (total > 0) dur = std::min(dur, std::max(total - start, 0.05));
    NSError* err = nil;
    AVAssetReader* r = [[AVAssetReader alloc] initWithAsset:asset_ error:&err];
    if (!r) return fail(err);
    NSDictionary* settings = @{
      (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
    };
    NSMutableDictionary* s = [settings mutableCopy];
    // the reader delivers the stored (unrotated) picture; info_ holds the upright size
    int w = 0, h = 0;
    oriented_size(orient_, info_.width, info_.height, &w, &h);
    if (std::max(w, h) > kMaxLongSide) {
      const double k = static_cast<double>(kMaxLongSide) / std::max(w, h);
      s[(id)kCVPixelBufferWidthKey] = @(std::max(2, static_cast<int>(w * k) & ~1));
      s[(id)kCVPixelBufferHeightKey] = @(std::max(2, static_cast<int>(h * k) & ~1));
    }
    AVAssetReaderTrackOutput* o = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track_ outputSettings:s];
    o.alwaysCopiesSampleData = NO;
    if (![r canAddOutput:o]) return fail(nil);
    [r addOutput:o];
    r.timeRange = CMTimeRangeMake(CMTimeMakeWithSeconds(start, 600), CMTimeMakeWithSeconds(dur, 600));
    if (![r startReading]) return fail(r.error);
    reader_ = r;
    output_ = o;
    reverse_ = reverse;
    range_end_ = start + dur;
    reader_last_ = start;
    got_in_range_ = 0;
    eof_forward_ = false;
  }

  void fail(NSError* err) {
    std::lock_guard<std::mutex> lk(m_);
    error_ = err ? std::string([[err localizedDescription] UTF8String]) : std::string("cannot start the video reader");
    failed_ = true;
    reader_ = nil;
    output_ = nil;
  }

  void decode_step(double t, double vel, bool jumped) {
    const bool reverse = vel < 0;
    if (jumped || !reader_suitable(t, reverse)) {
      // Keep the current reader while it is still useful for a forward read that merely needs more frames.
      start_reader(t, reverse);
      if (!reader_) return;
    }
    for (int i = 0; i < 6 && reader_; ++i) {
      CMSampleBufferRef sb = [output_ copyNextSampleBuffer];
      if (!sb) {
        const bool complete = reader_.status == AVAssetReaderStatusCompleted;
        if (reader_.status == AVAssetReaderStatusFailed) {
          fail(reader_.error);
          return;
        }
        const bool whole_clip_read = complete && (info_.duration <= 0 || range_end_ >= info_.duration - 0.01);
        std::lock_guard<std::mutex> lk(m_);
        if (!reverse && whole_clip_read) eof_forward_ = true;
        empty_pause_ = got_in_range_ == 0;
        reader_ = nil;
        output_ = nil;
        return;
      }
      FramePtr f = convert(sb);
      CFRelease(sb);
      if (!f) continue;
      reader_last_ = f->time;
      ++got_in_range_;
      std::lock_guard<std::mutex> lk(m_);
      empty_pause_ = false;
      cache_[to_us(f->time)] = std::move(f);
      prune(t);
    }
  }

  FramePtr convert(CMSampleBufferRef sb) {
    CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return nullptr;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return nullptr;
    auto f = std::make_shared<Frame>();
    f->time = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
    const int sw = static_cast<int>(CVPixelBufferGetWidth(pb));
    const int sh = static_cast<int>(CVPixelBufferGetHeight(pb));
    const std::size_t stride = CVPixelBufferGetBytesPerRow(pb);
    const auto* base = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(pb));
    // One pass: copy the rows and turn the picture upright (the container's preferred transform)
    orient_pixels(base, sw, sh, stride, orient_, f.get());
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return f;
  }

  // m_ held. Drops the frames farthest from t until the cache is within its size.
  void prune(double t) {
    while (cache_.size() > kMaxCache) {
      auto first = cache_.begin();
      auto last = std::prev(cache_.end());
      if (std::fabs(first->first / 1e6 - t) >= std::fabs(last->first / 1e6 - t)) cache_.erase(first);
      else cache_.erase(last);
    }
  }

  AVURLAsset* asset_;
  AVAssetTrack* track_;
  ClipInfo info_;
  Orientation orient_;
  std::thread thread_;
  mutable std::mutex m_;
  std::condition_variable cv_;
  bool stop_ = false, wake_ = false, jumped_ = false;
  double target_ = 0, velocity_ = 0;
  std::map<std::int64_t, FramePtr> cache_;
  std::string error_;
  // worker-only state (eof_forward_/empty_pause_ are also read under m_ by the worker itself)
  AVAssetReader* reader_ = nil;
  AVAssetReaderTrackOutput* output_ = nil;
  bool reverse_ = false, failed_ = false, eof_forward_ = false, empty_pause_ = false;
  double reader_last_ = 0, range_end_ = 0;
  int got_in_range_ = 0;
};

}  // namespace

bool video_decoding_available() { return true; }

std::unique_ptr<FrameSource> open_video_file(const std::string& path, std::string* error) {
  @autoreleasepool {
    NSString* p = [NSString stringWithUTF8String:path.c_str()];
    if (!p || ![[NSFileManager defaultManager] isReadableFileAtPath:p]) {
      if (error) *error = "cannot read the video file";
      return nullptr;
    }
    AVURLAsset* asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:p] options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    NSArray<AVAssetTrack*>* tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
    if (tracks.count == 0) {
      if (error) *error = "the file has no video track";
      return nullptr;
    }
    AVAssetTrack* tr = tracks[0];
    ClipInfo info;
    info.path = path;
    const double dur = CMTimeGetSeconds(asset.duration);
    info.duration = std::isfinite(dur) && dur > 0 ? dur : 0;
    info.fps = tr.nominalFrameRate > 0 ? tr.nominalFrameRate : 30.0;
    const CGSize sz = tr.naturalSize;
    info.width = static_cast<int>(std::lround(std::fabs(sz.width)));
    info.height = static_cast<int>(std::lround(std::fabs(sz.height)));
    // naturalSize and the decoded pictures are the stored ones: the track's preferred transform says how to turn them upright
    const CGAffineTransform pt = tr.preferredTransform;
    const Orientation orient = orientation_from_matrix(pt.a, pt.b, pt.c, pt.d);
    oriented_size(orient, info.width, info.height, &info.width, &info.height);
    if (info.width <= 0 || info.height <= 0 || info.duration <= 0) {
      if (error) *error = "the video file has no usable size or duration";
      return nullptr;
    }
    return std::make_unique<AppleVideoSource>(asset, tr, std::move(info), orient);
  }
}

namespace detail {

bool decode_image_platform(const std::string& path, Frame* out, std::string* error) {
  @autoreleasepool {
    NSString* p = [NSString stringWithUTF8String:path.c_str()];
    CGImageSourceRef src = p ? CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:p], nullptr) : nullptr;
    if (!src) {
      if (error) *error = "cannot open picture";
      return false;
    }
    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
    // EXIF/TIFF orientation: CreateImageAtIndex hands back the stored pixels
    int exif = 1;
    if (CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, nullptr)) {
      if (CFNumberRef n = static_cast<CFNumberRef>(CFDictionaryGetValue(props, kCGImagePropertyOrientation)))
        CFNumberGetValue(n, kCFNumberIntType, &exif);
      CFRelease(props);
    }
    CFRelease(src);
    if (!img) {
      if (error) *error = "cannot decode picture";
      return false;
    }
    const std::size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    bool ok = false;
    if (w > 0 && h > 0 && w <= 16384 && h <= 16384) {
      out->width = static_cast<int>(w);
      out->height = static_cast<int>(h);
      out->bgra.assign(w * h * 4, 0);
      CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      CGContextRef ctx = CGBitmapContextCreate(out->bgra.data(), w, h, 8, w * 4, cs,
                                               (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
      if (ctx) {
        CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), img);
        CGContextRelease(ctx);
        for (std::size_t i = 3; i < out->bgra.size(); i += 4) out->bgra[i] = 255;
        ok = true;
        const Orientation o = orientation_from_exif(exif);
        if (!o.identity()) {
          Frame upright;
          orient_pixels(out->bgra.data(), static_cast<int>(w), static_cast<int>(h), w * 4, o, &upright);
          out->width = upright.width;
          out->height = upright.height;
          out->bgra = std::move(upright.bgra);
        }
      }
      CGColorSpaceRelease(cs);
    }
    CGImageRelease(img);
    if (!ok && error) *error = "cannot decode picture";
    return ok;
  }
}

}  // namespace detail

namespace {

// Writes the test movie. With `quadrants`, every frame is the four-colour picture (red, green / blue, white) instead of
// grey 10 + 8*i, and the track carries `transform`.
bool write_movie(const std::string& path, int width, int height, int frames, double fps, bool quadrants,
                 CGAffineTransform transform, std::string* error) {
  @autoreleasepool {
    NSString* p = [NSString stringWithUTF8String:path.c_str()];
    NSURL* url = [NSURL fileURLWithPath:p];
    [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
    NSError* err = nil;
    AVFileType type = [p hasSuffix:@".mov"] ? AVFileTypeQuickTimeMovie : AVFileTypeMPEG4;
    AVAssetWriter* w = [[AVAssetWriter alloc] initWithURL:url fileType:type error:&err];
    if (!w) {
      if (error) *error = err ? [[err localizedDescription] UTF8String] : "no writer";
      return false;
    }
    NSDictionary* vs = @{AVVideoCodecKey : AVVideoCodecTypeH264, AVVideoWidthKey : @(width), AVVideoHeightKey : @(height)};
    AVAssetWriterInput* in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:vs];
    in.expectsMediaDataInRealTime = NO;
    in.transform = transform;
    // No source attributes, so no pixel buffer pool: each frame below is its own buffer. Taking them from the adaptor's
    // pool crashed now and then inside CVPixelBufferPoolCreatePixelBuffer (SIGTRAP or SIGSEGV), always while
    // VideoToolbox's conversion queue was busy allocating too.
    AVAssetWriterInputPixelBufferAdaptor* ad =
        [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:in
                                                                        sourcePixelBufferAttributes:nil];
    if (![w canAddInput:in]) {
      if (error) *error = "cannot add video input";
      return false;
    }
    [w addInput:in];
    if (![w startWriting]) {
      if (error) *error = w.error ? [[w.error localizedDescription] UTF8String] : "cannot start writing";
      return false;
    }
    [w startSessionAtSourceTime:kCMTimeZero];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (int i = 0; i < frames; ++i) {
      while (!in.readyForMoreMediaData) {
        if (std::chrono::steady_clock::now() > deadline || w.status == AVAssetWriterStatusFailed) {
          if (error) *error = "writer stalled";
          [w cancelWriting];
          return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      CVPixelBufferRef pb = nullptr;
      if (CVPixelBufferCreate(nullptr, width, height, kCVPixelFormatType_32BGRA, nullptr, &pb) != kCVReturnSuccess || !pb) {
        if (error) *error = "no pixel buffer";
        [w cancelWriting];
        return false;
      }
      CVPixelBufferLockBaseAddress(pb, 0);
      auto* base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddress(pb));
      const std::size_t stride = CVPixelBufferGetBytesPerRow(pb);
      const std::uint8_t g = static_cast<std::uint8_t>(std::min(255, 10 + 8 * i));
      for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
          std::uint8_t* d = base + y * stride + x * 4;
          if (quadrants) {
            const bool right = x >= width / 2, bottom = y >= height / 2;
            const std::uint8_t v = bottom && right ? 255 : 0;  // B, G, R
            d[0] = (bottom && !right) || v ? 255 : 0;
            d[1] = (!bottom && right) || v ? 255 : 0;
            d[2] = (!bottom && !right) || v ? 255 : 0;
          } else {
            d[0] = d[1] = d[2] = g;
          }
          d[3] = 255;
        }
      CVPixelBufferUnlockBaseAddress(pb, 0);
      const bool ok = [ad appendPixelBuffer:pb withPresentationTime:CMTimeMakeWithSeconds(i / fps, 600)];
      CVPixelBufferRelease(pb);
      if (!ok) {
        if (error) *error = w.error ? [[w.error localizedDescription] UTF8String] : "append failed";
        [w cancelWriting];
        return false;
      }
    }
    [in markAsFinished];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [w finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(sem); }];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) != 0 ||
        w.status != AVAssetWriterStatusCompleted) {
      if (error) *error = w.error ? [[w.error localizedDescription] UTF8String] : "finish failed";
      return false;
    }
    return true;
  }
}

}  // namespace

bool write_test_video(const std::string& path, int width, int height, int frames, double fps, std::string* error) {
  return write_movie(path, width, height, frames, fps, false, CGAffineTransformIdentity, error);
}

bool write_test_video_oriented(const std::string& path, int width, int height, int frames, double fps, int clockwise_degrees,
                               bool mirror, std::string* error) {
  const Orientation o = make_orientation(clockwise_degrees, mirror);
  // translation keeps the transformed picture in the positive quadrant, like the movies cameras write
  const double tx = (o.a < 0 ? width : 0) + (o.c < 0 ? height : 0), ty = (o.b < 0 ? width : 0) + (o.d < 0 ? height : 0);
  return write_movie(path, width, height, frames, fps, true, CGAffineTransformMake(o.a, o.b, o.c, o.d, tx, ty), error);
}

bool write_test_still_oriented(const std::string& path, int exif_tag, std::string* error) {
  @autoreleasepool {
    // stored quadrants: top left red, top right blue, bottom left green, bottom right white (flat blocks survive JPEG)
    const int w = 64, h = 32;
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4, 255);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) {
        std::uint8_t* d = &px[(static_cast<std::size_t>(y) * w + x) * 4];
        const bool right = x >= w / 2, bottom = y >= h / 2;
        d[0] = (right && !bottom) || (right && bottom) ? 255 : 0;       // B
        d[1] = (!right && bottom) || (right && bottom) ? 255 : 0;       // G
        d[2] = (!right && !bottom) || (right && bottom) ? 255 : 0;      // R
      }
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                             (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
    CGColorSpaceRelease(cs);
    if (!ctx) {
      if (error) *error = "no bitmap context";
      return false;
    }
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.jpeg"), 1, nullptr);
    bool ok = false;
    if (img && dst) {
      NSDictionary* opts = @{(id)kCGImagePropertyOrientation : @(exif_tag), (id)kCGImageDestinationLossyCompressionQuality : @(0.95)};
      CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)opts);
      ok = CGImageDestinationFinalize(dst);
    }
    if (dst) CFRelease(dst);
    if (img) CGImageRelease(img);
    if (!ok && error) *error = "cannot write the JPEG";
    return ok;
  }
}

}  // namespace deckhand::video
#endif