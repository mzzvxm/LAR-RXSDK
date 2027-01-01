/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "hid/sdl3/sdl3_input_driver.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/logging/log_category.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>

#include "hid/sdl3/joystick_update_gate.h"

#if REX_PLATFORM_WIN32
#include "base/platform_win.h"
#else
#include <dlfcn.h>
#endif

namespace rex::hid::sdl3 {

namespace {

constexpr u32 kRumbleDurationMs = 0xFFFF;
constexpr int kStopTries = 5;
constexpr u32 kStopRetryMs = 10;
constexpr size_t kMaxEventsBeforeFlush = 64;
// A connected pad that would not open is tried again this many times, this far apart.
constexpr int kOpenRetries = 5;
// A trigger below this is let go, as the input system's own threshold has it.
constexpr u8 kTriggerLetGo = 30;
// SDL starts the sticks of some pads at zero until their first report, and cannot say that it has
// had none. A pad that opens centred with nothing down and sends nothing therefore has no reads
// counted for this long. The limit: a pad whose first report takes longer has its zeros counted.
constexpr u64 kSettleNs = 250'000'000;
constexpr u64 kOpenRetryMs = 1000;
// How long a call waits for the read it asked for, when the reader was free: a healthy pad is read
// in far less, so the call returns what that read found. A reader that takes longer is not waited for.
constexpr u64 kFreshReadWaitNs = 500'000;
// A read under way for this long means a device is not answering: the pads then report nothing held.
constexpr u64 kStalledReadNs = 500'000'000;
// How long Shutdown waits for the reader before it leaves it behind.
constexpr auto kReaderExitWait = std::chrono::seconds(1);

constexpr u8 kSubtypeGamepad = 0x01;
constexpr u8 kSubtypeWheel = 0x02;
constexpr u8 kSubtypeArcadeStick = 0x03;
constexpr u8 kSubtypeFlightStick = 0x04;
constexpr u8 kSubtypeDancePad = 0x05;
constexpr u8 kSubtypeGuitar = 0x06;
constexpr u8 kSubtypeDrumKit = 0x08;
constexpr u8 kSubtypeArcadePad = 0x13;
constexpr u16 kCapsWireless = 0x0002;
constexpr u16 kCapsNoNavigation = 0x0010;
constexpr u16 kSupportedButtons = 0xF3FF | kPadGuide;

// The events after which the set of pads may differ. A removal can bring only the joystick one.
bool IsDeviceEvent(u32 type) {
  return type == SDL_EVENT_JOYSTICK_ADDED || type == SDL_EVENT_JOYSTICK_REMOVED ||
         type == SDL_EVENT_GAMEPAD_ADDED || type == SDL_EVENT_GAMEPAD_REMOVED;
}

Error NotConnected() {
  return Error(ErrorCategory::kNotFound, "the pad disconnected");
}

bool NameContainsCI(const char* name, std::string_view needle) {
  if (!name || needle.empty()) {
    return false;
  }
  const std::string_view haystack(name);
  return std::search(
             haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == static_cast<unsigned char>(b);
             }) != haystack.end();
}

u8 SDLTypeToSubtype(SDL_JoystickType type, const char* name) {
  switch (type) {
    case SDL_JOYSTICK_TYPE_GAMEPAD:
      if (NameContainsCI(name, "guitar")) {
        return kSubtypeGuitar;
      }
      if (NameContainsCI(name, "drum")) {
        return kSubtypeDrumKit;
      }
      if (NameContainsCI(name, "wheel")) {
        return kSubtypeWheel;
      }
      if (NameContainsCI(name, "dancepad") || NameContainsCI(name, "dance pad")) {
        return kSubtypeDancePad;
      }
      if (NameContainsCI(name, "flightstick") || NameContainsCI(name, "flight stick") ||
          NameContainsCI(name, "hotas")) {
        return kSubtypeFlightStick;
      }
      if (NameContainsCI(name, "arcadepad") || NameContainsCI(name, "arcade pad")) {
        return kSubtypeArcadePad;
      }
      if (NameContainsCI(name, "arcade")) {
        return kSubtypeArcadeStick;
      }
      return kSubtypeGamepad;
    case SDL_JOYSTICK_TYPE_WHEEL:
      return kSubtypeWheel;
    case SDL_JOYSTICK_TYPE_ARCADE_STICK:
      return kSubtypeArcadeStick;
    case SDL_JOYSTICK_TYPE_FLIGHT_STICK:
      return kSubtypeFlightStick;
    case SDL_JOYSTICK_TYPE_DANCE_PAD:
      return kSubtypeDancePad;
    case SDL_JOYSTICK_TYPE_GUITAR:
      return kSubtypeGuitar;
    case SDL_JOYSTICK_TYPE_DRUM_KIT:
      return kSubtypeDrumKit;
    case SDL_JOYSTICK_TYPE_ARCADE_PAD:
      return kSubtypeArcadePad;
    default:
      return kSubtypeGamepad;
  }
}

u8 GamepadSubtype(SDL_Gamepad* gamepad) {
  return SDLTypeToSubtype(SDL_GetJoystickType(SDL_GetGamepadJoystick(gamepad)),
                          SDL_GetGamepadName(gamepad));
}

PadType ToPadType(SDL_GamepadType type) {
  switch (type) {
    case SDL_GAMEPAD_TYPE_STANDARD:
      return PadType::kStandard;
    case SDL_GAMEPAD_TYPE_XBOX360:
      return PadType::kX360;
    case SDL_GAMEPAD_TYPE_XBOXONE:
      return PadType::kXOne;
    case SDL_GAMEPAD_TYPE_PS3:
      return PadType::kPS3;
    case SDL_GAMEPAD_TYPE_PS4:
      return PadType::kPS4;
    case SDL_GAMEPAD_TYPE_PS5:
      return PadType::kPS5;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
      return PadType::kSwitchPro;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
      return PadType::kSwitchJoyCon;
    default:
      return PadType::kUnknown;
  }
}

i32 GetXInputSlot([[maybe_unused]] SDL_Gamepad* gamepad) {
#if REX_PLATFORM_WIN32
  constexpr i32 kXInputSlotCount = 4;
  const char* path = SDL_GetGamepadPath(gamepad);
  if (path && std::string_view(path).starts_with("XInput#")) {
    const int index = SDL_GetGamepadPlayerIndex(gamepad);
    if (index >= 0 && index < kXInputSlotCount) {
      return index;
    }
  }
#endif
  return -1;
}

// Keeps this library, and SDL with it, mapped: a reader left inside a device call returns into them.
bool PinThisModule() {
#if REX_PLATFORM_WIN32
  HMODULE module = nullptr;
  return GetModuleHandleExW(
             GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
             reinterpret_cast<LPCWSTR>(&PinThisModule), &module) != 0;
#else
  Dl_info info{};
  return dladdr(reinterpret_cast<const void*>(&PinThisModule), &info) && info.dli_fname &&
         dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE) != nullptr;
#endif
}

