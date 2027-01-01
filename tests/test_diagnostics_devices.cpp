// Devices lost across a system update are named once; unplugging without an update says nothing.
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "../src/app/diagnostics_devices.hpp"
#include "check.hpp"

int main() {
  namespace dg = deckhand::diagnostics;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "deckhand_test_diagnostics_devices";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  const std::string data = dir.string();

  CHECK(!dg::device_watch_enabled(data));
  CHECK(dg::observe_devices(data, {"OS 1", {"FLX4"}, {"Speakers"}}).empty());  // first record
  CHECK(dg::observe_devices(data, {"OS 1", {}, {"Speakers"}}).empty());        // unplugged, same system
  const std::vector<std::string> gone = dg::observe_devices(data, {"OS 2", {}, {"Speakers"}});
  CHECK(gone == std::vector<std::string>{"FLX4"});
  CHECK(dg::observe_devices(data, {"OS 2", {}, {"Speakers"}}).empty());  // said once

  std::filesystem::remove_all(dir, ec);
  std::puts("test_diagnostics_devices: ok");
  return 0;
}
