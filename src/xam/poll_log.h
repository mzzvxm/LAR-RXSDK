/**
 * @file        xam/poll_log.h
 * @brief       How often a message the title polls with is written to the log
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <cstdint>

namespace rex::xam {

/**
 * Counts one kind of message and says which of them to log: the first, then every
 * kEvery-th. A title can ask some of them thousands of times a second.
 */
class PollLog {
 public:
  static constexpr uint64_t kEvery = 10000;

  /** Returns how many have arrived, this one included, when this one is to be logged, else 0. */
  uint64_t Next() {
    const uint64_t count = count_.fetch_add(1, std::memory_order_relaxed) + 1;
    return count == 1 || count % kEvery == 0 ? count : 0;
  }

 private:
  std::atomic<uint64_t> count_{0};
};

}  // namespace rex::xam