// SDL's axes and buttons in the terms of the title's pad. Events and the read at open share these.
void SetAxis(PadState& pad, int axis, i16 value) {
  switch (axis) {
    case SDL_GAMEPAD_AXIS_LEFTX:
      pad.thumb_lx = value;
      break;
    case SDL_GAMEPAD_AXIS_LEFTY:
      pad.thumb_ly = static_cast<i16>(~value);
      break;
    case SDL_GAMEPAD_AXIS_RIGHTX:
      pad.thumb_rx = value;
      break;
    case SDL_GAMEPAD_AXIS_RIGHTY:
      pad.thumb_ry = static_cast<i16>(~value);
      break;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
      pad.left_trigger = static_cast<u8>(value >> 7);
      break;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
      pad.right_trigger = static_cast<u8>(value >> 7);
      break;
    default:
      break;
  }
}

constexpr std::array<u16, 21> kButtonLookup = {
    kPadA,
    kPadB,
    kPadX,
    kPadY,
    kPadBack,
    kPadGuide,
    kPadStart,
    kPadLeftThumb,
    kPadRightThumb,
    kPadLeftShoulder,
    kPadRightShoulder,
    kPadDPadUp,
    kPadDPadDown,
    kPadDPadLeft,
    kPadDPadRight,
    kPadGuide,
    kPadY,
    kPadB,
    kPadX,
    kPadA,
    kPadGuide,
};
static_assert(SDL_GAMEPAD_BUTTON_SOUTH == 0);
static_assert(SDL_GAMEPAD_BUTTON_DPAD_RIGHT == 14);

// A stop can be refused once and taken a moment later, and nobody may ask again: on quit, or from a
// paused title. So it is tried a few times. SDL takes a stop at once for a pad whose motors never ran.
bool StopMotors(SDL_Gamepad* gamepad) {
  for (int attempt = 1; !SDL_RumbleGamepad(gamepad, 0, 0, 0); ++attempt) {
    if (attempt == kStopTries) {
      return false;
    }
    SDL_Delay(kStopRetryMs);
  }
  return true;
}

// Everything SDL knows of where a pad is now.
PadState ReadLevels(SDL_Gamepad* gamepad) {
  PadState state;
  for (int axis = 0; axis < SDL_GAMEPAD_AXIS_COUNT; ++axis) {
    SetAxis(state, axis, SDL_GetGamepadAxis(gamepad, static_cast<SDL_GamepadAxis>(axis)));
  }
  for (size_t button = 0; button < kButtonLookup.size(); ++button) {
    if (SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(button))) {
      state.buttons = static_cast<u16>(state.buttons | kButtonLookup[button]);
    }
  }
  return state;
}

// Stops the motors, then closes. The close alone leaves them running while anyone else holds the pad
// open.
void StopAndClose(SDL_Gamepad* gamepad) {
  StopMotors(gamepad);
  SDL_CloseGamepad(gamepad);
}

// The events after which what a pad is or has may differ, with the same pads connected.
bool ChangesDescription(u32 type) {
  return type == SDL_EVENT_GAMEPAD_REMAPPED || type == SDL_EVENT_GAMEPAD_STEAM_HANDLE_UPDATED ||
         type == SDL_EVENT_JOYSTICK_BATTERY_UPDATED;
}

struct JoystickLock {
  JoystickLock() { SDL_LockJoysticks(); }
  ~JoystickLock() { SDL_UnlockJoysticks(); }
};

// What drivers before this one left: readers still inside a device call, and starts of SDL that
// nothing has undone.
std::atomic<int> g_readers_left_behind{0};
std::atomic<int> g_starts_left_behind{0};

}  // namespace

// Who touches SDL: one reader (a thread of the driver's own, or the UI thread where SDL's own update
// is on) and the teardown. Every SDL joystick and gamepad call takes SDL's joystick lock, which SDL
// holds while it looks for new devices, and a device can keep that search waiting for a minute or
// more. The title's calls therefore only read what the reader last published.
struct SDL3InputDriver::State {
  struct Controller {
    SDL_Gamepad* sdl = nullptr;
    PadDeviceID id = kInvalidPadDeviceID;
    PadState state;
    u16 presses = 0;
    i32 xinput_slot = -1;
    u64 reads = 0;  // device reads since the open, once its levels can be believed
    u64 opened_ns = 0;
    bool reported = false;  // SDL has had something from the device
    PadOpening opening;
  };

  // One pad as the title's calls see it.
  struct Published {
    PadDevice device;
    PadCapabilities caps;
    PadState state;
    u16 presses = 0;
    u64 reads = 0;
    PadOpening opening;
    std::optional<PadVibration> wanted_vibration;  // not yet handed to SDL
    u64 vibration_number = 0;                      // counts the requests
    bool vibration_refused = false;                // SDL's answer to the last one it was given
  };

