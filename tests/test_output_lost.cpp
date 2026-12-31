// An output device that stops by itself must stop counting as running, so the periodic check reopens it.
#include <cstdio>
#include <string>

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
  engine.stop();
  CHECK(!engine.running());
  std::puts("test_output_lost: ok");
  return 0;
}
