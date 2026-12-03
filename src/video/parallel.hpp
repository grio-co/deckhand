#pragma once
// A tiny persistent worker pool for the compositor's row loops. One job at a time (callers are serialised), the calling
// thread works too, no allocation per job. Workers are detached and the pool is never destroyed, so process exit does not
// wait on it. DECKHAND_VIDEO_THREADS (0..16) overrides the worker count (0 = everything on the calling thread).
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace deckhand::video::detail {

class RowPool {
 public:
  using Fn = void (*)(void* ctx, int begin, int end);

  static RowPool& instance() {
    static RowPool* p = new RowPool();  // intentionally leaked
    return *p;
  }

  int threads() const { return workers_ + 1; }

  // Runs fn(ctx, b, e) over [0, n) in chunks of `chunk` rows. Returns when all rows are done.
  void run(int n, int chunk, Fn fn, void* ctx) {
    if (n <= 0) return;
    chunk = std::max(1, chunk);
    if (workers_ == 0 || n <= chunk) {
      fn(ctx, 0, n);
      return;
    }
    std::lock_guard<std::mutex> job(job_m_);
    {
      std::lock_guard<std::mutex> lk(m_);
      fn_ = fn;
      ctx_ = ctx;
      n_ = n;
      chunk_ = chunk;
      next_.store(0, std::memory_order_relaxed);
      open_ = true;
      ++gen_;
    }
    cv_.notify_all();
    work(fn, ctx, n, chunk);
    std::unique_lock<std::mutex> lk(m_);
    open_ = false;  // a worker that wakes up late must not start on this job
    done_cv_.wait(lk, [&] { return busy_ == 0; });
  }

 private:
  RowPool() {
    unsigned hw = std::thread::hardware_concurrency();
    int w = static_cast<int>(std::min(hw == 0 ? 1u : hw, 8u)) - 1;
    if (const char* e = std::getenv("DECKHAND_VIDEO_THREADS")) w = std::clamp(std::atoi(e), 0, 16);
    workers_ = std::max(0, w);
    for (int i = 0; i < workers_; ++i) {
      try {
        std::thread([this] { loop(); }).detach();
      } catch (...) {
        workers_ = i;  // could not start more: carry on with what we have
        break;
      }
    }
  }

  void work(Fn fn, void* ctx, int n, int chunk) {
    for (;;) {
      const int b = next_.fetch_add(chunk, std::memory_order_relaxed);
      if (b >= n) break;
      fn(ctx, b, std::min(n, b + chunk));
    }
  }

  void loop() {
    std::uint64_t seen = 0;
    for (;;) {
      Fn fn;
      void* ctx;
      int n, chunk;
      {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return gen_ != seen; });
        seen = gen_;
        if (!open_) continue;
        fn = fn_;
        ctx = ctx_;
        n = n_;
        chunk = chunk_;
        ++busy_;
      }
      work(fn, ctx, n, chunk);
      {
        std::lock_guard<std::mutex> lk(m_);
        if (--busy_ == 0) done_cv_.notify_all();
      }
    }
  }

  int workers_ = 0;
  std::mutex job_m_, m_;
  std::condition_variable cv_, done_cv_;
  std::uint64_t gen_ = 0;
  Fn fn_ = nullptr;
  void* ctx_ = nullptr;
  int n_ = 0, chunk_ = 1, busy_ = 0;
  bool open_ = false;
  std::atomic<int> next_{0};
};

}  // namespace deckhand::video::detail