  IDriverContext* context = nullptr;
  std::atomic<u64> revision{1};
  std::atomic<bool> running{false};
  std::atomic<bool> pump_queued{false};
  std::atomic<bool> pump_again{false};  // something arrived that the queued pump may have passed
  std::atomic<size_t> unflushed{0};

  std::mutex event_mutex;
  std::vector<SDL_Event> pending;

  std::mutex mutex;  // the reader's: held across SDL calls, never taken by the title's calls
  std::vector<Controller> controllers;
  u64 next_id = 1;
  bool devices_dirty = true;  // publish the list again; guarded by mutex
  int open_retries = 0;       // left for the pads present now; guarded by mutex
  // Set when the controllers must be compared with SDL's list at the next drain.
  std::atomic<bool> reconcile_due{false};
  // SDL_GetTicks of the next try to open a pad that failed, 0 for none.
  std::atomic<u64> retry_at_ms{0};

  std::atomic<bool> events_up{false};
  std::atomic<bool> gamepad_up{false};

  // True when SDL's event loop no longer reads the joysticks (SDL_HINT_AUTO_UPDATE_JOYSTICKS is
  // "0"): the loop then does not wake the UI thread every millisecond while a pad is open. Written
  // once on the UI thread before the first pad can be opened.
  std::atomic<bool> on_demand{false};
  JoystickUpdateGate update_gate;

  std::mutex published_mutex;  // never held across an SDL call
  std::vector<Published> published;

  std::mutex reader_mutex;
  std::condition_variable reader_wake;
  std::condition_variable reader_done;
  u64 requested = 0;       // guarded by reader_mutex, as are the three below
  bool read_wanted = false;
  bool stop = false;
  bool exited = false;
  bool left_behind = false;
  std::atomic<u64> served{0};
  std::atomic<u64> busy_since_ns{0};  // when the read under way began, 0 for none
  std::atomic<bool> stall_told{false};
  std::thread reader;

  static bool EventWatch(void* userdata, SDL_Event* event);
  void HandleEvent(const SDL_Event& event);
  std::unique_lock<std::mutex> DrainAndLock();
  void ProcessEventLocked(const SDL_Event& event);
  void OnJoystickAddedLocked(const SDL_Event& event);
  void OnGamepadAddedLocked(const SDL_Event& event);
  void OnGamepadRemovedLocked(const SDL_Event& event);
  bool OpenLocked(SDL_JoystickID instance);
  void ReconcileLocked();
  void OnAxisLocked(const SDL_Event& event);
  void OnButtonLocked(const SDL_Event& event);
  Controller* FindByInstance(SDL_JoystickID instance);
  Controller* FindByID(PadDeviceID id);
  static PadDevice DescribeLocked(const Controller& controller);
  static PadCapabilities CapabilitiesLocked(const Controller& controller);
  void PublishLocked();
  void Service(bool read, bool pumped = false);
  void VibrateRequested();
  void Refresh(const std::shared_ptr<State>& self, bool must_run = false);
  void PumpTurn();
  void Ask(bool read);
  bool Stalled() const;
  void ReaderMain();
  bool StopReader();
  bool RetireReader();
};

bool SDL3InputDriver::State::EventWatch(void* userdata, SDL_Event* event) {
  if (!userdata || !event) {
    return false;
  }
  const auto type = event->type;
  if (type < SDL_EVENT_JOYSTICK_AXIS_MOTION || type >= SDL_EVENT_FINGER_DOWN) {
    return false;
  }
  static_cast<State*>(userdata)->HandleEvent(*event);
  return false;
}

void SDL3InputDriver::State::HandleEvent(const SDL_Event& event) {
  // SDL's queue is never polled and can reach 3.5 MB, so flush it every 64 events.
  if (++unflushed > kMaxEventsBeforeFlush) {
    SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_FINGER_DOWN - 1);
    unflushed = 0;
  }
  {
    std::lock_guard<std::mutex> guard(event_mutex);
    pending.push_back(event);
  }
}

std::unique_lock<std::mutex> SDL3InputDriver::State::DrainAndLock() {
  std::vector<SDL_Event> events;
  {
    std::lock_guard<std::mutex> guard(event_mutex);
    events.swap(pending);
  }
  std::unique_lock<std::mutex> guard(mutex);
  bool devices_changed = false;
  std::vector<SDL_JoystickID> remapped;
  for (const SDL_Event& event : events) {
    if (event.type == SDL_EVENT_GAMEPAD_REMAPPED) {
      remapped.push_back(event.gdevice.which);
    }
    devices_changed |= IsDeviceEvent(event.type);
    devices_dirty |= ChangesDescription(event.type);
    ProcessEventLocked(event);
  }
  // A button held under the old mapping is never released under its old name, so the levels are
  // read again and what the batch counted as presses is dropped.
  for (const SDL_JoystickID instance : remapped) {
    if (Controller* controller = FindByInstance(instance)) {
      controller->state = ReadLevels(controller->sdl);
      controller->presses = 0;
      controller->opening.buttons =
          static_cast<u16>(controller->opening.buttons & controller->state.buttons);
    }
  }
  if (devices_changed) {
    open_retries = kOpenRetries;
    devices_dirty = true;
  }
  if (reconcile_due.exchange(false) || devices_changed) {
    ReconcileLocked();
  }
  return guard;
}

