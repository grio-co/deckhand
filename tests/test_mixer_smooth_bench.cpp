// Block-processing time of the engine with two decks playing: nothing changing, and a mixer setting changing every block.
// Prints the numbers (no timing assertions) and a hash of the default-path output, so before / after builds can be compared.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "check.hpp"
#include "mixer_smooth_rig.hpp"

using namespace msr;

namespace {
double time_blocks(bool change, std::uint64_t* hash) {
  Rig r(110, true, 2);
  r.e.send(cmd(Op::EqLow, 0, 0.2f));
  r.e.send(cmd(Op::EqHigh, 1, 0.8f));
  std::vector<float> blk(kBlock * 2);
  const int blocks = 20000;
  std::uint64_t h = 1469598103934665603ull;
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < blocks; ++i) {
    if (change) r.e.send(setting(mx::MixerField::EqKillDb, 20.0f + static_cast<float>(i % 40)));
    r.e.render(blk.data(), kBlock);
    if (hash && i % 97 == 0)
      for (int k = 0; k < static_cast<int>(kBlock) * 2; k += 31) {
        std::uint32_t u;
        std::memcpy(&u, &blk[k], 4);
        h = (h ^ u) * 1099511628211ull;
      }
  }
  const auto t1 = std::chrono::steady_clock::now();
  if (hash) *hash = h;
  return std::chrono::duration<double, std::micro>(t1 - t0).count() / blocks;
}
}  // namespace

int main() {
  std::uint64_t h = 0;
  double idle = 1e9, busy = 1e9;
  for (int k = 0; k < 5; ++k) idle = std::min(idle, time_blocks(false, &h));
  for (int k = 0; k < 5; ++k) busy = std::min(busy, time_blocks(true, nullptr));
  std::printf("block time (256 frames, 2 decks, best of 5): steady %.2f us, setting changing every block %.2f us\n", idle, busy);
  std::printf("steady output hash %016llx\n", static_cast<unsigned long long>(h));
  return 0;
}
