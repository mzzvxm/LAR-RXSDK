/**
 * @file        tests/unit/hid/sdl3_reader_test.cpp
 * @brief       The SDL driver's reading of a pad, against an SDL virtual gamepad.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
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

/** What the virtual pad was last told, and whether it is answering. */
struct Device {
  std::atomic<u32> motors{0};  // low motor << 16 | high motor
  std::atomic<int> refuse_stops{0};
  std::atomic<int> starts{0};  // requests that ran the motors
  std::atomic<bool> stop_answering{false};
  std::atomic<bool> answer_again{false};
  std::atomic<bool> waiting{false};

  std::function<void()> on_running;  // called once, from the first request that runs the motors
  std::function<void()> every_running;

  static bool SDLCALL Rumble(void* userdata, Uint16 low, Uint16 high) {
    auto* device = static_cast<Device*>(userdata);
    if ((low != 0 || high != 0) && device->on_running) {
      std::exchange(device->on_running, nullptr)();
    }
    if ((low != 0 || high != 0) && device->every_running) {
      device->every_running();
    }
    if (low == 0 && high == 0 && device->refuse_stops > 0) {
      --device->refuse_stops;
      return false;
    }
    device->starts += (low != 0 || high != 0) ? 1 : 0;
    device->motors = (u32{low} << 16) | high;
    return true;
  }

  static void SDLCALL Update(void* userdata) {
    auto* device = static_cast<Device*>(userdata);
    if (!device->stop_answering.exchange(false)) {
      return;
    }
    device->waiting = true;
    const auto until = Clock::now() + std::chrono::seconds(10);
    while (!device->answer_again && Clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    device->waiting = false;
  }
};

// Static: a reader left behind by Shutdown may still be inside it.
Device g_device;

class Context final : public rex::IDriverContext {
 public:
  rex::ISettingsRegistry& GetSettingsRegistry() override { return REX_SETTINGS(); }
  rex::ILogger& GetLogger() override { return REX_LOGGER(); }
  rex::Result<void> RunOnUIThread(rex::MoveOnlyFunction<void()> fn) override {
    fn();
    return rex::Ok();
  }
  // As the app's context does, work posted by the UI thread itself runs at once.
  void PostToUIThread(rex::MoveOnlyFunction<void()> fn) override {
    if (ui_thread.load() == std::this_thread::get_id()) {
      fn();
      return;
    }
    std::lock_guard lock(mutex);
    posted.push_back(std::move(fn));
  }

  size_t RunPosted() {
    std::vector<rex::MoveOnlyFunction<void()>> run;
    {
      std::lock_guard lock(mutex);
      run.swap(posted);
    }
    ui_thread = std::this_thread::get_id();
    for (auto& fn : run) {
      fn();
    }
    ui_thread = std::thread::id{};
    return run.size();
  }