// The events say what changed; SDL's list says what is there. An event can name a pad that is gone
// again by the time it is handled, a removal can come without GAMEPAD_REMOVED (SDL sends none when
// it can no longer tell that the device was a gamepad) and an open can fail, so after any change the
// controllers are matched against the list. SDL leaves ignored devices out of it.
void SDL3InputDriver::State::ReconcileLocked() {
  if (!gamepad_up) {
    return;
  }
  std::erase_if(controllers, [this](const Controller& controller) {
    if (SDL_GamepadConnected(controller.sdl)) {
      return false;
    }
    REXHID_INFO("SDL: closing a gamepad that is no longer connected");
    devices_dirty = true;
    StopAndClose(controller.sdl);
    return true;
  });
  bool failed = false;
  int count = 0;
  if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
    for (int i = 0; i < count; ++i) {
      failed |= !OpenLocked(ids[i]);
    }
    SDL_free(ids);
  }
  if (failed && open_retries > 0) {
    --open_retries;
    retry_at_ms = SDL_GetTicks() + kOpenRetryMs;
  } else {
    retry_at_ms = 0;
  }
}

void SDL3InputDriver::State::ProcessEventLocked(const SDL_Event& event) {
  switch (event.type) {
    case SDL_EVENT_JOYSTICK_ADDED:
      OnJoystickAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_ADDED:
      OnGamepadAddedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      OnGamepadRemovedLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
      OnAxisLocked(event);
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      OnButtonLocked(event);
      break;
    default:
      break;
  }
}

void SDL3InputDriver::State::OnJoystickAddedLocked(const SDL_Event& event) {
  const SDL_JoystickID id = event.jdevice.which;
  const char* name = SDL_GetJoystickNameForID(id);
  const bool is_gamepad = SDL_IsGamepad(id);
  REXHID_DEBUG("SDL JoystickAdded: \"{}\", VendorID(0x{:04X}), ProductID(0x{:04X}), mapped({})",
               name ? name : "?", SDL_GetJoystickVendorForID(id), SDL_GetJoystickProductForID(id),
               is_gamepad);
  if (!is_gamepad) {
    REXHID_WARN(
        "SDL JoystickAdded: \"{}\" has no gamepad mapping, so it will not be usable. Add "
        "one to the file named by hid.sdl.mappings_file.",
        name ? name : "?");
  }
}

void SDL3InputDriver::State::OnGamepadAddedLocked(const SDL_Event& event) {
  OpenLocked(event.gdevice.which);
}

// Opens a pad once: SDL or the application can announce the same instance twice, and a second entry
// would outlive the removal. False when the open failed.
bool SDL3InputDriver::State::OpenLocked(SDL_JoystickID instance) {
  if (FindByInstance(instance)) {
    return true;
  }
  SDL_Gamepad* gamepad = SDL_OpenGamepad(instance);
  if (!gamepad) {
    REXHID_WARN("SDL: cannot open gamepad: {}", SDL_GetError());
    return false;
  }
  Controller controller;
  controller.sdl = gamepad;
  controller.id = PadDeviceID{next_id++};
  controller.xinput_slot = GetXInputSlot(gamepad);
  REXHID_INFO("SDL GamepadAdded: \"{}\", instance {}, VendorID(0x{:04X}), ProductID(0x{:04X}), slot {}",
              SDL_GetGamepadName(gamepad), instance, SDL_GetGamepadVendor(gamepad),
              SDL_GetGamepadProduct(gamepad), controller.xinput_slot);
  if (controller.xinput_slot < 0 && SDL_GetGamepadPlayerIndex(gamepad) < 0) {
    i32 free_index = 0;
    while (std::ranges::any_of(controllers, [free_index](const Controller& other) {
      return SDL_GetGamepadPlayerIndex(other.sdl) == free_index;
    })) {
      ++free_index;
    }
    SDL_SetGamepadPlayerIndex(gamepad, free_index);
  }
  // SDL may know where the pad is already and send no event for it until something moves.
  controller.state = ReadLevels(gamepad);
  controller.opening = {controller.state.buttons, controller.state.left_trigger,
                        controller.state.right_trigger};
  controller.opened_ns = SDL_GetTicksNS();
  controller.reported = controller.state.buttons != 0 || controller.state.thumb_lx != 0 ||
                        controller.state.thumb_rx != 0 || SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTY) != 0 ||
                        SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTY) != 0;
  controllers.push_back(controller);
  devices_dirty = true;
  return true;
}

void SDL3InputDriver::State::OnGamepadRemovedLocked(const SDL_Event& event) {
  Controller* controller = FindByInstance(event.gdevice.which);
  if (!controller) {
    REXHID_WARN("SDL GamepadRemoved: ignored, instance {} not in use.", event.gdevice.which);
    return;
  }
  REXHID_INFO("SDL GamepadRemoved: instance {}", event.gdevice.which);
  StopAndClose(controller->sdl);
  controllers.erase(controllers.begin() + (controller - controllers.data()));
  devices_dirty = true;
}

void SDL3InputDriver::State::OnAxisLocked(const SDL_Event& event) {
  if (Controller* controller = FindByInstance(event.gaxis.which)) {
    controller->reported = true;
    SetAxis(controller->state, event.gaxis.axis, event.gaxis.value);
    if (controller->state.left_trigger < kTriggerLetGo) {
      controller->opening.left_trigger = 0;
    }
    if (controller->state.right_trigger < kTriggerLetGo) {
      controller->opening.right_trigger = 0;
    }
  }
}

void SDL3InputDriver::State::OnButtonLocked(const SDL_Event& event) {
  Controller* controller = FindByInstance(event.gbutton.which);
  if (!controller || event.gbutton.button >= kButtonLookup.size()) {
    return;
  }
  const u16 bit = kButtonLookup[event.gbutton.button];
  controller->reported = true;
  if (event.gbutton.down) {
    controller->state.buttons = static_cast<u16>(controller->state.buttons | bit);
    controller->presses = static_cast<u16>(controller->presses | bit);
  } else {
    controller->state.buttons = static_cast<u16>(controller->state.buttons & ~bit);
    controller->opening.buttons = static_cast<u16>(controller->opening.buttons & ~bit);
  }
}

