/**
 * @file        tests/unit/base/fiber_stack_guard_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <limits>

#include "base/fiber_stack_guard.h"

namespace {
using rex::platform::detail::ComputeFiberStackLayout;
using rex::platform::detail::FiberPageSizeFrom;
constexpr size_t kMax = std::numeric_limits<size_t>::max();
}  // namespace

REX_TEST_CASE("fiber stack layout: one guard page sits below the rounded stack", "[base][fiber]") {
  const auto layout = ComputeFiberStackLayout(256 * 1024, 4096);
  REQUIRE(layout.valid);
  CHECK(layout.guard_size == 4096);
  CHECK(layout.usable_size == 256 * 1024);
  CHECK(layout.mapping_size == 256 * 1024 + 4096);
}

REX_TEST_CASE("fiber stack layout: small and unaligned sizes round up to whole pages",
              "[base][fiber]") {
  auto layout = ComputeFiberStackLayout(0, 4096);
  REQUIRE(layout.valid);
  CHECK(layout.usable_size == 4096);
  CHECK(layout.mapping_size == 8192);

  layout = ComputeFiberStackLayout(1, 4096);
  REQUIRE(layout.valid);
  CHECK(layout.usable_size == 4096);

  layout = ComputeFiberStackLayout(4096, 4096);
  REQUIRE(layout.valid);
  CHECK(layout.usable_size == 4096);
  CHECK(layout.mapping_size == 8192);

  layout = ComputeFiberStackLayout(4097, 4096);
  REQUIRE(layout.valid);
  CHECK(layout.usable_size == 8192);
  CHECK(layout.mapping_size == 12288);

  layout = ComputeFiberStackLayout(200000, 16384);
  REQUIRE(layout.valid);
  CHECK(layout.usable_size == 13 * 16384);
  CHECK(layout.mapping_size == 14 * 16384);
}

REX_TEST_CASE("fiber stack layout: the device page size is used and the top stays aligned",
              "[base][fiber]") {
  for (const size_t page : {size_t{4096}, size_t{16384}, size_t{65536}}) {
    const auto layout = ComputeFiberStackLayout(256 * 1024, page);
    REQUIRE(layout.valid);
    CHECK(layout.guard_size == page);
    CHECK(layout.usable_size >= 256 * 1024);
    CHECK(layout.mapping_size == layout.usable_size + page);
    CHECK(layout.usable_size % page == 0);
    CHECK(layout.mapping_size % page == 0);
    CHECK(layout.mapping_size % 16 == 0);
  }
}

REX_TEST_CASE("fiber stack layout: a zero or unknown page size is refused", "[base][fiber]") {
  CHECK(FiberPageSizeFrom(-1) == 0);
  CHECK(FiberPageSizeFrom(0) == 0);
  CHECK(FiberPageSizeFrom(4096) == 4096);
  CHECK(FiberPageSizeFrom(16384) == 16384);
  CHECK_FALSE(ComputeFiberStackLayout(256 * 1024, FiberPageSizeFrom(-1)).valid);
  CHECK_FALSE(ComputeFiberStackLayout(kMax, 4096).valid);
  CHECK_FALSE(ComputeFiberStackLayout(kMax - 4096, 4096).valid);
}
