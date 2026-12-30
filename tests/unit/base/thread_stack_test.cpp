/**
 * @file        tests/unit/base/thread_stack_test.cpp
 * @brief       Windows thread and fiber stacks are reserved, not committed up front
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/platform.h>

#if REX_PLATFORM_WIN32

#include <Windows.h>

#include <rex/platform/sync.h>
#include <rex/platform/thread.h>

namespace {

constexpr size_t kAsked = 16 * 1024 * 1024;

struct Stack {
  size_t reserved = 0;
  size_t committed = 0;
  int deep = 0;
};

// What the calling thread's or fiber's stack sets aside, and how much of that is committed.
Stack Measure() {
  MEMORY_BASIC_INFORMATION here = {};
  Stack out;
  if (VirtualQuery(&here, &here, sizeof(here)) != sizeof(here)) {
    return out;
  }
  const char* const base = static_cast<const char*>(here.AllocationBase);
  const char* at = base;
  MEMORY_BASIC_INFORMATION region = {};
  while (VirtualQuery(at, &region, sizeof(region)) == sizeof(region) &&
         region.AllocationBase == base) {
    out.reserved += region.RegionSize;
    if (region.State == MEM_COMMIT) {
      out.committed += region.RegionSize;
    }
    at += region.RegionSize;
  }
  return out;
}

// Uses about depth x 64 KiB of stack, so the pages past the first are committed on demand.
int Descend(int depth) {
  volatile char page[64 * 1024];
  page[0] = static_cast<char>(depth);
  page[sizeof(page) - 1] = 1;
  return depth == 0 ? page[sizeof(page) - 1] : Descend(depth - 1) + page[sizeof(page) - 1];
}

rex::platform::Fiber* g_return = nullptr;
Stack g_fiber_stack;

void MeasureFiber(void*) {
  g_fiber_stack = Measure();
  g_fiber_stack.deep = Descend(128);
  rex::platform::Fiber::SwitchTo(g_return);
}

}  // namespace

REX_TEST_CASE("A thread's stack size is reserved and committed as it is used", "[base][thread]") {
  rex::platform::Thread::CreationParameters params;
  params.stack_size = kAsked;
  Stack seen;
  auto thread = rex::platform::Thread::Create(params, [&seen] {
    seen = Measure();
    seen.deep = Descend(128);
  });
  REQUIRE(thread != nullptr);
  REQUIRE(rex::platform::Wait(thread.get(), false) == rex::platform::WaitResult::kSuccess);
  CHECK(seen.reserved >= kAsked);
  CHECK(seen.committed < 1024 * 1024);
  CHECK(seen.deep == 129);
}

REX_TEST_CASE("A fiber's stack size is reserved and committed as it is used", "[base][fiber]") {
  g_return = rex::platform::Fiber::ConvertCurrentThread();
  REQUIRE(g_return != nullptr);
  rex::platform::Fiber* fiber = rex::platform::Fiber::Create(kAsked, MeasureFiber, nullptr);
  REQUIRE(fiber != nullptr);
  rex::platform::Fiber::SwitchTo(fiber);
  fiber->Destroy();
  g_return->Destroy();
  CHECK(g_fiber_stack.reserved >= kAsked);
  CHECK(g_fiber_stack.committed < 1024 * 1024);
  CHECK(g_fiber_stack.deep == 129);
}

#endif  // REX_PLATFORM_WIN32
