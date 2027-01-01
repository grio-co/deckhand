#include "diagnostics_devices.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "deckhand/core/utf8_path.hpp"

namespace deckhand::diagnostics {
namespace {

void add(std::vector<std::string>& to, const std::string& name) {
  if (!name.empty() && std::find(to.begin(), to.end(), name) == to.end()) to.push_back(name);
}

bool has(const std::vector<std::string>& in, const std::string& name) {
  return std::find(in.begin(), in.end(), name) != in.end();
}

}  // namespace

bool device_watch_enabled(const std::string& data_dir) {
  std::error_code ec;
  return std::filesystem::exists(utf8_path(data_dir + "/experimental-device-watch"), ec);
}

std::vector<std::string> observe_devices(const std::string& data_dir, const Snapshot& now) {
  Snapshot seen;
  {
    std::ifstream in(utf8_path(data_dir + "/devices-seen.txt"));
    std::string line;
    while (std::getline(in, line)) {
      if (line.starts_with("os ")) seen.os = line.substr(3);
      else if (line.starts_with("controller ")) add(seen.controllers, line.substr(11));
      else if (line.starts_with("output ")) add(seen.outputs, line.substr(7));
    }
  }
  std::vector<std::string> gone;
  if (seen.os != now.os) {
    if (!seen.os.empty()) {
      for (const std::string& n : seen.controllers)
        if (!has(now.controllers, n)) gone.push_back(n);
      for (const std::string& n : seen.outputs)
        if (!has(now.outputs, n)) gone.push_back(n);
    }
    seen = Snapshot{now.os, {}, {}};
  }
  for (const std::string& n : now.controllers) add(seen.controllers, n);
  for (const std::string& n : now.outputs) add(seen.outputs, n);
  std::ofstream out(utf8_path(data_dir + "/devices-seen.txt"), std::ios::trunc);
  out << "os " << seen.os << '\n';
  for (const std::string& n : seen.controllers) out << "controller " << n << '\n';
  for (const std::string& n : seen.outputs) out << "output " << n << '\n';
  return gone;
}

}  // namespace deckhand::diagnostics
