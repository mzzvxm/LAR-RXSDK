/**
 * @file        hid/input_driver.h
 * @brief       Input driver interface
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <optional>
#include <vector>

#include <rex/driver.h>
#include <rex/hid/pad.h>
#include <rex/memory/host.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::hid {

/** The memory tag of input devices, named "HID". */
inline constexpr memory::Tag kHID{6};

/**
 * The buttons and triggers that were down when a pad was opened and have stayed down since. They are
 * levels, not presses. Whatever goes down later, or again, is not in it.
 */
struct PadOpening {
  u16 buttons = 0;
  u8 left_trigger = 0;  /**< The value at the open, 0 once let go. */
  u8 right_trigger = 0; /**< The value at the open, 0 once let go. */
};

/** One reading of a pad, with where it came from. */
struct PadSample {
  PadState state{};
  /**
   * False while the pad is there and cannot be read. The title then gets a neutral pad, and what is
   * known of the pad's sticks and buttons is kept for when it can be read again.
   */
  bool available = true;
  /**
   * Which read of the device the state is. The same number again is the same reading and 0 means
   * the device has not been read yet. Without a number every call is a reading of its own.
   */
  std::optional<u64> number{};
  /** What the pad held when it was opened, for a driver that knows. */
  std::optional<PadOpening> opening{};
};

/**
 * A source of pads that reports devices and their raw state, with the guide button and no deadzone
 * or masking. InputSystem makes one call at a time, from any thread.
 */
class IInputDriver : public IDriver {
 public:
  /** Returns a counter that changes whenever a pad connects or disconnects. */
  virtual u64 GetDeviceRevision() const = 0;

  /**
   * Lists the connected pads.
   *
   * @param out Cleared, then filled.
   */
  virtual void EnumerateDevices(std::vector<PadDevice>& out) = 0;

  /**
   * Reads a pad.
   *
   * @return The raw state, or kNotFound when it disconnected.
   */
  [[nodiscard]] virtual Result<PadState> GetDeviceState(PadDeviceID id) = 0;

  /**
   * Reads a pad and says which reading it is. InputSystem reads through this.
   *
   * @return The reading, or kNotFound when the pad disconnected.
   */
  [[nodiscard]] virtual Result<PadSample> ReadDevice(PadDeviceID id) {
    auto state = GetDeviceState(id);
    if (!state) {
      return std::unexpected(state.error());
    }
    return PadSample{.state = *state};
  }

  /** Returns what a pad has, guide included, or kNotFound. */
  [[nodiscard]] virtual Result<PadCapabilities> GetDeviceCapabilities(PadDeviceID id) = 0;

  /**
   * Sets a pad's motors.
   *
   * @return Ok, or kNotFound.
   */
  [[nodiscard]] virtual Result<void> SetDeviceVibration(PadDeviceID id,
                                                        const PadVibration& vibration) = 0;

  /**
   * Returns the buttons of a pad that went down since the last call, and clears them. A driver that
   * sees a press between two reads reports it here. The default reports none, and InputSystem then
   * finds the presses from the levels GetDeviceState returns.
   *
   * @param id The pad.
   * @return The PadButton bits, 0 when none or the pad is gone.
   */
  [[nodiscard]] virtual u16 TakeDevicePresses(PadDeviceID id) {
    static_cast<void>(id);
    return 0;
  }
};

}  // namespace rex::hid
