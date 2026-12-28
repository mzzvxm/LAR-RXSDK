/**
 * @file        tests/unit/ui/sdl3_android_wait_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <chrono>
#include <optional>

#include "ui/sdl3/event_wait.h"

namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

/**
 * A fake SDL side with a fake clock. Input arrives at a chosen time, fires an event watch and
 * becomes visible to the next poll, as SDL_PushEvent does.
 */
struct FakeSdl {
  TimePoint now{};
  std::optional<TimePoint> arrival;
  bool queued = false;
  bool notify_during_poll = false;
  rex::u64 serial = 0;
  int polls = 0;
  int sleeps = 0;

  TimePoint Now() const { return now; }

  rex::u64 Witness() const { return serial; }

  bool Poll() {
    ++polls;
    if (notify_during_poll) {
      notify_during_poll = false;
      queued = true;
      ++serial;
      return false;
    }
    if (queued && arrival && now >= *arrival) {
      queued = false;
      return true;
    }
    return false;
  }

  void SleepUntil(TimePoint until, rex::u64 seen) {
    ++sleeps;
    if (serial != seen) {
      return;
    }
    if (arrival && !queued) {
      const TimePoint wake = std::min(until, *arrival);
      if (*arrival <= until) {
        now = wake;
        queued = true;
        ++serial;
        return;
      }
      now = wake;
      return;
    }
    now = until;
  }

  bool Wait(rex::u32 timeout_ms) {
    return rex::ui::sdl3::WaitEventsAndroid(timeout_ms, [this] { return Now(); },
                                            [this] { return Poll(); },
                                            [this](TimePoint until, rex::u64 seen) {
                                              SleepUntil(until, seen);
                                            },
                                            [this] { return Witness(); });
  }
};

}  // namespace

REX_TEST_CASE("An idle Android frame waits in slices instead of spinning", "[ui][sdl3][android]") {
  FakeSdl sdl;
  int turns = 0;
  const TimePoint start = sdl.now;
  while (sdl.now < start + std::chrono::seconds(1)) {
    CHECK_FALSE(sdl.Wait(16));
    ++turns;
  }
  // The game's frame wait is 16 ms, so one idle second is a few dozen turns.
  CHECK(turns >= 55);
  CHECK(turns <= 70);
  CHECK(sdl.polls < 250);
  CHECK(sdl.sleeps >= 60);
}

REX_TEST_CASE("An idle Android wait sleeps until its timeout", "[ui][sdl3][android]") {
  FakeSdl sdl;
  CHECK_FALSE(sdl.Wait(1000));
  CHECK(sdl.now - TimePoint{} == std::chrono::milliseconds(1000));
  CHECK(sdl.polls == 101);
  CHECK(sdl.sleeps == 100);
}

REX_TEST_CASE("An Android event ends the wait at once", "[ui][sdl3][android]") {
  FakeSdl sdl;
  sdl.arrival = sdl.now + std::chrono::milliseconds(4);
  CHECK(sdl.Wait(1000));
  CHECK(sdl.now - TimePoint{} == std::chrono::milliseconds(4));
  CHECK(sdl.polls == 2);
  CHECK(sdl.sleeps == 1);
}

REX_TEST_CASE("An Android wake-up during the poll is not lost", "[ui][sdl3][android]") {
  FakeSdl sdl;
  sdl.notify_during_poll = true;
  sdl.arrival = sdl.now;
  CHECK(sdl.Wait(1000));
  CHECK(sdl.now == TimePoint{});
  CHECK(sdl.polls == 2);
  CHECK(sdl.sleeps == 0);
}

REX_TEST_CASE("An Android zero timeout polls once", "[ui][sdl3][android]") {
  FakeSdl sdl;
  CHECK_FALSE(sdl.Wait(0));
  CHECK(sdl.polls == 1);
  CHECK(sdl.sleeps == 0);
  sdl.arrival = sdl.now;
  sdl.queued = true;
  CHECK(sdl.Wait(0));
  CHECK(sdl.polls == 2);
  CHECK(sdl.sleeps == 0);
}

REX_TEST_CASE("An event wake reports and remembers a notification", "[ui][sdl3][android]") {
  rex::ui::sdl3::EventWake wake;
  const rex::u64 seen = wake.Witness();
  CHECK_FALSE(wake.SleepUntil(Clock::now() + std::chrono::milliseconds(1), seen));
  wake.Notify();
  CHECK(wake.SleepUntil(Clock::now() + std::chrono::hours(1), seen));
  CHECK(wake.Witness() != seen);
}