SDL3InputDriver::State::Controller* SDL3InputDriver::State::FindByInstance(
    SDL_JoystickID instance) {
  for (Controller& controller : controllers) {
    if (SDL_GetJoystickID(SDL_GetGamepadJoystick(controller.sdl)) == instance) {
      return &controller;
    }
  }
  return nullptr;
}

SDL3InputDriver::State::Controller* SDL3InputDriver::State::FindByID(PadDeviceID id) {
  for (Controller& controller : controllers) {
    if (controller.id == id) {
      return &controller;
    }
  }
  return nullptr;
}

PadDevice SDL3InputDriver::State::DescribeLocked(const Controller& controller) {
  SDL_Gamepad* sdl = controller.sdl;
  PadDevice device;
  device.id = controller.id;
  const char* name = SDL_GetGamepadName(sdl);
  device.name = name ? name : "";
  device.info.type = ToPadType(SDL_GetGamepadType(sdl));
  device.info.vendor = SDL_GetGamepadVendor(sdl);
  device.info.product = SDL_GetGamepadProduct(sdl);
  device.identity.xinput_slot = controller.xinput_slot;
  device.identity.vendor = device.info.vendor;
  device.identity.product = device.info.product;
  const char* serial = SDL_GetGamepadSerial(sdl);
  device.identity.serial = serial ? serial : "";
  return device;
}

PadCapabilities SDL3InputDriver::State::CapabilitiesLocked(const Controller& controller) {
  SDL_Gamepad* sdl = controller.sdl;
  SDL_Joystick* joystick = SDL_GetGamepadJoystick(sdl);
  u16 flags = 0;
  if (SDL_GetJoystickConnectionState(joystick) == SDL_JOYSTICK_CONNECTION_WIRELESS) {
    flags |= kCapsWireless;
  } else {
    const SDL_PowerState power = SDL_GetJoystickPowerInfo(joystick, nullptr);
    if (power == SDL_POWERSTATE_ON_BATTERY || power == SDL_POWERSTATE_CHARGING ||
        power == SDL_POWERSTATE_CHARGED) {
      flags |= kCapsWireless;
    }
  }
  static constexpr std::array<SDL_GamepadButton, 6> kNavButtons = {
      SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,      SDL_GAMEPAD_BUTTON_DPAD_UP,
      SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
  };
  for (SDL_GamepadButton button : kNavButtons) {
    if (!SDL_GamepadHasButton(sdl, button)) {
      flags |= kCapsNoNavigation;
      break;
    }
  }

  PadCapabilities caps;
  caps.subtype = GamepadSubtype(sdl);
  caps.flags = flags;
  caps.supported.buttons = kSupportedButtons;
  caps.supported.left_trigger = 0xFF;
  caps.supported.right_trigger = 0xFF;
  caps.supported.thumb_lx = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_ly = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_rx = static_cast<i16>(0xFFFFu);
  caps.supported.thumb_ry = static_cast<i16>(0xFFFFu);
  caps.motors.left_motor = 0xFFFF;
  caps.motors.right_motor = 0xFFFF;
  return caps;
}

// Copies what the controllers hold now to where the title's calls read it.
void SDL3InputDriver::State::PublishLocked() {
  const bool relist = std::exchange(devices_dirty, false);
  std::vector<Published> list;
  if (relist) {
    list.reserve(controllers.size());
    for (const Controller& controller : controllers) {
      Published pad;
      pad.device = DescribeLocked(controller);
      pad.caps = CapabilitiesLocked(controller);
      list.push_back(std::move(pad));
    }
  }
  std::lock_guard<std::mutex> guard(published_mutex);
  if (relist) {
    for (Published& pad : list) {
      for (const Published& old : published) {
        if (old.device.id == pad.device.id) {
          pad.presses = old.presses;
          pad.wanted_vibration = old.wanted_vibration;
          pad.vibration_number = old.vibration_number;
          pad.vibration_refused = old.vibration_refused;
        }
      }
    }
    published.swap(list);
  }
  for (Controller& controller : controllers) {
    for (Published& pad : published) {
      if (pad.device.id == controller.id) {
        pad.state = controller.state;
        pad.reads = controller.reads;
        pad.opening = controller.opening;
        pad.presses = static_cast<u16>(pad.presses | std::exchange(controller.presses, u16{0}));
      }
    }
  }
  // After the list, so whoever sees the new revision also finds the pads when it enumerates.
  if (relist) {
    ++revision;
  }
}

void SDL3InputDriver::State::VibrateRequested() {
  std::vector<PadDeviceID> wanted;
  {
    std::lock_guard<std::mutex> guard(published_mutex);
    for (const Published& pad : published) {
      if (pad.wanted_vibration) {
        wanted.push_back(pad.device.id);
      }
    }
  }
  for (const PadDeviceID id : wanted) {
    // SDL's lock is taken first: waiting for it inside the SDL call would send a request that a
    // newer one, a stop perhaps, replaced during the wait.
    const JoystickLock joysticks;
    std::lock_guard<std::mutex> guard(mutex);
    const Controller* controller = FindByID(id);
    if (!controller) {
      continue;
    }
    // Looked up just before the call: one pad's device can hold it while a newer request arrives
    // for another.
    PadVibration vibration;
    u64 number = 0;
    {
      std::lock_guard<std::mutex> published_guard(published_mutex);
      const auto pad = std::ranges::find(published, id,
                                         [](const Published& entry) { return entry.device.id; });
      if (pad == published.end() || !pad->wanted_vibration) {
        continue;
      }
      vibration = *pad->wanted_vibration;
      number = pad->vibration_number;
    }
    const bool motors_off = vibration.left_motor == 0 && vibration.right_motor == 0;
    const bool refused =
        !(motors_off ? StopMotors(controller->sdl)
                     : SDL_RumbleGamepad(controller->sdl, vibration.left_motor,
                                         vibration.right_motor, kRumbleDurationMs));
    std::lock_guard<std::mutex> published_guard(published_mutex);
    for (Published& pad : published) {
      if (pad.device.id != id) {
        continue;
      }
      pad.vibration_refused = refused;
      // A stop that SDL did not take is kept, to be tried at the next turn.
      if (pad.vibration_number == number && !(motors_off && refused)) {
        pad.wanted_vibration.reset();
      }
    }
  }
}

