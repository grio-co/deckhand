#pragma once
// Shared decoder thread and frame cache for the platform decoders that are not AVAssetReader (FFmpeg on Linux, Media
// Foundation on Windows). Same contract as the macOS decoder: frame_at never blocks, decoding runs on one own thread, a
// small cache keeps the frames around the wanted time, reverse play re-decodes from a key frame into the cache.
//
// Backend requirements (all called only from the worker thread, which is also the thread that constructs nothing):
//   bool seek(double t, std::string* err);        // position so that next() yields frames from a key frame at or before t
//   int  next(FramePtr* out, std::string* err);   // 1 = a frame (time set), 0 = end of stream, -1 = error
// The backend object is created and opened by the caller (open errors are reported there) and is destroyed on the worker
// thread when the source ends, so a backend may keep thread-affine state (COM, Media Foundation) as long as it only
// initialises that state lazily inside seek()/next() and cleans up in its destructor.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "deckhand/video/source.hpp"

namespace deckhand::video::detail {

template <class Backend>
class ThreadedVideoSource final : public FrameSource {
 public:
  ThreadedVideoSource(std::unique_ptr<Backend> backend, ClipInfo info) : backend_(std::move(backend)), info_(std::move(info)) {
    thread_ = std::thread([this] { worker(); });
  }
  ~ThreadedVideoSource() override {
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
    if (cache_.empty()) return nullptr;
    auto it = cache_.upper_bound(to_us(t));  // best frame at or before t; the earliest one when t precedes the cache
    if (it != cache_.begin()) --it;
    if (std::fabs(t - it->second->time) > 1.5) return nullptr;
    return it->second;
  }

  std::string error() const override {
    std::lock_guard<std::mutex> lk(m_);
    return error_;
  }

 private:
  static constexpr std::size_t kMaxCache = 16;
  static constexpr double kLook = 0.25;  // seconds decoded ahead of the play direction

  static std::int64_t to_us(double s) { return static_cast<std::int64_t>(std::llround(s * 1e6)); }
  double frame_dur() const { return 1.0 / std::max(1.0, info_.fps); }

  void worker() {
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
      decode_step(t, vel, jumped);
    }
    backend_.reset();  // on this thread
  }

  // m_ held.
  bool needs_more(double t, double vel) const {
    if (cache_.empty()) return true;
    auto it = cache_.upper_bound(to_us(t));
    if (it != cache_.begin()) {
      const double at = std::prev(it)->first / 1e6;
      if (t - at > 2.5 * frame_dur() + 0.02) return true;  // nothing close enough: a seek
    } else if (cache_.begin()->first / 1e6 > t + 0.05 && t > 0.05) {
      return true;
    }
    if (vel < 0) {
      const double lowest = cache_.begin()->first / 1e6;
      return lowest > std::max(0.0, t - kLook) + 1e-3 && lowest > 0.0;
    }
    if (eof_forward_ || vel == 0) return false;
    return cache_.rbegin()->first / 1e6 < t + kLook;
  }

  bool positioned_for(double t, bool reverse) const {
    if (!positioned_ || reverse_ != reverse || reverse) return false;
    return reader_last_ >= t - 0.5 && reader_last_ <= t + kLook + 1.0;
  }

  void fail(const std::string& msg) {
    std::lock_guard<std::mutex> lk(m_);
    error_ = msg.empty() ? std::string("cannot read the video") : msg;
    failed_ = true;
    positioned_ = false;
  }

  void decode_step(double t, double vel, bool jumped) {
    const bool reverse = vel < 0;
    std::string err;
    if (jumped || !positioned_for(t, reverse)) {
      const double fd = frame_dur();
      start_ = reverse ? std::max(0.0, t - kLook - 0.05) : std::max(0.0, t - 2.0 * fd - 0.02);
      range_end_ = reverse ? t + 2.0 * fd : 1e18;
      if (!backend_->seek(start_, &err)) return fail(err);
      positioned_ = true;
      reverse_ = reverse;
      reader_last_ = start_;
      got_in_range_ = 0;
      eof_forward_ = false;
    }
    int kept = 0;
    for (int guard = 0; guard < 160 && kept < 6; ++guard) {
      {
        std::lock_guard<std::mutex> lk(m_);
        if (stop_ || jumped_) {
          // A new request arrived: go and serve it (keep what is decoded so far).
          return;
        }
      }
      FramePtr f;
      const int r = backend_->next(&f, &err);
      if (r < 0) return fail(err);
      if (r == 0) {
        std::lock_guard<std::mutex> lk(m_);
        if (!reverse && (info_.duration <= 0 || range_end_ > 1e17)) eof_forward_ = true;
        empty_pause_ = got_in_range_ == 0;
        positioned_ = false;
        return;
      }
      if (!f) continue;
      if (f->time < start_ - 0.5 * frame_dur()) continue;  // the lead-in from the key frame
      if (reverse && f->time > range_end_) {
        positioned_ = false;
        return;
      }
      reader_last_ = f->time;
      ++got_in_range_;
      ++kept;
      std::lock_guard<std::mutex> lk(m_);
      empty_pause_ = false;
      cache_[to_us(f->time)] = std::move(f);
      prune(t);
    }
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

  std::unique_ptr<Backend> backend_;
  ClipInfo info_;
  std::thread thread_;
  mutable std::mutex m_;
  std::condition_variable cv_;
  bool stop_ = false, wake_ = false, jumped_ = false;
  double target_ = 0, velocity_ = 0;
  std::map<std::int64_t, FramePtr> cache_;
  std::string error_;
  // worker-only
  bool positioned_ = false, reverse_ = false, failed_ = false, eof_forward_ = false, empty_pause_ = false;
  double reader_last_ = 0, range_end_ = 1e18, start_ = 0;
  int got_in_range_ = 0;
};

}  // namespace deckhand::video::detail
