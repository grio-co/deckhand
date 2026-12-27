// EngineHealth helpers that are not real-time: the process's resident memory (kept out of engine.cpp so that no
// system header with macros, windows.h, reaches the engine) and the summary line the engine process logs.
#include <cstdint>
#include <cstdio>
#include <string>

#include "deckhand/audio/engine.hpp"

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace deckhand {

std::uint64_t process_rss_bytes() {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info;
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0;
  return info.resident_size;
#elif defined(_WIN32)
  PROCESS_MEMORY_COUNTERS pmc;
  if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return 0;  // kernel32: no psapi.lib needed
  return pmc.WorkingSetSize;
#else
  std::FILE* f = std::fopen("/proc/self/statm", "r");
  if (!f) return 0;
  long pages = 0, res = 0;
  const int n = std::fscanf(f, "%ld %ld", &pages, &res);
  std::fclose(f);
  const long page = sysconf(_SC_PAGESIZE);
  return n == 2 && res > 0 && page > 0 ? static_cast<std::uint64_t>(res) * static_cast<std::uint64_t>(page) : 0;
#endif
}

std::string health_log_line(const EngineHealth& now, const EngineHealth& prev) {
  const std::uint64_t calls = now.callbacks >= prev.callbacks ? now.callbacks - prev.callbacks : now.callbacks;
  const double busy = now.callback_busy_s >= prev.callback_busy_s ? now.callback_busy_s - prev.callback_busy_s : now.callback_busy_s;
  const double mean_us = calls ? busy * 1e6 / static_cast<double>(calls) : 0;
  const auto delta = [](std::uint64_t a, std::uint64_t b) { return a >= b ? a - b : a; };
  char buf[400];
  std::snprintf(buf, sizeof buf,
                "engine health: xruns %llu (+%llu), late callbacks %llu (+%llu), callback mean %.0f us (since last line), "
                "max %.0f us, period %.0f us (%u frames at %u Hz), %llu callbacks, rss %.1f MB, uptime %.0f s",
                static_cast<unsigned long long>(now.xruns), static_cast<unsigned long long>(delta(now.xruns, prev.xruns)),
                static_cast<unsigned long long>(now.late_callbacks),
                static_cast<unsigned long long>(delta(now.late_callbacks, prev.late_callbacks)), mean_us, now.callback_max_us,
                now.period_us, now.buffer_frames, now.sample_rate, static_cast<unsigned long long>(now.callbacks),
                static_cast<double>(now.rss_bytes) / (1024.0 * 1024.0), now.uptime_s);
  return buf;
}

}  // namespace deckhand