  std::atomic<std::thread::id> ui_thread{};
  std::mutex mutex;
  std::vector<rex::MoveOnlyFunction<void()>> posted;
};

/** Leaves the reading of pads to SDL's event loop, as on macOS, while it lasts. */
struct ReadByEventLoop {
  ReadByEventLoop() {
    SDL_SetHintWithPriority(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "1", SDL_HINT_OVERRIDE);
  }
  ~ReadByEventLoop() { SDL_ResetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS); }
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
    g_device.motors = 0;
    g_device.refuse_stops = 0;
    g_device.starts = 0;
    g_device.every_running = nullptr;
    g_device.stop_answering = false;
    g_device.answer_again = false;
    desc.userdata = &g_device;
    desc.Update = &Device::Update;
    desc.Rumble = &Device::Rumble;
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
    Make();
    REQUIRE(driver->Initialize(context).has_value());
  }

  void Make() {
    driver.reset();
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> made = registration->create();
        driver.reset(static_cast<rex::hid::IInputDriver*>(made.release()));
      }
    }
    REQUIRE(driver);
  }

  /**
   * Waits for a condition. Where SDL's event loop does the reading (macOS), the test's thread is
   * the UI thread, so the posted turns are run as it waits.
   */
  template <typename Condition>
  bool WaitFor(Condition&& condition) {
    const auto until = Clock::now() + std::chrono::seconds(3);
    while (!condition()) {
      if (Clock::now() > until) {
        return false;
      }
      Turn(std::chrono::milliseconds(5));
    }
    return true;
  }

  void Turn(std::chrono::milliseconds pause) {
    std::this_thread::sleep_for(pause);
    context.RunPosted();
  }

  /** Skips a test of the driver's own reader thread where there is none. */
  void NeedReaderThread() {
    if (SDL_GetHintBoolean(SDL_HINT_AUTO_UPDATE_JOYSTICKS, true)) {
      driver->Shutdown();
      SKIP("SDL's own joystick update is on: the driver has no reader thread here");
    }
  }

  /** Has the reader stuck in the device, as it is when a pad stops answering. */
  void StopAnswering() {
    NeedReaderThread();
    g_device.stop_answering = true;
    REQUIRE(WaitFor([this] {
      static_cast<void>(driver->GetDeviceRevision());
      return g_device.waiting.load();
    }));
  }

  bool FindPad() {
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < until) {
      static_cast<void>(driver->GetDeviceRevision());
      context.RunPosted();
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
  REQUIRE(first->opening.has_value());
  CHECK(first->opening->buttons == rex::hid::kPadA);
  CHECK(driver->TakeDevicePresses(id) == 0);
  REQUIRE(first->number.has_value());

  // Later reads of the device are numbered.
  u64 number = *first->number;
  const auto until = Clock::now() + std::chrono::seconds(2);
  while (number < *first->number + 2 && Clock::now() < until) {
    Turn(std::chrono::milliseconds(10));
    const auto next = driver->ReadDevice(id);
    REQUIRE(next.has_value());
    number = next->number.value_or(0);
  }
  CHECK(number >= *first->number + 2);

  // Let go and pressed again, it is a press like any other.
  REQUIRE(SDL_SetJoystickVirtualButton(pad.stick, SDL_GAMEPAD_BUTTON_SOUTH, false));
  Turn(std::chrono::milliseconds(20));
  static_cast<void>(driver->ReadDevice(id));
  Turn(std::chrono::milliseconds(20));
  CHECK(driver->ReadDevice(id)->opening->buttons == 0);
  REQUIRE(SDL_SetJoystickVirtualButton(pad.stick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  Turn(std::chrono::milliseconds(20));
  static_cast<void>(driver->ReadDevice(id));
  Turn(std::chrono::milliseconds(20));
  CHECK(driver->TakeDevicePresses(id) == rex::hid::kPadA);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 Shutdown stops the motors of a pad others hold",
                     "[hid][sdl3]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  REQUIRE(driver->SetDeviceVibration(id, {0x4000, 0x4000}).has_value());
  REQUIRE(WaitFor([] { return g_device.motors != 0; }));
  g_device.refuse_stops = 2;  // and the first tries are refused
  driver->Shutdown();
  CHECK(g_device.motors == 0);
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a stop the pad refused is tried again", "[hid][sdl3]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  REQUIRE(driver->SetDeviceVibration(id, {0x4000, 0x4000}).has_value());
  REQUIRE(WaitFor([] { return g_device.motors != 0; }));
  g_device.refuse_stops = 7;  // more than one turn tries
  static_cast<void>(driver->SetDeviceVibration(id, {}));
  CHECK(WaitFor([this] {
    static_cast<void>(driver->GetDeviceState(id));
    return g_device.motors == 0;
  }));
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a stop asked while the pad does not answer still reaches it",
                     "[hid][sdl3][stalled]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  REQUIRE(driver->SetDeviceVibration(id, {0x4000, 0x4000}).has_value());
  REQUIRE(WaitFor([] { return g_device.motors != 0; }));
  StopAnswering();
  static_cast<void>(driver->SetDeviceVibration(id, {}));
  driver->Shutdown();
  driver.reset();
  g_device.answer_again = true;
  CHECK(WaitFor([] { return g_device.motors == 0; }));
  // The reader left behind finishes before the pad goes.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

REX_TEST_CASE_METHOD(Fixture,
                     "sdl3 a stop asked during the UI thread's turn gets a turn of its own",
                     "[hid][sdl3]") {
  const ReadByEventLoop by_event_loop;
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  context.RunPosted();
  g_device.on_running = [this] { static_cast<void>(driver->SetDeviceVibration(id, {})); };
  REQUIRE(driver->SetDeviceVibration(id, {0x4000, 0x4000}).has_value());
  REQUIRE(context.RunPosted() == 1);
  // The title is paused: nothing else asks.
  context.RunPosted();
  CHECK(g_device.motors == 0);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a pump stuck in a device makes the pads unreadable",
                     "[hid][sdl3][stalled]") {
  const ReadByEventLoop by_event_loop;
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  context.RunPosted();
  g_device.stop_answering = true;
  static_cast<void>(driver->GetDeviceRevision());
  std::thread ui([this] { context.RunPosted(); });
  const bool waiting = WaitFor([] { return g_device.waiting.load(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  const auto sample = driver->ReadDevice(id);
  g_device.answer_again = true;
  ui.join();
  REQUIRE(waiting);
  REQUIRE(sample.has_value());
  CHECK_FALSE(sample->available);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a driver destroyed with a stuck reader is remembered",
                     "[hid][sdl3][stalled]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  StopAnswering();
  driver.reset();  // without Shutdown
  Make();
  const auto from = Clock::now();
  const auto started = driver->Initialize(context);
  const auto took = Clock::now() - from;
  g_device.answer_again = true;
  CHECK_FALSE(started.has_value());
  CHECK(took < std::chrono::milliseconds(500));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a start while an old reader is stuck fails at once",
                     "[hid][sdl3][stalled]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  StopAnswering();
  driver->Shutdown();
  Make();
  const auto from = Clock::now();
  const auto started = driver->Initialize(context);
  const auto took = Clock::now() - from;
  g_device.answer_again = true;
  CHECK_FALSE(started.has_value());
  CHECK(took < std::chrono::milliseconds(500));

  // Once the device answers, the next start works.
  CHECK(WaitFor([this] { return driver->Initialize(context).has_value(); }));
  CHECK(FindPad());
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a remapped pad's capabilities are read again", "[hid][sdl3]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  constexpr u16 kNoNavigation = 0x0010;
  REQUIRE((driver->GetDeviceCapabilities(id)->flags & kNoNavigation) == 0);

  char guid[64] = {};
  SDL_GUIDToString(SDL_GetJoystickGUIDForID(pad.instance), guid, sizeof(guid));
  const std::string mapping =
      std::string(guid) + "," + kPadName + ",a:b0,b:b1,x:b2,y:b3,leftx:a0,lefty:a1,";
  REQUIRE(SDL_SetGamepadMapping(pad.instance, mapping.c_str()));
  CHECK(WaitFor([this] {
    const auto caps = driver->GetDeviceCapabilities(id);
    return caps && (caps->flags & kNoNavigation) != 0;
  }));
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a pad that has said nothing has no reads counted at first",
                     "[hid][sdl3]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  // Reads that bring nothing, for less than the settling time.
  const auto quiet_until = Clock::now() + std::chrono::milliseconds(100);
  while (Clock::now() < quiet_until) {
    CHECK(driver->ReadDevice(id)->number == 0);
    Turn(std::chrono::milliseconds(5));
  }
  // The first report ends it at once.
  REQUIRE(SDL_SetJoystickVirtualAxis(pad.stick, SDL_GAMEPAD_AXIS_LEFTX, 18000));
  CHECK(WaitFor([this] { return driver->ReadDevice(id)->number.value_or(0) > 0; }));
  CHECK(driver->ReadDevice(id)->state.thumb_lx == 18000);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a silent pad's reads are counted after the settling time",
                     "[hid][sdl3]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  CHECK(WaitFor([this] { return driver->ReadDevice(id)->number.value_or(0) >= 4; }));
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a refused stop from a paused title is tried again unasked",
                     "[hid][sdl3]") {
  const ReadByEventLoop by_event_loop;
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  context.RunPosted();
  REQUIRE(driver->SetDeviceVibration(id, {0x4000, 0x4000}).has_value());
  context.RunPosted();
  REQUIRE(g_device.motors != 0);
  g_device.refuse_stops = 2;
  static_cast<void>(driver->SetDeviceVibration(id, {}));
  context.RunPosted();
  CHECK(g_device.motors == 0);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a start waiting for SDL is not sent after a newer stop",
                     "[hid][sdl3]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  NeedReaderThread();
  SDL_LockJoysticks();  // someone else is inside SDL
  static_cast<void>(driver->SetDeviceVibration(id, {0x4000, 0x4000}));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  static_cast<void>(driver->SetDeviceVibration(id, {}));
  SDL_UnlockJoysticks();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(g_device.starts == 0);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a turn the UI thread has not started yet counts as a read",
                     "[hid][sdl3]") {
  const ReadByEventLoop by_event_loop;
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  context.RunPosted();
  static_cast<void>(driver->GetDeviceRevision());  // asks for a turn
  // The UI thread is held up before it gets to it.
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  const auto sample = driver->ReadDevice(id);
  REQUIRE(sample.has_value());
  CHECK_FALSE(sample->available);
  context.RunPosted();
  CHECK(driver->ReadDevice(id)->available);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 requests during the UI thread's turn do not keep it busy",
                     "[hid][sdl3]") {
  const ReadByEventLoop by_event_loop;
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  context.RunPosted();
  int asked = 0;
  // The title asks for something else during every write.
  g_device.every_running = [this, &asked] {
    if (++asked < 20) {
      std::thread([this, &asked] {
        const u16 speed = static_cast<u16>(0x4000 + asked * 0x100);
        static_cast<void>(driver->SetDeviceVibration(id, {speed, speed}));
      }).join();
    }
  };
  static_cast<void>(driver->SetDeviceVibration(id, {0x4000, 0x4000}));
  context.RunPosted();
  CHECK(g_device.starts == 2);
  g_device.every_running = nullptr;
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a remap leaves no button down under its old name",
                     "[hid][sdl3]") {
  VirtualPad pad;
  Start();
  REQUIRE(FindPad());
  REQUIRE(SDL_SetJoystickVirtualButton(pad.stick, 0, true));
  REQUIRE(WaitFor([this] { return driver->ReadDevice(id)->state.buttons == rex::hid::kPadA; }));

  char guid[64] = {};
  SDL_GUIDToString(SDL_GetJoystickGUIDForID(pad.instance), guid, sizeof(guid));
  const std::string mapping = std::string(guid) + "," + kPadName + ",a:b1,b:b0,leftx:a0,lefty:a1,";
  REQUIRE(SDL_SetGamepadMapping(pad.instance, mapping.c_str()));
  CHECK(WaitFor([this] { return driver->ReadDevice(id)->state.buttons == rex::hid::kPadB; }));
  REQUIRE(SDL_SetJoystickVirtualButton(pad.stick, 0, false));
  CHECK(WaitFor([this] { return driver->ReadDevice(id)->state.buttons == 0; }));
  driver->Shutdown();
}
