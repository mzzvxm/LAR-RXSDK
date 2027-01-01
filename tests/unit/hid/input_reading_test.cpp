/**
 * @file        tests/unit/hid/input_reading_test.cpp
 * @brief       What InputSystem makes of the readings a driver reports.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "input_harness.h"

namespace {

using rex::hid::PadState;
using rex::test_input::g_fake;
using rex::test_input::MakePad;
using rex::test_input::Run;

PadState LeftStick(i16 x) {
  PadState state;
  state.thumb_lx = x;
  return state;
}

}  // namespace

REX_TEST_CASE("the stick rest test counts each read of the device once", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = LeftStick(0);
    ++g_fake[0].revision;

    // Nothing read yet, then one read asked about again and again.
    for (const u64 number : {0, 0, 0, 0, 0, 1, 1, 1, 1, 1}) {
      g_fake[0].numbers[1] = number;
      REQUIRE(input.GetState(0).has_value());
    }
    g_fake[0].states[1] = LeftStick(18000);
    g_fake[0].numbers[1] = 2;
    CHECK(input.GetState(0)->state.thumb_lx == 0);

    // Four reads at rest let it through.
    g_fake[0].states[1] = LeftStick(0);
    for (u64 number = 3; number < 7; ++number) {
      g_fake[0].numbers[1] = number;
      REQUIRE(input.GetState(0).has_value());
    }
    g_fake[0].states[1] = LeftStick(18000);
    g_fake[0].numbers[1] = 7;
    CHECK(input.GetState(0)->state.thumb_lx == 18000);
  });
}

REX_TEST_CASE("a button down when its pad was opened is a level and no press", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = rex::test_input::Buttons(rex::hid::kPadA);
    g_fake[0].openings[1] = {.buttons = rex::hid::kPadA};
    ++g_fake[0].revision;

    // An XInput pad's buttons pass at once.
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
    CHECK(input.TakePadPresses(0).value_or(0xFFFF) == 0);

    g_fake[0].states[1] = rex::test_input::Buttons(0);
    g_fake[0].openings[1] = {};
    REQUIRE(input.GetState(0).has_value());
    g_fake[0].states[1] = rex::test_input::Buttons(rex::hid::kPadA);
    CHECK(input.TakePadPresses(0).value_or(0) == rex::hid::kPadA);
  });
}

REX_TEST_CASE("a pad that cannot be read keeps what was known of it", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    using rex::test_input::Buttons;
    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = LeftStick(0);
    ++g_fake[0].revision;
    for (int i = 0; i < 4; ++i) {
      REQUIRE(input.GetState(0).has_value());
    }
    g_fake[0].devices = {MakePad(1, -1), MakePad(2, -1)};
    g_fake[0].states[2] = LeftStick(18000);
    ++g_fake[0].revision;
    REQUIRE(input.GetState(0).has_value());
    // Pad 2's stick has not been at rest: suppressed, before a stall and after it.
    CHECK(input.GetState(0)->state.thumb_lx == 0);
    g_fake[0].unavailable = {2};
    for (int i = 0; i < 8; ++i) {
      CHECK(input.GetState(0)->state.thumb_lx == 0);
    }
    g_fake[0].unavailable.clear();
    CHECK(input.GetState(0)->state.thumb_lx == 0);

    // A button held through a stall is not pressed again.
    g_fake[0].devices = {MakePad(1, -1)};
    ++g_fake[0].revision;
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    CHECK(input.TakePadPresses(0).value_or(0) == rex::hid::kPadA);
    g_fake[0].unavailable = {1};
    for (int i = 0; i < 8; ++i) {
      const auto read = input.GetState(0);
      REQUIRE(read.has_value());
      CHECK(read->state.buttons == 0);
      CHECK(input.TakePadPresses(0).value_or(0xFFFF) == 0);
    }
    g_fake[0].unavailable.clear();
    CHECK(input.TakePadPresses(0).value_or(0xFFFF) == 0);
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);

    // Let go during a stall, it is seen as let go, and the next press counts.
    g_fake[0].unavailable = {1};
    REQUIRE(input.GetState(0).has_value());
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].unavailable.clear();
    CHECK(input.GetState(0)->state.buttons == 0);
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    CHECK(input.TakePadPresses(0).value_or(0) == rex::hid::kPadA);
  });
}

REX_TEST_CASE("a button a menu consumed stays consumed through a stall", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    using rex::test_input::Buttons;
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    ++g_fake[0].revision;
    REQUIRE(input.GetState(0).has_value());
    input.AcquireUIBlock();
    input.ReleaseUIBlock();
    CHECK(input.GetState(0)->state.buttons == 0);
    g_fake[0].unavailable = {1};
    REQUIRE(input.GetState(0).has_value());
    g_fake[0].unavailable.clear();
    CHECK(input.GetState(0)->state.buttons == 0);
  });
}

REX_TEST_CASE("what goes down after a pad was opened is a press, however late the title reads",
              "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    // Opened with nothing held. The title's first read sees no device read yet.
    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].openings[1] = {};
    g_fake[0].numbers[1] = 0;
    g_fake[0].states[1] = PadState{};
    ++g_fake[0].revision;
    REQUIRE(input.GetState(0).has_value());

    PadState down = rex::test_input::Buttons(rex::hid::kPadA);
    down.right_trigger = 255;
    g_fake[0].states[1] = down;
    g_fake[0].numbers[1] = 1;
    const auto read = input.GetState(0);
    CHECK(read->state.buttons == rex::hid::kPadA);
    CHECK(read->state.right_trigger == 255);

    // And when the first read of all comes long after the open.
    g_fake[0].devices = {MakePad(2, -1)};
    g_fake[0].openings[2] = {};
    g_fake[0].numbers[2] = 200;
    g_fake[0].states[2] = down;
    ++g_fake[0].revision;
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
    CHECK(input.GetState(0)->state.right_trigger == 255);
  });
}

REX_TEST_CASE("what a pad held when opened is ignored until it is let go", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].openings[1] = {.buttons = rex::hid::kPadA, .right_trigger = 255};
    PadState held = rex::test_input::Buttons(rex::hid::kPadA);
    held.right_trigger = 255;
    g_fake[0].states[1] = held;
    ++g_fake[0].revision;
    CHECK(input.GetState(0)->state.buttons == 0);
    CHECK(input.GetState(0)->state.right_trigger == 0);
    // Let go and down again between two reads: the driver no longer lists it.
    g_fake[0].openings[1] = {};
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
    CHECK(input.GetState(0)->state.right_trigger == 255);
  });
}

REX_TEST_CASE("a pad that cannot be read leaves the other pads their keystrokes", "[hid]") {
  Run(
      "fake_a",
      [](rex::hid::IInputSystem& input) {
        using rex::test_input::Buttons;
        const auto next = [&input] {
          const auto key = input.GetKeystroke(0, rex::hid::KeystrokeSource::kPad);
          return key.has_value() ? static_cast<int>(key->flags) : 0;
        };
        g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1)};
        g_fake[0].states[1] = Buttons(rex::hid::kPadA);
        g_fake[0].states[2] = Buttons(0);
        ++g_fake[0].revision;
        CHECK(next() != 0);  // A down
        g_fake[0].unavailable = {1};
        CHECK(next() == 0);  // no key up for the pad that cannot be read
        g_fake[0].states[2] = Buttons(rex::hid::kPadB);
        CHECK(next() != 0);  // B down from the other pad
        g_fake[0].states[2] = Buttons(0);
        CHECK(next() != 0);  // and up
        CHECK(next() == 0);
      },
      /*shared=*/true);
}
