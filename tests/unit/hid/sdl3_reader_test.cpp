/**
 * @file        tests/unit/hid/sdl3_reader_test.cpp
 * @brief       The SDL driver's reading of a pad, against an SDL virtual gamepad.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>

#include "base/module_group.h"
#include "base/module_registration.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kPadName = "ReXGlue reader test pad";

class Context final : public rex::IDriverContext {
 public:
  rex::ISettingsRegistry& GetSettingsRegistry() override { return REX_SETTINGS(); }
  rex::ILogger& GetLogger() override { return REX_LOGGER(); }
  rex::Result<void> RunOnUIThread(rex::MoveOnlyFunction<void()> fn) override {
    fn();
    return rex::Ok();
  }
  void PostToUIThread(rex::MoveOnlyFunction<void()>) override {}
};

/** A virtual pad, opened by the test as well, so the driver's close is not the last one. */
struct VirtualPad {
  VirtualPad() {
    REQUIRE(SDL_InitSubSystem(SDL_INIT_GAMEPAD));
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.name = kPadName;
    instance = SDL_AttachVirtualJoystick(&desc);
    REQUIRE(instance != 0);
    stick = SDL_OpenJoystick(instance);
    REQUIRE(stick != nullptr);
  }
  ~VirtualPad() {
    SDL_CloseJoystick(stick);
    SDL_DetachVirtualJoystick(instance);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
  }

  SDL_JoystickID instance = 0;
  SDL_Joystick* stick = nullptr;
};

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexhid-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
  }

  void Start() {
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> made = registration->create();
        driver.reset(static_cast<rex::hid::IInputDriver*>(made.release()));
      }
    }
    REQUIRE(driver);
    REQUIRE(driver->Initialize(context).has_value());
  }

  bool FindPad() {
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < until) {
      static_cast<void>(driver->GetDeviceRevision());
      std::vector<rex::hid::PadDevice> devices;
      driver->EnumerateDevices(devices);
      for (const rex::hid::PadDevice& device : devices) {
        if (device.name == kPadName) {
          id = device.id;
          return true;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  }

  rex::ModuleGroup group;
  Context context;
  std::unique_ptr<rex::hid::IInputDriver> driver;
  rex::hid::PadDeviceID id{};
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "sdl3 a pad is opened with what SDL already knows of it",
                     "[hid][sdl3]") {
  VirtualPad pad;
  REQUIRE(SDL_SetJoystickVirtualAxis(pad.stick, SDL_GAMEPAD_AXIS_LEFTX, 18000));
  REQUIRE(SDL_SetJoystickVirtualButton(pad.stick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  SDL_UpdateJoysticks();

  Start();
  REQUIRE(FindPad());
  const auto first = driver->ReadDevice(id);
  REQUIRE(first.has_value());
  CHECK(first->state.thumb_lx == 18000);
  CHECK(first->state.buttons == rex::hid::kPadA);
  CHECK(first->held_since_open == rex::hid::kPadA);
  CHECK(driver->TakeDevicePresses(id) == 0);
  REQUIRE(first->number.has_value());

  // Later reads of the device are numbered.
  u64 number = *first->number;
  const auto until = Clock::now() + std::chrono::seconds(2);
  while (number < *first->number + 2 && Clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto next = driver->ReadDevice(id);
    REQUIRE(next.has_value());
    number = next->number.value_or(0);
  }
  CHECK(number >= *first->number + 2);

  // Let go and pressed again, it is a press like any other.
  REQUIRE(SDL_SetJoystickVirtualButton(pad.stick, SDL_GAMEPAD_BUTTON_SOUTH, false));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  static_cast<void>(driver->ReadDevice(id));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(driver->ReadDevice(id)->held_since_open == 0);
  REQUIRE(SDL_SetJoystickVirtualButton(pad.stick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  static_cast<void>(driver->ReadDevice(id));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(driver->TakeDevicePresses(id) == rex::hid::kPadA);
  driver->Shutdown();
}