// One turn of the reader: everything that can wait for a device happens here.
void SDL3InputDriver::State::Service(bool read, bool pumped) {
  // On the UI thread's path the clock has run since the turn was asked for.
  const u64 since = busy_since_ns.load();
  const u64 began = since != 0 ? since : SDL_GetTicksNS() + 1;
  busy_since_ns = began;
  VibrateRequested();
  // Any thread may call this: SDL_joystick.h documents it (\threadsafety) and it takes SDL's
  // joystick lock. The events it makes arrive through HandleEvent, which only buffers them.
  // Pads opened later in this turn have not been through this read.
  u64 opened_before = 0;
  {
    std::lock_guard<std::mutex> guard(mutex);
    opened_before = next_id;
  }
  if (read) {
    SDL_UpdateJoysticks();
  }
  // A retry is due: the pads are matched against SDL's list again, which makes the try.
  u64 retry_at = retry_at_ms.load(std::memory_order_relaxed);
  if (retry_at != 0 && SDL_GetTicks() >= retry_at &&
      retry_at_ms.compare_exchange_strong(retry_at, 0)) {
    reconcile_due = true;
  }
  if (running) {
    auto guard = DrainAndLock();
    if (read || pumped) {
      const u64 now = SDL_GetTicksNS();
      for (Controller& controller : controllers) {
        const bool believed = controller.reported || now - controller.opened_ns >= kSettleNs;
        controller.reads += believed && controller.id.value < opened_before ? 1 : 0;
      }
    }
    PublishLocked();
  }
  busy_since_ns = 0;
  stall_told = false;
  const u64 took_ms = (SDL_GetTicksNS() + 1 - began) / 1'000'000;
  if (took_ms >= 1000 && running) {
    REXHID_WARN("SDL: reading the controllers took {} ms", took_ms);
  }
}

// Asks the reader for a turn. When it was free the caller waits a moment for the answer.
void SDL3InputDriver::State::Ask(bool read) {
  u64 ticket = 0;
  bool free = false;
  {
    std::lock_guard<std::mutex> guard(reader_mutex);
    free = served.load() == requested && busy_since_ns.load() == 0;
    ticket = ++requested;
    read_wanted |= read;
  }
  reader_wake.notify_one();
  if (!read || !free) {
    return;
  }
  const u64 until = SDL_GetTicksNS() + kFreshReadWaitNs;
  while (served.load() < ticket && SDL_GetTicksNS() < until) {
    std::this_thread::yield();
  }
}

// Brings the pads up to date before a call reads them, without ever waiting on a device: by the
// driver's reader when SDL's own update is off (on_demand), on the UI thread otherwise.
void SDL3InputDriver::State::Refresh(const std::shared_ptr<State>& self, bool must_run) {
  if (!on_demand) {
    // The input system calls drivers while holding its state mutex. Queue the fallback pump so
    // this call can't wait for a UI thread that is itself reading input.
    if (!running || !events_up) {
      return;
    }
    // Set before the look at pump_queued, so the pump under way cannot end without seeing it.
    if (must_run) {
      pump_again = true;
    }
    if (!pump_queued.exchange(true)) {
      // Timed from here: SDL's own pump on the UI thread also reads the devices, and this turn
      // waits behind one that is stuck.
      busy_since_ns = SDL_GetTicksNS() + 1;
      context->PostToUIThread([self] { self->PumpTurn(); });
    }
    return;
  }
  if (running && gamepad_up &&
      update_gate.TryBegin(SDL_GetTicksNS() + 1, JoystickUpdateGate::kGuestMinGapNs)) {
    Ask(true);
  }
}

void SDL3InputDriver::State::PumpTurn() {
  pump_again = false;
  if (running && events_up) {
    SDL_PumpEvents();
    Service(false, true);
  }
  pump_queued = false;
  // A request for the motors that came during the turn may have nothing else to send it, as from a
  // paused title. One more look covers it; whatever comes from now on asks for a turn of its own.
  if (pump_again.exchange(false) && running && events_up) {
    VibrateRequested();
  }
}

bool SDL3InputDriver::State::Stalled() const {
  const u64 since = busy_since_ns.load();
  return since != 0 && SDL_GetTicksNS() > since + kStalledReadNs;
}

// Reads when asked, and from a slow timer while nobody asks: SDL only notices a new pad inside a
// read, and removal and the rumble expiry need one too while the window has no focus. Slower than
// the 3 s SDL's own loop used with no pad open.
void SDL3InputDriver::State::ReaderMain() {
  std::unique_lock lock(reader_mutex);
  while (true) {
    reader_wake.wait_for(lock, std::chrono::milliseconds(JoystickUpdateGate::kIdleTimerMs),
                         [this] { return stop || requested != served.load(); });
    if (stop) {
      break;
    }
    const u64 ticket = requested;
    const bool asked = ticket != served.load();
    bool read = std::exchange(read_wanted, false);
    lock.unlock();
    if (!asked) {
      read = update_gate.TryBegin(SDL_GetTicksNS() + 1, JoystickUpdateGate::kIdleMaxAgeNs);
    }
    Service(read);
    lock.lock();
    served = ticket;
  }
  lock.unlock();
  // The pads are closed here, not on the UI thread: taking SDL's lock shows that no thread is stuck
  // holding it, and if one is, Shutdown gives up on this thread instead of hanging the quit.
  SDL_LockJoysticks();
  {
    std::lock_guard<std::mutex> guard(mutex);
    for (Controller& controller : controllers) {
      StopAndClose(controller.sdl);
    }
    controllers.clear();
  }
  SDL_UnlockJoysticks();
  lock.lock();
  exited = true;
  if (left_behind) {
    --g_readers_left_behind;
  }
  reader_done.notify_all();
}

