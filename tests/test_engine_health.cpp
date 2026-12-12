// Output health (soak instrumentation): the callback monitor driven with synthetic times (steady, jittery, skewed and
// burst-shaped device timelines must count nothing; a slow callback counts as late, a missed device buffer as one xrun),
// the minute log line, and the real engine on miniaudio's null device with callbacks made slow on purpose.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <thread>

#include "check.hpp"
#include "deckhand/audio/callback_monitor.hpp"
#include "deckhand/audio/engine.hpp"

using namespace deckhand;

namespace {

constexpr std::uint32_t kSr = 48000, kFrames = 256;
constexpr double kPeriodNs = 1e9 * kFrames / kSr;  // 5.33 ms

// A device that asks for `dev_frames` per buffer, cut into callbacks of kFrames (miniaudio's fixed-size callback):
// each device buffer's callbacks run back to back at the buffer's start. `skew` stretches the device clock against the
// system clock (1e-4 = 100 ppm), `jitter_ns` delays each buffer's wake-up by up to that much.
struct Sim {
  CallbackMonitor m;
  std::uint64_t clock = 0;   // frames rendered
  double device_t = 1e9;     // ns: start of the next device buffer on the device timeline
  std::uint32_t dev_frames = kFrames;
  double skew = 0, jitter_ns = 0;
  std::mt19937 rng{7};
  // One device buffer; `busy_ns` per callback; `extra_ns` delays this buffer's wake-up (a stalled thread).
  void buffer(double busy_ns = 1e6, double extra_ns = 0) {
    std::uniform_real_distribution<double> j(0, jitter_ns);
    double t = device_t + (jitter_ns > 0 ? j(rng) : 0) + extra_ns;
    for (std::uint32_t done = 0; done < dev_frames; done += kFrames) {
      m.on_callback(static_cast<std::int64_t>(t), static_cast<std::int64_t>(t + busy_ns), kFrames, kSr, clock);
      clock += kFrames;
      t += busy_ns;
    }
    device_t += 1e9 * dev_frames / kSr * (1 + skew);
  }
};

void test_steady() {
  Sim s;
  s.m.restart(kFrames);
  for (int i = 0; i < 20000; ++i) s.buffer(1e6);
  CHECK(s.m.callbacks() == 20000 && s.m.xruns() == 0 && s.m.late_callbacks() == 0);
  CHECK(s.m.max_ns() == 1000000 && s.m.mean_ns() == 1000000);
  CHECK(std::llabs(static_cast<long long>(s.m.period_ns()) - static_cast<long long>(kPeriodNs)) <= 1);
  CHECK(s.m.frames() == kFrames && s.m.sample_rate() == kSr);
  CHECK(std::fabs(static_cast<double>(s.m.busy_total_ns()) - 20000 * 1e6) < 1);
  std::printf("steady: 20000 callbacks, nothing counted\n");
}

void test_jitter_and_skew() {
  for (const double skew : {2e-4, -2e-4}) {  // a device clock 200 ppm slow or fast: 2.6 s of drift over the run
    Sim s;
    s.m.restart(kFrames);
    s.skew = skew;
    s.jitter_ns = 1.5e6;  // wake-ups up to 1.5 ms late
    for (int i = 0; i < 200000; ++i) s.buffer(5e5);  // ~18 minutes of audio
    CHECK(s.m.xruns() == 0 && s.m.late_callbacks() == 0);
  }
  std::printf("jitter and clock skew: no xruns\n");
}

void test_slow_callback() {
  Sim s;
  s.m.restart(kFrames);
  for (int i = 0; i < 1000; ++i) s.buffer();
  // One callback takes 12 ms of its 5.3: late. The device played silence for the buffer it was meant to fill, its
  // timeline moved on by about two buffers, so the next callback starts that much later: one xrun.
  s.buffer(12e6);
  CHECK(s.m.late_callbacks() == 1 && s.m.max_ns() == 12000000);
  s.device_t += 2 * kPeriodNs;
  for (int i = 0; i < 1000; ++i) s.buffer();
  CHECK(s.m.xruns() == 1);  // counted once, then measured from the new timeline
  // A thread that wakes up 2 ms late but still finishes in time, with the device timeline unchanged: nothing counted.
  s.buffer(1e6, 2e6);
  for (int i = 0; i < 100; ++i) s.buffer();
  CHECK(s.m.xruns() == 1 && s.m.late_callbacks() == 1);
  // Three separate dropouts: three xruns.
  for (int k = 0; k < 3; ++k) {
    s.device_t += kPeriodNs;
    for (int i = 0; i < 50; ++i) s.buffer();
  }
  CHECK(s.m.xruns() == 4);
  std::printf("slow callback: 1 late, xruns 1 then 4 after three more missed buffers\n");
}

void test_split_device_buffer() {
  // The device works in 1024-frame buffers; miniaudio calls back four times per buffer. In time: nothing counted.
  Sim s;
  s.dev_frames = 1024;
  s.jitter_ns = 1e6;
  s.m.restart(1024);
  for (int i = 0; i < 5000; ++i) s.buffer(4e5);
  CHECK(s.m.xruns() == 0 && s.m.late_callbacks() == 0);
  s.device_t += 1e9 * 1024 / kSr;  // one device buffer missed
  for (int i = 0; i < 100; ++i) s.buffer(4e5);
  CHECK(s.m.xruns() == 1);
  // Same shape without telling the monitor the device buffer: the in-time bursts would read as dropouts.
  Sim u;
  u.dev_frames = 1024;
  u.m.restart(0);
  for (int i = 0; i < 100; ++i) u.buffer(4e5);
  CHECK(u.m.xruns() > 0);
  std::printf("device buffer of four callbacks: in time 0 xruns, one missed buffer 1\n");
}

void test_restart() {
  Sim s;
  s.m.restart(kFrames);
  for (int i = 0; i < 1000; ++i) s.buffer();
  s.device_t += 3 * kPeriodNs;
  for (int i = 0; i < 10; ++i) s.buffer();
  CHECK(s.m.xruns() == 1);
  // The device is reopened: a new timeline (the gap between the two is no dropout), counters carry on, and the first
  // callbacks of the new stream are allowed to settle.
  s.m.restart(kFrames);
  s.device_t += 5e9;
  s.buffer();
  s.device_t += 2 * kPeriodNs;  // a hiccup while the device starts
  for (int i = 0; i < CallbackMonitor::kWarmup - 2; ++i) s.buffer();
  CHECK(s.m.xruns() == 1);
  for (int i = 0; i < 100; ++i) s.buffer();
  s.device_t += 2 * kPeriodNs;  // after the warm-up it counts again
  for (int i = 0; i < 10; ++i) s.buffer();
  CHECK(s.m.xruns() == 2);
  // a device without a clock (the null device): jumps are not dropouts, slow callbacks are still late
  s.m.restart(kFrames, false);
  for (int i = 0; i < 100; ++i) s.buffer();
  s.buffer(12e6);
  s.device_t += 3 * kPeriodNs;
  for (int i = 0; i < 10; ++i) s.buffer();
  CHECK(s.m.xruns() == 2 && s.m.late_callbacks() == 1);
  // nonsense input is ignored
  s.m.on_callback(0, 10, 0, kSr, 0);
  s.m.on_callback(0, 10, kFrames, 0, 0);
  CHECK(s.m.xruns() == 2);
  std::printf("restart: counters carry on, the new timeline settles first\n");
}

void test_log_line() {
  EngineHealth prev, now;
  prev.callbacks = 1000;
  prev.callback_busy_s = 0.5;
  prev.xruns = 1;
  now = prev;
  now.callbacks = 11000;
  now.callback_busy_s = 0.5 + 10000 * 400e-6;  // 400 us per callback over the minute
  now.xruns = 3;
  now.late_callbacks = 2;
  now.callback_max_us = 6100;
  now.period_us = 5333.3;
  now.sample_rate = 48000;
  now.buffer_frames = 256;
  now.rss_bytes = 100ull << 20;
  now.uptime_s = 120;
  const std::string line = health_log_line(now, prev);
  std::printf("%s\n", line.c_str());
  CHECK(line.find("xruns 3 (+2)") != std::string::npos);
  CHECK(line.find("late callbacks 2 (+2)") != std::string::npos);
  CHECK(line.find("callback mean 400 us") != std::string::npos);
  CHECK(line.find("max 6100 us") != std::string::npos);
  CHECK(line.find("256 frames at 48000 Hz") != std::string::npos);
  CHECK(line.find("rss 100.0 MB") != std::string::npos && line.find("uptime 120 s") != std::string::npos);
  CHECK(process_rss_bytes() > (1u << 20));  // this process holds at least a megabyte
}

bool wait_for(auto pred, double seconds) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return pred();
}

