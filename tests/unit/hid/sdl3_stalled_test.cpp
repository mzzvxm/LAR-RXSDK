/**
 * @file        tests/unit/hid/sdl3_stalled_test.cpp
 * @brief       A device that stops answering does not hold up the title's calls.
 *
 * SDL holds its joystick lock while it talks to devices, and a device can keep it for a minute or
 * more. The stand-in here is an SDL virtual gamepad whose update callback sleeps: SDL calls it from
 * SDL_UpdateJoysticks with that lock held, as it does when a real device does not answer.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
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

constexpr auto kHang = std::chrono::seconds(10);
constexpr const char* kPadName = "ReXGlue stalled test pad";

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

/** The device that stops answering once, for as long as the test says. */
struct Device {
  std::atomic<bool> stop_answering{false};
  std::atomic<bool> answer_again{false};
  std::atomic<bool> waiting{false};

  static void SDLCALL Update(void* userdata) {
    auto* device = static_cast<Device*>(userdata);
    if (!device->stop_answering.exchange(false)) {
      return;
    }
    device->waiting = true;
    const auto until = Clock::now() + kHang;
    while (!device->answer_again && Clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    device->waiting = false;
  }
};

// Static: a reader left behind by Shutdown may still be inside it.
Device g_device;

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexhid-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> made = registration->create();
        driver.reset(static_cast<rex::hid::IInputDriver*>(made.release()));
      }
    }
    REQUIRE(driver);
    g_device.stop_answering = false;
    g_device.answer_again = false;
    REQUIRE(driver->Initialize(context).has_value());
  }

  /** Attaches the pad, holds its south button and waits until the driver reports that. */
  bool AttachAndHold() {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.name = kPadName;
    desc.userdata = &g_device;
    desc.Update = &Device::Update;
    instance = SDL_AttachVirtualJoystick(&desc);
    stick = instance ? SDL_OpenJoystick(instance) : nullptr;
    if (!stick) {
      return false;
    }
    bool held = false;
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < until) {
      static_cast<void>(driver->GetDeviceRevision());
      std::vector<rex::hid::PadDevice> devices;
      driver->EnumerateDevices(devices);
      for (const rex::hid::PadDevice& device : devices) {
        if (device.name != kPadName) {
          continue;
        }
        id = device.id;
        // Pressed once the driver has the pad open: SDL reports changes.
        if (!held) {
          held = SDL_SetJoystickVirtualButton(stick, 0, true);
        }
        const auto state = driver->GetDeviceState(id);
        if (state && (state->buttons & rex::hid::kPadA)) {
          return true;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
  }

  void StopAnswering() {
    g_device.stop_answering = true;
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (!g_device.waiting && Clock::now() < until) {
      static_cast<void>(driver->GetDeviceRevision());
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  rex::ModuleGroup group;
  Context context;
  std::unique_ptr<rex::hid::IInputDriver> driver;
  rex::hid::PadDeviceID id{};
  SDL_JoystickID instance = 0;
  SDL_Joystick* stick = nullptr;
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "sdl3 a healthy pad is read by the call that asks",
                     "[hid][sdl3]") {
  if (SDL_GetHintBoolean(SDL_HINT_AUTO_UPDATE_JOYSTICKS, true)) {
    driver->Shutdown();
    SKIP("SDL's own joystick update is on: the UI thread reads, not the driver's reader");
  }
  REQUIRE(AttachAndHold());
  int fresh = 0;
  bool down = true;
  for (int i = 0; i < 300; ++i) {
    down = !down;
    REQUIRE(SDL_SetJoystickVirtualButton(stick, 0, down));
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
    const auto state = driver->GetDeviceState(id);
    REQUIRE(state.has_value());
    fresh += ((state->buttons & rex::hid::kPadA) != 0) == down;
  }
  std::printf("healthy: %d of 300 changes seen by the first call\n", fresh);
  CHECK(fresh > 150);
  driver->Shutdown();
  SDL_CloseJoystick(stick);
  SDL_DetachVirtualJoystick(instance);
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a device that stops answering holds up no call",
                     "[hid][sdl3][stalled]") {
  if (SDL_GetHintBoolean(SDL_HINT_AUTO_UPDATE_JOYSTICKS, true)) {
    driver->Shutdown();
    SKIP("SDL's own joystick update is on: the UI thread reads, not the driver's reader");
  }
  REQUIRE(AttachAndHold());
  // From its next read on, the device does not answer.
  g_device.stop_answering = true;

  // The title: a hundred times a second, everything it can ask of a pad.
  std::vector<double> calls_ms;
  u32 held_after_a_second = 0;
  u32 readable_after_a_second = 0;
  const auto began = Clock::now();
  const auto timed = [&calls_ms](auto&& call) {
    const auto from = Clock::now();
    call();
    calls_ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - from).count());
  };
  std::vector<rex::hid::PadDevice> devices;
  while (Clock::now() - began < kHang - std::chrono::milliseconds(500)) {
    timed([&] { static_cast<void>(driver->GetDeviceRevision()); });
    timed([&] { driver->EnumerateDevices(devices); });
    timed([&] { static_cast<void>(driver->GetDeviceCapabilities(id)); });
    timed([&] {
      const auto state = driver->GetDeviceState(id);
      if (state && state->buttons && Clock::now() - began > std::chrono::seconds(1)) {
        ++held_after_a_second;
      }
    });
    timed([&] {
      const auto sample = driver->ReadDevice(id);
      if (sample && sample->available && Clock::now() - began > std::chrono::seconds(1)) {
        ++readable_after_a_second;
      }
    });
    timed([&] { static_cast<void>(driver->TakeDevicePresses(id)); });
    timed([&] { static_cast<void>(driver->SetDeviceVibration(id, {})); });
    CHECK(!devices.empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  const bool still_waiting = g_device.waiting;
  std::sort(calls_ms.begin(), calls_ms.end());
  REQUIRE_FALSE(calls_ms.empty());
  const double worst = calls_ms.back();
  const auto over = calls_ms.end() - std::upper_bound(calls_ms.begin(), calls_ms.end(), 1.0);
  std::printf("stalled: %zu calls, %td over 1 ms, worst %.3f ms\n", calls_ms.size(), over, worst);
  // The scheduler may take a millisecond from any thread; the device never may.
  CHECK(still_waiting);
  CHECK(calls_ms.size() >= 3000);
  CHECK(static_cast<size_t>(over) <= calls_ms.size() / 500);
  CHECK(worst < 50.0);
  CHECK(held_after_a_second == 0);
  CHECK(readable_after_a_second == 0);

  // It answers again, and the button that is still down is reported again.
  g_device.answer_again = true;
  bool back = false;
  const auto until = Clock::now() + std::chrono::seconds(2);
  while (!back && Clock::now() < until) {
    static_cast<void>(driver->GetDeviceRevision());
    const auto state = driver->GetDeviceState(id);
    back = state && (state->buttons & rex::hid::kPadA);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(back);

  driver->Shutdown();
  SDL_CloseJoystick(stick);
  SDL_DetachVirtualJoystick(instance);
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 Shutdown returns while a device does not answer",
                     "[hid][sdl3][stalled]") {
  if (SDL_GetHintBoolean(SDL_HINT_AUTO_UPDATE_JOYSTICKS, true)) {
    driver->Shutdown();
    SKIP("SDL's own joystick update is on: the UI thread reads, not the driver's reader");
  }
  REQUIRE(AttachAndHold());
  StopAnswering();
  REQUIRE(g_device.waiting);

  const auto from = Clock::now();
  driver->Shutdown();
  driver.reset();
  const auto took = Clock::now() - from;
  CHECK(g_device.waiting);
  CHECK(took < std::chrono::seconds(3));

  // Let the reader left behind finish, then put SDL back for the tests that follow.
  g_device.answer_again = true;
  while (g_device.waiting) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  SDL_CloseJoystick(stick);
  SDL_DetachVirtualJoystick(instance);
  SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}
