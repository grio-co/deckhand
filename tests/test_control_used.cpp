// The control name an engine command stands for: what the screen lights up when a controller is used.
#include <cstdio>

#include "deckhand/app/controls.hpp"
#include "skin_view.hpp"

using namespace deckhand;

static int failures = 0;

static void expect(Op op, int deck, int i, const char* want) {
  Command c;
  c.op = op;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = i;
  const std::string got = command_control_name(c);
  if (got != want) {
    std::printf("FAIL op %d deck %d i %d: got '%s', want '%s'\n", static_cast<int>(op), deck, i, got.c_str(), want);
    ++failures;
  }
}

int main() {
  expect(Op::PlayToggle, 0, 0, "deck1.play");
  expect(Op::CueDown, 1, 0, "deck2.cue");
  expect(Op::CueUp, 1, 0, "deck2.cue");
  expect(Op::HotCueDown, 0, 2, "deck1.hotcue.3");
  expect(Op::HotCueUp, 0, 2, "deck1.hotcue.3");
  expect(Op::EqHigh, 3, 0, "deck4.eq_high");
  expect(Op::Crossfader, 0, 0, "mixer.crossfader");
  expect(Op::FxEnable, 1, 2, "deck2.fx3.on");
  expect(Op::FxWet, kFxMaster, 0, "mixer.fx1.wet");
  expect(Op::JogTurn, 0, 0, "");
  expect(Op::Load, 0, 0, "");
  // Every name handed out is one the control table accepts.
  const auto list = list_controls();
  for (int op = 0; op < 96; ++op) {
    Command c;
    c.op = static_cast<Op>(op);
    const std::string name = command_control_name(c);
    if (name.empty()) continue;
    bool known = false;
    for (const ControlInfo& info : list) known = known || info.name == name;
    if (!known) {
      std::printf("FAIL op %d gives unknown control '%s'\n", op, name.c_str());
      ++failures;
    }
  }
  // The master effect row in the skin binds to the same names a controller's commands light up.
  for (const auto& [binding, want] : {std::pair{"mixer.master.fx[1].select", "mixer.fx1.select"},
                                      std::pair{"mixer.master.fx[1].on", "mixer.fx1.on"},
                                      std::pair{"mixer.master.fx[1].wet", "mixer.fx1.wet"}}) {
    const ui::Target t = ui::map_binding(binding);
    if (t.type != ui::Target::Type::Control || t.name != want) {
      std::printf("FAIL binding %s gives '%s', want '%s'\n", binding, t.name.c_str(), want);
      ++failures;
    }
  }
  if (failures == 0) std::printf("ok\n");
  return failures == 0 ? 0 : 1;
}