void test_engine_null_device() {
  Engine e;
  {  // offline rendering is not measured
    e.configure_offline(kSr, 2);
    float buf[kFrames * 2];
    for (int i = 0; i < 10; ++i) e.render(buf, kFrames);
    const EngineHealth h = e.health();
    CHECK(h.callbacks == 0 && h.xruns == 0 && h.late_callbacks == 0 && h.buffer_frames == 0);
    CHECK(h.uptime_s >= 0 && h.rss_bytes > 0);
  }
  OutputConfig oc;
  oc.null_backend = true;
  oc.period_frames = kFrames;
  std::string error;
  CHECK(e.start(oc, error));
  CHECK(wait_for([&] { return e.health().callbacks >= 50; }, 10));
  EngineHealth h = e.health();
  std::printf("null device: %llu callbacks, %u frames at %u Hz, period %.0f us, mean %.1f us, max %.1f us, xruns %llu, late %llu\n",
              static_cast<unsigned long long>(h.callbacks), h.buffer_frames, h.sample_rate, h.period_us, h.callback_mean_us,
              h.callback_max_us, static_cast<unsigned long long>(h.xruns), static_cast<unsigned long long>(h.late_callbacks));
  CHECK(h.sample_rate > 0 && h.buffer_frames > 0);
  CHECK(std::fabs(h.period_us - 1e6 * h.buffer_frames / h.sample_rate) < 1);
  CHECK(h.callback_max_us > 0 && h.callback_max_us >= h.callback_mean_us && h.callback_busy_s > 0);
  const std::uint64_t late0 = h.late_callbacks, calls0 = h.callbacks;

  CHECK(h.xruns == 0);  // the null device wakes on a 10 ms sleep: no timeline to infer dropouts from
  // Every 10th callback now spins for three periods: each of those is late.
  const auto stall_us = static_cast<std::uint32_t>(3 * h.period_us);
  e.test_slow_callbacks(stall_us, 10);
  CHECK(wait_for([&] { return e.health().late_callbacks >= late0 + 3; }, 10));
  e.test_slow_callbacks(0, 0);
  h = e.health();
  std::printf("slow callbacks: late %llu, xruns %llu, max %.0f us (stall %u us)\n", static_cast<unsigned long long>(h.late_callbacks),
              static_cast<unsigned long long>(h.xruns), h.callback_max_us, stall_us);
  CHECK(h.callback_max_us >= stall_us && h.callbacks > calls0);
  CHECK(h.xruns == 0);
  e.stop();
  // Counters survive the device closing. The device ran on between the reading above and stop(), so a few more callbacks
  // may have been counted, some of them late on a busy machine; once stopped, nothing moves.
  const EngineHealth after = e.health();
  std::printf("after stop: callbacks %llu (was %llu), late %llu (was %llu), xruns %llu\n",
              static_cast<unsigned long long>(after.callbacks), static_cast<unsigned long long>(h.callbacks),
              static_cast<unsigned long long>(after.late_callbacks), static_cast<unsigned long long>(h.late_callbacks),
              static_cast<unsigned long long>(after.xruns));
  CHECK(after.callbacks >= h.callbacks && after.late_callbacks >= h.late_callbacks);
  CHECK(after.late_callbacks - h.late_callbacks <= after.callbacks - h.callbacks);
  CHECK(after.xruns == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  const EngineHealth later = e.health();
  CHECK(later.callbacks == after.callbacks && later.late_callbacks == after.late_callbacks);
}

}  // namespace

int main() {
  test_steady();
  test_jitter_and_skew();
  test_slow_callback();
  test_split_device_buffer();
  test_restart();
  test_log_line();
  test_engine_null_device();
  std::printf("engine health ok\n");
  return 0;
}
