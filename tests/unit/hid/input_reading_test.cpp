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
    g_fake[0].held_since_open[1] = rex::hid::kPadA;
    ++g_fake[0].revision;

    // An XInput pad's buttons pass at once.
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
    CHECK(input.TakePadPresses(0).value_or(0xFFFF) == 0);

    g_fake[0].states[1] = rex::test_input::Buttons(0);
    g_fake[0].held_since_open[1] = 0;
    REQUIRE(input.GetState(0).has_value());
    g_fake[0].states[1] = rex::test_input::Buttons(rex::hid::kPadA);
    CHECK(input.TakePadPresses(0).value_or(0) == rex::hid::kPadA);
  });
}
