// An output device that stops by itself must stop counting as running, so the periodic check reopens it.
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "check.hpp"
#include "deckhand/audio/engine.hpp"

int main() {
  deckhand::Engine engine;
  deckhand::OutputConfig config;
  config.null_backend = true;
  std::string error;
  CHECK(engine.start(config, error));
  CHECK(engine.running());
  engine.test_drop_output();
  CHECK(!engine.running());
  CHECK(engine.start(config, error));
  CHECK(engine.running());

  // An output that goes quiet without a word still counts as running, but as stalled; opening it again cures it.
  CHECK(!engine.stalled());
  engine.test_stall_output();
  CHECK(!engine.stalled());  // a short hiccup is not a stall
  std::this_thread::sleep_for(std::chrono::milliseconds(3300));
  CHECK(engine.running() && engine.stalled());
  CHECK(engine.start(config, error));
  CHECK(!engine.stalled());
  std::this_thread::sleep_for(std::chrono::milliseconds(3300));
  CHECK(!engine.stalled());  // it is asked for sound again
  engine.stop();
  CHECK(!engine.stalled());
  CHECK(!engine.running());
  std::puts("test_output_lost: ok");
  return 0;
}
