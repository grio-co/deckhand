#include "deckhand/power/sleep_guard.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#define DH_SLEEP_MAC 1
#include <IOKit/pwr_mgt/IOPMLib.h>
#endif
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace deckhand::power {

bool SleepGuard::supported() {
#if defined(DH_SLEEP_MAC) || defined(_WIN32)
  return true;
#else
  return false;
#endif
}

void SleepGuard::set(bool keep_awake) {
  if (keep_awake == held_) return;
#if defined(DH_SLEEP_MAC)
  if (keep_awake) {
    IOPMAssertionID id = 0;
    if (IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep, kIOPMAssertionLevelOn,
                                    CFSTR("DeckHand is playing"), &id) != kIOReturnSuccess)
      return;
    token_ = id;
  } else {
    IOPMAssertionRelease(token_);
    token_ = 0;
  }
  held_ = keep_awake;
#elif defined(_WIN32)
  const EXECUTION_STATE state =
      keep_awake ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED : ES_CONTINUOUS;
  if (SetThreadExecutionState(state) != 0) held_ = keep_awake;
#endif
}

}  // namespace deckhand::power