// False when the reader did not come back: it is detached, and SDL must be left as it is.
bool SDL3InputDriver::State::StopReader() {
  if (!reader.joinable()) {
    return true;
  }
  bool done = false;
  {
    std::unique_lock lock(reader_mutex);
    stop = true;
    reader_wake.notify_all();
    done = reader_done.wait_for(lock, kReaderExitWait, [this] { return exited; });
    if (!done) {
      left_behind = true;
      ++g_readers_left_behind;
      g_starts_left_behind += gamepad_up ? 1 : 0;
    }
  }
  if (done) {
    reader.join();
  } else {
    reader.detach();
  }
  return done;
}

// Stops the reader for Shutdown and the destructor alike. False when it did not come back: a device
// call has not returned, and closing pads or quitting SDL would wait on the same lock.
bool SDL3InputDriver::State::RetireReader() {
  if (StopReader()) {
    return true;
  }
  REXHID_WARN("SDL: a controller is not answering, leaving SDL's gamepads as they are");
  if (!PinThisModule()) {
    REXHID_ERROR("SDL: cannot keep the input library loaded for the read still under way");
  }
  return false;
}

SDL3InputDriver::SDL3InputDriver() : SettingOwner("hid.sdl") {}

// The reader keeps the state alive, so a driver dropped without Shutdown has to stop it here.
SDL3InputDriver::~SDL3InputDriver() {
  if (state_) {
    state_->running = false;
    state_->RetireReader();
    if (state_->events_up) {
      SDL_RemoveEventWatch(&State::EventWatch, state_.get());
    }
  }
}

std::string_view SDL3InputDriver::GetName() const {
  return "sdl3";
}

Result<void> SDL3InputDriver::Initialize(IDriverContext& context) {
  // Starting SDL would wait, on the UI thread, for the lock that reader holds.
  if (g_readers_left_behind > 0) {
    return Err(ErrorCategory::kPlatform,
               "a controller stopped answering and still holds SDL; try again once it answers");
  }
  REX_TRY_VOID(context.GetSettingsRegistry().Register(*this));

  state_ = std::make_shared<State>();
  state_->context = &context;
  state_->running = true;

  std::filesystem::path mappings = mappings_file.Get();
  const Result<void> ran =
      context.RunOnUIThread([state = state_, mappings = std::move(mappings)]() {
        if (!state->running) {
          return;
        }
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
          REXHID_ERROR("SDL: failed to init events subsystem: {}", SDL_GetError());
          return;
        }
        state->events_up = true;
        state->pending.reserve(64);
        SDL_AddEventWatch(&State::EventWatch, state.get());

        // SDL's event loop reads the joysticks itself, and while any pad is open it wakes the UI
        // thread every millisecond to do it, all session long. Only the guest reads pad state, and
        // it does so once a frame from its own thread, so the driver reads them on demand
        // (RefreshJoysticks) and the UI thread sleeps until a window event. The environment
        // variable SDL_AUTO_UPDATE_JOYSTICKS outranks this call (SDL's rule for hints), so setting
        // it to 1 brings the old behaviour back for a comparison. macOS keeps the UI thread's
        // read: its joystick drivers are serviced by the thread that started SDL.
#if REX_PLATFORM_WIN32 || REX_PLATFORM_LINUX
        SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0");
#endif
        state->on_demand = !SDL_GetHintBoolean(SDL_HINT_AUTO_UPDATE_JOYSTICKS, true);

        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
          REXHID_ERROR("SDL: failed to init gamepad subsystem: {}", SDL_GetError());
          return;
        }
        state->gamepad_up = true;
        // Only now that this driver holds SDL itself: the pads stay initialized throughout.
        for (; g_starts_left_behind > 0; --g_starts_left_behind) {
          SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
          SDL_QuitSubSystem(SDL_INIT_EVENTS);
        }
        // Pads that were there already, in case someone else had started the gamepad layer. No
        // event comes for those, so the retries for a failed open are armed here as well.
        {
          std::lock_guard<std::mutex> guard(state->mutex);
          state->open_retries = kOpenRetries;
        }
        state->reconcile_due = true;
        ++state->revision;

        if (!mappings.empty()) {
          std::filesystem::path path =
              mappings.is_relative()
                  ? rex::detail::ResolveSettingPath(std::filesystem::path("{app.root}")) / mappings
                  : mappings;
          // A resolved setting path uses '/' and the join adds the native separator. The log
          // line and SDL get the native form.
          path.make_preferred();
          // SDL reads file names as UTF-8.
          const std::string file_name = rex::string::PathToUTF8(path);
          std::error_code exists_ec;
          if (!std::filesystem::exists(path, exists_ec)) {
            REXHID_WARN("SDL GameControllerDB: file '{}' does not exist{}.", file_name,
                        exists_ec ? ", " + exists_ec.message() : std::string());
          } else {
            const int count = SDL_AddGamepadMappingsFromFile(file_name.c_str());
            if (count < 0) {
              REXHID_ERROR("SDL GameControllerDB: error loading file '{}': {}.", file_name,
                           SDL_GetError());
            } else {
              REXHID_INFO("SDL GameControllerDB: loaded {} mappings.", count);
            }
          }
        }
        // The pads already there are listed before Initialize returns.
        const bool read = state->on_demand && state->update_gate.TryBegin(
                                                  SDL_GetTicksNS() + 1,
                                                  JoystickUpdateGate::kGuestMinGapNs);
        state->Service(read);
        REXHID_INFO("SDL input driver initialized (joystick reads: {})",
                    state->on_demand ? "on the driver's own thread" : "by SDL's event loop");
      });
  if (!ran) {
    state_->running = false;
    state_.reset();
    context.GetSettingsRegistry().Unregister(*this);
    return ran;
  }
  if (state_->on_demand && state_->gamepad_up) {
    state_->reader = std::thread([state = state_] { state->ReaderMain(); });
  }
  return {};
}

