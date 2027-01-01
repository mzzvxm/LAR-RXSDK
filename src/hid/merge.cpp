/**
 * @file        hid/merge.cpp
 * @brief       Merging the pads of every driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "hid/input_internal.h"

namespace rex::hid::detail {

namespace {

constexpr f64 kThumbstickMax = 32767.0;

i16 LargerMagnitude(i16 a, i16 b) {
  return std::abs(static_cast<int>(a)) >= std::abs(static_cast<int>(b)) ? a : b;
}

bool PastDeadzone(i16 axis) {
  return std::abs(static_cast<int>(axis)) >= kThumbDeadzone;
}

// A stick axis this far out is at the end of its travel, and this close again has left it.
constexpr i32 kAxisEnd = 32000;
constexpr i32 kAxisLeftEnd = 24000;
// A change from the first reading that nobody's noise makes.
constexpr i32 kTriggerMoved = 64;

bool StickAtRest(i16 x, i16 y, i32 radius) {
  const i64 dx = x;
  const i64 dy = y;
  const i64 r = radius;
  return dx * dx + dy * dy <= r * r;
}

void ApplyRadial(f64 percentage, i16& axis_x, i16& axis_y) {
  if (percentage <= 0.0 || percentage >= 1.0) {
    return;
  }
  const f64 deadzone = kThumbstickMax * percentage;
  const f64 theta = std::atan2(static_cast<f64>(axis_y), static_cast<f64>(axis_x));
  const f64 cutoff_x = std::cos(theta) * deadzone;
  const f64 cutoff_y = std::sin(theta) * deadzone;
  if (axis_x > -cutoff_x && axis_x < cutoff_x) {
    axis_x = 0;
  }
  if (axis_y > -cutoff_y && axis_y < cutoff_y) {
    axis_y = 0;
  }
}

}  // namespace

bool TouchGate::ApplyAxis(AxisState& axis, i16& value, bool& unlocked) {
  if (axis.live) {
    return false;
  }
  const i32 mag = std::abs(static_cast<i32>(value));
  if (mag >= kAxisEnd) {
    axis.pinned = true;
    value = 0;
    return true;
  }
  if (axis.pinned && mag < kAxisLeftEnd) {
    axis.live = true;
    unlocked = true;
    return false;
  }
  value = 0;
  return true;
}

void TouchGate::ApplyStick(StickState& stick, i16& x, i16& y, i32 radius, bool new_reading,
                           bool& became_held, bool& became_ready) {
  if (stick.ready) {
    return;
  }
  const bool at_rest = StickAtRest(x, y, radius);
  if (at_rest) {
    stick.rest_reads += new_reading ? 1 : 0;
    if (stick.rest_reads >= kStickRestReads) {
      stick.ready = true;
      stick.x.live = true;
      stick.y.live = true;
      if (stick.held_back && !stick.logged_released) {
        stick.logged_released = true;
        became_ready = true;
      }
      return;
    }
  } else {
    stick.rest_reads = 0;
  }
  bool unlocked_x = false;
  bool unlocked_y = false;
  const bool suppressed_x = ApplyAxis(stick.x, x, unlocked_x);
  const bool suppressed_y = ApplyAxis(stick.y, y, unlocked_y);
  if (stick.x.live && stick.y.live) {
    stick.ready = true;
  }
  if (!at_rest && (suppressed_x || suppressed_y) && !stick.held_back) {
    stick.held_back = true;
    became_held = true;
  }
  if ((unlocked_x || unlocked_y) && stick.held_back && !stick.logged_released) {
    stick.logged_released = true;
    became_ready = true;
  }
}

bool TouchGate::ApplyTrigger(bool& held, u8 first, u8& value) {
  if (held && (value < kTriggerThreshold ||
               std::abs(static_cast<i32>(value) - static_cast<i32>(first)) >= kTriggerMoved)) {
    held = false;
  }
  if (!held) {
    return false;
  }
  value = 0;
  return true;
}

TouchGateResult TouchGate::Apply(rex::hid::PadState& state, bool gate_buttons_and_triggers,
                                 std::optional<u64> number,
                                 const std::optional<rex::hid::PadOpening>& opening) {
  TouchGateResult result;
  // Several calls can see one reading of the device, and before the first one there is nothing to
  // count.
  const bool new_reading = !number || (*number != 0 && *number != last_number_);
  last_number_ = number.value_or(0);
  if (gate_buttons_and_triggers) {
    if (!started_) {
      started_ = true;
      first_ = state;
      if (opening) {
        first_.buttons = opening->buttons;
        first_.left_trigger = opening->left_trigger;
        first_.right_trigger = opening->right_trigger;
      }
      held_buttons_ = first_.buttons;
      held_left_ = first_.left_trigger >= kTriggerThreshold;
      held_right_ = first_.right_trigger >= kTriggerThreshold;
    }
    if (opening) {
      // Let go since the open, even between two reads: what is down now is new.
      held_buttons_ = static_cast<u16>(held_buttons_ & opening->buttons);
      held_left_ = held_left_ && opening->left_trigger != 0;
      held_right_ = held_right_ && opening->right_trigger != 0;
    }
    held_buttons_ = static_cast<u16>(held_buttons_ & state.buttons);
    result.buttons_or_triggers_held = held_buttons_ != 0;
    state.buttons = static_cast<u16>(state.buttons & ~held_buttons_);
    result.buttons_or_triggers_held |=
        ApplyTrigger(held_left_, first_.left_trigger, state.left_trigger);
    result.buttons_or_triggers_held |=
        ApplyTrigger(held_right_, first_.right_trigger, state.right_trigger);
  }
  ApplyStick(left_stick_, state.thumb_lx, state.thumb_ly, kLeftStickRestRadius, new_reading,
             result.left_held, result.left_released);
  ApplyStick(right_stick_, state.thumb_rx, state.thumb_ry, kRightStickRestRadius, new_reading,
             result.right_held, result.right_released);
  return result;
}

void MergeInto(rex::hid::PadState& dst, const rex::hid::PadState& src) {
  dst.buttons = static_cast<u16>(dst.buttons | src.buttons);
  dst.left_trigger = std::max(dst.left_trigger, src.left_trigger);
  dst.right_trigger = std::max(dst.right_trigger, src.right_trigger);
  dst.thumb_lx = LargerMagnitude(dst.thumb_lx, src.thumb_lx);
  dst.thumb_ly = LargerMagnitude(dst.thumb_ly, src.thumb_ly);
  dst.thumb_rx = LargerMagnitude(dst.thumb_rx, src.thumb_rx);
  dst.thumb_ry = LargerMagnitude(dst.thumb_ry, src.thumb_ry);
}

bool IsNeutral(const rex::hid::PadState& state) {
  if (state.buttons != 0) {
    return false;
  }
  if (state.left_trigger >= kTriggerThreshold || state.right_trigger >= kTriggerThreshold) {
    return false;
  }
  return !PastDeadzone(state.thumb_lx) && !PastDeadzone(state.thumb_ly) &&
         !PastDeadzone(state.thumb_rx) && !PastDeadzone(state.thumb_ry);
}

void ApplyDeadzones(rex::hid::PadState& state, f64 left, f64 right) {
  ApplyRadial(left, state.thumb_lx, state.thumb_ly);
  ApplyRadial(right, state.thumb_rx, state.thumb_ry);
}

bool IsSamePad(const rex::hid::PadIdentity& a, const rex::hid::PadIdentity& b) {
  if (a.xinput_slot >= 0 && b.xinput_slot >= 0) {
    return a.xinput_slot == b.xinput_slot;
  }
  return !a.serial.empty() && !b.serial.empty() && a.vendor == b.vendor && a.product == b.product &&
         a.serial == b.serial;
}

void ActiveDeviceTracker::Observe(u32 user, const DeviceKey& key, const rex::hid::PadState& state) {
  if (user >= kMaxUsers || IsNeutral(state)) {
    return;
  }
  active_[user] = key;
  has_[user] = true;
}

bool ActiveDeviceTracker::GetActive(u32 user, DeviceKey& out) const {
  if (user >= kMaxUsers || !has_[user]) {
    return false;
  }
  out = active_[user];
  return true;
}

void ActiveDeviceTracker::Forget(const DeviceKey& key) {
  for (u32 user = 0; user < kMaxUsers; ++user) {
    if (has_[user] && active_[user] == key) {
      has_[user] = false;
    }
  }
}

}  // namespace rex::hid::detail
