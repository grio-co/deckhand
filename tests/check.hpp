#pragma once
// Test assertion that stays active in release builds.
#include <cmath>
#include <cstdio>
#include <cstdlib>
// Sets an environment variable for the rest of the process (portable). Tests that scan for plug-ins call
// dh_test_no_machine_plugins() first so they never load the plug-ins installed on the machine running them.
inline void dh_test_setenv(const char* k, const char* v) {
#if defined(_WIN32)
  _putenv_s(k, v);
#else
  setenv(k, v, 1);
#endif
}
inline void dh_test_no_machine_plugins() { dh_test_setenv("DECKHAND_VST3_NO_STANDARD", "1"); }
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
      std::exit(1);                                                              \
    }                                                                            \
  } while (0)
