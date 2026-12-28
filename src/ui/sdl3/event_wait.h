/**
 * @file        ui/sdl3/event_wait.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include <rex/types.h>

namespace rex::ui::sdl3 {

/**
 * The longest the Android event wait sleeps without polling SDL.
 *
 * Android delivers pause, resume, surface loss and destroy through a lifecycle semaphore that
 * SDL only drains from its event pump. A short slice keeps that handling inside a frame, and
 * below the time Android waits for the native side when the window's surface changes.
 */
inline constexpr u32 kAndroidEventPollMs = 10;

/**
 * Wakes the Android event wait from an SDL event watch or WakeUp.
 *
 * Notify may run on any thread. Waiters capture Witness before polling and pass that value to
 * SleepUntil, so a notification that arrives around the poll is never lost.
 */
class EventWake {
 public:
  /** A value that changes on every Notify. */
  [[nodiscard]] u64 Witness() const {
    std::lock_guard lock(mutex_);
    return serial_;
  }

  /**
   * Sleeps until the given time or until the witness no longer equals seen.
   *
   * @return True when the witness moved and the caller should poll again.
   */
  bool SleepUntil(std::chrono::steady_clock::time_point until, u64 seen) {
    std::unique_lock lock(mutex_);
    return cv_.wait_until(lock, until, [&] { return serial_ != seen; });
  }

  void Notify() {
    {
      std::lock_guard lock(mutex_);
      ++serial_;
    }
    cv_.notify_all();
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  u64 serial_ = 0;
};

/**
 * Waits for an SDL event on Android without SDL_WaitEventTimeout.
 *
 * SDL 3.4.20's Android branch of SDL_WaitEventTimeoutNS pumps events on every turn, and a pump
 * pushes a poll sentinel. Pushing any event signals the Android lifecycle semaphore, which ends
 * Android_PumpEvents at once, so an idle wait spins (SDL 3.4.22 no longer wakes for a poll
 * sentinel). This loop polls once and otherwise sleeps on EventWake until an event, a wake-up or
 * the next lifecycle poll.
 *
 * @param timeout_ms The longest wait, in milliseconds.
 * @param now Returns the current time.
 * @param poll Processes queued events and returns true when at least one was delivered.
 * @param sleep_until Sleeps until the given time, returning early when the witness changes.
 * @param witness Returns a value that changes whenever a notification arrives.
 * @return True when an event was delivered before the timeout expired.
 */
template <typename Now, typename Poll, typename Sleep, typename Witness>
bool WaitEventsAndroid(u32 timeout_ms, Now&& now, Poll&& poll, Sleep&& sleep,
                       Witness&& witness) {
  if (timeout_ms == 0) {
    return poll();
  }
  const auto deadline = now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    const auto seen = witness();
    if (poll()) {
      return true;
    }
    const auto at = now();
    if (at >= deadline) {
      return false;
    }
    // A notification that arrived during the poll can belong to an event the poll did not see
    // yet. Poll again instead of sleeping on a wake-up meant for it.
    if (witness() != seen) {
      continue;
    }
    sleep(std::min(deadline, at + std::chrono::milliseconds(kAndroidEventPollMs)), seen);
  }
}

}  // namespace rex::ui::sdl3
