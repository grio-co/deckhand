// Keeps the computer and its screen from idle-sleeping while a deck plays: a set with nobody at the keyboard must not
// stop because of the power settings. macOS and Windows; elsewhere it does nothing (supported() is false). iOS is the
// shell's job (the app's idle timer).
#pragma once

#include <cstdint>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace deckhand::power {

class SleepGuard {
 public:
  SleepGuard() = default;
  ~SleepGuard() { set(false); }
  SleepGuard(const SleepGuard&) = delete;
  SleepGuard& operator=(const SleepGuard&) = delete;

  // Cheap to call every tick: the system is only asked when the answer changes. Call from one thread.
  void set(bool keep_awake);
  bool held() const { return held_; }
  static bool supported();

 private:
  bool held_ = false;
#if defined(__APPLE__) && TARGET_OS_OSX
  std::uint32_t token_ = 0;  // the power assertion
#endif
};

}  // namespace deckhand::power
