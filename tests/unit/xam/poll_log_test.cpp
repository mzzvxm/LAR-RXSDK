/**
 * @file        tests/unit/xam/poll_log_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "xam/poll_log.h"

REX_TEST_CASE("XAM: a polled message is logged once and then every ten thousandth", "[xam]") {
  rex::xam::PollLog log;
  int logged = 0;
  for (uint64_t i = 1; i <= 25000; ++i) {
    if (const uint64_t count = log.Next()) {
      CHECK(count == i);
      CHECK((i == 1 || i % rex::xam::PollLog::kEvery == 0));
      ++logged;
    }
  }
  CHECK(logged == 3);
}