void SDL3InputDriver::Shutdown() {
  if (!state_) {
    return;
  }
  state_->running = false;
  const bool reader_back = state_->RetireReader();
  state_->context->GetSettingsRegistry().Unregister(*this);
  std::shared_ptr<State> state = std::move(state_);
  if (!reader_back) {
    SDL_RemoveEventWatch(&State::EventWatch, state.get());
    return;
  }
  const Result<void> ran = state->context->RunOnUIThread([state]() {
    {
      std::lock_guard<std::mutex> guard(state->mutex);
      for (State::Controller& controller : state->controllers) {
        StopAndClose(controller.sdl);
      }
      state->controllers.clear();
    }
    if (state->gamepad_up) {
      SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
      state->gamepad_up = false;
    }
    if (state->events_up) {
      SDL_RemoveEventWatch(&State::EventWatch, state.get());
      SDL_QuitSubSystem(SDL_INIT_EVENTS);
      state->events_up = false;
    }
  });
  if (!ran) {
    if (state->events_up) {
      SDL_RemoveEventWatch(&State::EventWatch, state.get());
      state->events_up = false;
    }
    REXHID_WARN("SDL input was not stopped, {}", ran.error().message);
  }
}

u64 SDL3InputDriver::GetDeviceRevision() const {
  if (!state_) {
    return 0;
  }
  state_->Refresh(state_);
  return state_->revision.load();
}

void SDL3InputDriver::EnumerateDevices(std::vector<PadDevice>& out) {
  out.clear();
  if (!state_ || !state_->gamepad_up) {
    return;
  }
  state_->Refresh(state_);
  std::lock_guard<std::mutex> guard(state_->published_mutex);
  for (const State::Published& pad : state_->published) {
    out.push_back(pad.device);
  }
}

Result<PadState> SDL3InputDriver::GetDeviceState(PadDeviceID id) {
  const Result<PadSample> sample = ReadDevice(id);
  if (!sample) {
    return std::unexpected(sample.error());
  }
  return sample->state;
}

Result<PadSample> SDL3InputDriver::ReadDevice(PadDeviceID id) {
  if (!state_ || !state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  state_->Refresh(state_);
  const bool stalled = state_->Stalled();
  if (stalled && !state_->stall_told.exchange(true)) {
    REXHID_WARN("SDL: a controller is not answering; the pads read as untouched until it does");
  }
  std::lock_guard<std::mutex> guard(state_->published_mutex);
  for (const State::Published& pad : state_->published) {
    if (pad.device.id == id) {
      // Nothing stays held while the pads cannot be read.
      if (stalled) {
        return PadSample{.available = false};
      }
      return PadSample{
          .state = pad.state, .number = pad.reads, .opening = pad.opening};
    }
  }
  return std::unexpected(NotConnected());
}

u16 SDL3InputDriver::TakeDevicePresses(PadDeviceID id) {
  if (!state_ || !state_->gamepad_up) {
    return 0;
  }
  std::lock_guard<std::mutex> guard(state_->published_mutex);
  for (State::Published& pad : state_->published) {
    if (pad.device.id == id) {
      return std::exchange(pad.presses, u16{0});
    }
  }
  return 0;
}

Result<PadCapabilities> SDL3InputDriver::GetDeviceCapabilities(PadDeviceID id) {
  if (!state_ || !state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  state_->Refresh(state_);
  std::lock_guard<std::mutex> guard(state_->published_mutex);
  for (const State::Published& pad : state_->published) {
    if (pad.device.id == id) {
      return pad.caps;
    }
  }
  return std::unexpected(NotConnected());
}

// The reader hands it to SDL, so a refusal is reported by the call after the one that made it.
Result<void> SDL3InputDriver::SetDeviceVibration(PadDeviceID id, const PadVibration& vibration) {
  if (!state_ || !state_->gamepad_up) {
    return std::unexpected(NotConnected());
  }
  bool found = false;
  bool refused = false;
  {
    std::lock_guard<std::mutex> guard(state_->published_mutex);
    for (State::Published& pad : state_->published) {
      if (pad.device.id == id) {
        pad.wanted_vibration = vibration;
        ++pad.vibration_number;
        refused = pad.vibration_refused;
        found = true;
      }
    }
  }
  if (!found) {
    return std::unexpected(NotConnected());
  }
  if (state_->on_demand) {
    state_->Ask(false);
  } else {
    state_->Refresh(state_, true);
  }
  if (refused) {
    return Err(ErrorCategory::kPlatform, "the pad refused the vibration");
  }
  return {};
}

Result<void> SDL3InputProvider::Connect(IInterfaceFactory&) {
  rex::memory::SetTagName(rex::hid::kHID, "HID");
  return {};
}

namespace {

std::unique_ptr<IDriver> CreateSDL3() {
  return std::make_unique<SDL3InputDriver>();
}

constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kInput, "sdl3", {}, &CreateSDL3}};

}  // namespace

std::span<const DriverRegistration> SDL3InputProvider::GetDrivers() const {
  return kDrivers;
}

}  // namespace rex::hid::sdl3

REX_DECLARE_MODULE(rex::hid::sdl3::SDL3InputProvider)
