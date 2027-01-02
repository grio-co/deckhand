// The sleep guard holds only while asked, and asking twice is harmless.
#include <cstdio>

#include "check.hpp"
#include "deckhand/power/sleep_guard.hpp"

int main() {
  using deckhand::power::SleepGuard;
  SleepGuard g;
  CHECK(!g.held());
  g.set(false);
  CHECK(!g.held());
  g.set(true);
  g.set(true);
  CHECK(g.held() == SleepGuard::supported());
  g.set(false);
  CHECK(!g.held());
  std::puts("test_sleep_guard: ok");
  return 0;
}
