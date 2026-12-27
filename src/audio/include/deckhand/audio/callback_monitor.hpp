#pragma once
// Output health of the audio device callback, for soak tests ("no dropouts, xruns logged, memory flat").
//
// The device callback reports each call (start and end time, frames, rate, engine clock before the call). Everything
// it touches is plain audio-thread state plus relaxed atomics: no locks, no allocation, no I/O, no logging. Any thread
// may read the published numbers at any time.
//
// What is measured:
//  * duration of every callback; its maximum, a recent mean (exponential, about 256 callbacks) and the running sum.
//  * late callbacks: a callback that took longer than its own period (frames / rate), the time it had.
//  * xruns: miniaudio has no under/overrun notification (its notifications are started / stopped / rerouted /
//    interruption), so a dropout is inferred from the timeline. Each callback's start time minus the audio it has
//    produced so far ("lag") stays within one device buffer of its lowest value while the device is fed in time. When
//    the device had to play a buffer that was not ready (a late callback, a stalled thread), its timeline moves on
//    without us and the lag jumps by about a buffer: one xrun is counted and the baseline moves to the new lag. The
//    baseline follows the lowest lag and drifts slowly upward to absorb the difference between the device clock and
//    the system clock.
// Pure logic with injected times: tests drive it without a device.
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace deckhand {

class CallbackMonitor {
 public:
  // Non-real-time, before the device (re)starts: the next callback starts a new timeline (counters carry on).
  // `device_period_frames` is the buffer the device itself asks for (miniaudio may cut it into several callbacks of
  // the configured period, or join several into one); 0 = same as the callback. `timeline` false: the device has no
  // real clock to fall behind (miniaudio's null device wakes up on a 10 ms sleep), so no xruns are inferred; durations
  // and late callbacks are still measured.
  void restart(std::uint32_t device_period_frames, bool timeline = true) {
    device_frames_.store(device_period_frames, std::memory_order_relaxed);
    timeline_.store(timeline, std::memory_order_relaxed);
    restart_.store(true, std::memory_order_release);
  }

  // Audio thread, once per callback. Times in nanoseconds of one monotonic clock; `clock_before` = frames rendered
  // before this callback.
  void on_callback(std::int64_t start_ns, std::int64_t end_ns, std::uint32_t frames, std::uint32_t sample_rate,
                   std::uint64_t clock_before) {
    if (frames == 0 || sample_rate == 0) return;
    const std::int64_t busy = std::max<std::int64_t>(0, end_ns - start_ns);
    const double period_s = static_cast<double>(frames) / sample_rate;
    const std::uint64_t period_ns = static_cast<std::uint64_t>(period_s * 1e9);
    const std::uint64_t ubusy = static_cast<std::uint64_t>(busy);

    callbacks_.store(callbacks_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    busy_total_ns_.store(busy_total_ns_.load(std::memory_order_relaxed) + ubusy, std::memory_order_relaxed);
    if (ubusy > max_ns_.load(std::memory_order_relaxed)) max_ns_.store(ubusy, std::memory_order_relaxed);
    mean_ = mean_init_ ? mean_ + (static_cast<double>(busy) - mean_) * (1.0 / 256) : static_cast<double>(busy);
    mean_init_ = true;
    mean_ns_.store(static_cast<std::uint64_t>(mean_), std::memory_order_relaxed);
    period_ns_.store(period_ns, std::memory_order_relaxed);
    frames_.store(frames, std::memory_order_relaxed);
    rate_.store(sample_rate, std::memory_order_relaxed);
    if (ubusy > period_ns) late_.store(late_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);

    // ---- timeline
    const double lag = static_cast<double>(start_ns) * 1e-9 - static_cast<double>(clock_before) / sample_rate;
    if (restart_.exchange(false, std::memory_order_acq_rel) || !base_init_) {
      base_ = lag;
      base_init_ = true;
      warmup_ = kWarmup;
      return;
    }
    const std::uint32_t dev = device_frames_.load(std::memory_order_relaxed);
    const double dev_s = std::max(period_s, static_cast<double>(dev) / sample_rate);
    // In time, the lag stays within (device buffer - callback period) of the baseline; a missed device buffer adds a
    // whole buffer more. Half a buffer of margin sits between the two.
    const double limit = (dev_s - period_s) + 0.5 * dev_s;
    if (lag < base_) {
      base_ = lag;  // an early callback is the best look at the true timeline
    } else if (lag - base_ > limit) {
      if (warmup_ == 0 && timeline_.load(std::memory_order_relaxed)) xruns_.store(xruns_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
      base_ = lag;  // the device timeline moved on: measure from here
    } else {
      base_ += (lag - base_) * 0.002;  // slow leak absorbs clock skew
    }
    if (warmup_ > 0) --warmup_;
  }

  // Any thread.
  std::uint64_t callbacks() const { return callbacks_.load(std::memory_order_relaxed); }
  std::uint64_t xruns() const { return xruns_.load(std::memory_order_relaxed); }
  std::uint64_t late_callbacks() const { return late_.load(std::memory_order_relaxed); }
  std::uint64_t max_ns() const { return max_ns_.load(std::memory_order_relaxed); }
  std::uint64_t mean_ns() const { return mean_ns_.load(std::memory_order_relaxed); }
  std::uint64_t busy_total_ns() const { return busy_total_ns_.load(std::memory_order_relaxed); }
  std::uint64_t period_ns() const { return period_ns_.load(std::memory_order_relaxed); }
  std::uint32_t frames() const { return frames_.load(std::memory_order_relaxed); }
  std::uint32_t sample_rate() const { return rate_.load(std::memory_order_relaxed); }

  static constexpr int kWarmup = 32;  // callbacks after a (re)start whose jumps are not counted (devices settle)

 private:
  // audio thread only
  double base_ = 0, mean_ = 0;
  bool base_init_ = false, mean_init_ = false;
  int warmup_ = kWarmup;
  // published (one writer: the audio thread; the restart flag is set by the controlling thread)
  std::atomic<bool> restart_{false}, timeline_{true};
  std::atomic<std::uint32_t> device_frames_{0}, frames_{0}, rate_{0};
  std::atomic<std::uint64_t> callbacks_{0}, xruns_{0}, late_{0}, max_ns_{0}, mean_ns_{0}, busy_total_ns_{0}, period_ns_{0};
};

}  // namespace deckhand
