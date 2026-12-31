// Every shipped mapping (controllers/*.dhmap) parses with the mapping parser.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include "check.hpp"
#include "deckhand/midi/controller.hpp"

int main(int argc, char** argv) {
  namespace fs = std::filesystem;
  const fs::path folder = argc > 1 ? argv[1] : "controllers";  // ctest runs in the source folder
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(folder))
    if (entry.path().extension() == ".dhmap") files.push_back(entry.path());  // .dhmap.example has another extension
  std::sort(files.begin(), files.end());
  CHECK(!files.empty());
  int failed = 0;
  for (const fs::path& path : files) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream text;
    text << f.rdbuf();
    deckhand::Mapping m;
    std::string error;
    const bool ok = f.good() && deckhand::parse_mapping(text.str(), m, error);
    if (!ok || !error.empty() || m.name.empty()) {
      std::fprintf(stderr, "%s: %s\n", path.filename().string().c_str(), error.c_str());
      ++failed;
    }
  }
  CHECK(failed == 0);
  return 0;
}
