// EXPERIMENTAL: notes the operating system version and the controllers and audio outputs seen with it, so that a driver
// lost in a system update can be pointed out. Off unless the file <data>/experimental-device-watch exists.
#pragma once

#include <string>
#include <vector>

namespace deckhand::diagnostics {

struct Snapshot {
  std::string os;
  std::vector<std::string> controllers, outputs;
};

bool device_watch_enabled(const std::string& data_dir);
// Records what is present now in <data>/devices-seen.txt. While the system version stays the same the record grows. When
// it has changed, returns the devices seen before that are not present now and starts a new record, so each is named once.
std::vector<std::string> observe_devices(const std::string& data_dir, const Snapshot& now);

}  // namespace deckhand::diagnostics
