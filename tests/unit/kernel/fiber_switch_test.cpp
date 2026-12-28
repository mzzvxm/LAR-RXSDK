/**
 * @file        tests/unit/kernel/fiber_switch_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "kernel/shim/fiber_return.h"

namespace {
using rex::kernel::detail::FiberSwitchState;
}

REX_TEST_CASE("fiber switch: a normal switch leaves nothing to restore", "[kernel][fibers]") {
  FiberSwitchState state;
  const auto completion = state.Complete();
  CHECK_FALSE(completion.restore_caller);
  CHECK(completion.deleted_fiber == 0);
}

REX_TEST_CASE("fiber switch: a returned fiber restores the caller and is not deleted",
              "[kernel][fibers]") {
  FiberSwitchState state;
  state.MarkEntryReturned(0x1000);
  const auto completion = state.Complete();
  CHECK(completion.restore_caller);
  CHECK(completion.deleted_fiber == 0);
  const auto repeated = state.Complete();
  CHECK_FALSE(repeated.restore_caller);
  CHECK(repeated.deleted_fiber == 0);
}

REX_TEST_CASE("fiber switch: a returned fiber that is switched to again asks again",
              "[kernel][fibers]") {
  FiberSwitchState state;
  state.MarkEntryReturned(0x1000);
  CHECK(state.Complete().restore_caller);
  state.MarkEntryReturned(0x1000);
  const auto completion = state.Complete();
  CHECK(completion.restore_caller);
  CHECK(completion.deleted_fiber == 0);
}

REX_TEST_CASE("fiber switch: a self-deleting fiber is deleted and the caller restored",
              "[kernel][fibers]") {
  FiberSwitchState state;
  state.MarkSelfDeleted(0x2000);
  const auto completion = state.Complete();
  CHECK(completion.restore_caller);
  CHECK(completion.deleted_fiber == 0x2000);
  const auto repeated = state.Complete();
  CHECK_FALSE(repeated.restore_caller);
  CHECK(repeated.deleted_fiber == 0);
}

REX_TEST_CASE("fiber switch: the stop unwinding out of a self-deleting fiber adds no return",
              "[kernel][fibers]") {
  FiberSwitchState state;
  state.MarkSelfDeleted(0x2000);
  state.MarkEntryReturned(0x2000);
  const auto completion = state.Complete();
  CHECK(completion.restore_caller);
  CHECK(completion.deleted_fiber == 0x2000);
  CHECK_FALSE(state.Complete().restore_caller);
}
