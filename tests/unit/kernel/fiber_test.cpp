/**
 * @file        tests/unit/kernel/fiber_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <cstring>

#include <rex/platform.h>
#include <rex/platform/lock_order.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/types/thread.h>

#include "kernel_fixture.h"
#include "kernel/guest_stack.h"
#include "kernel/title_state.h"

extern "C" void rexshim_ConvertThreadToFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_ConvertFiberToThread(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_CreateFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_DeleteFiber(PPCContext& ctx, rex::u8* base);
extern "C" void rexshim_SwitchToFiber(PPCContext& ctx, rex::u8* base);

using rex::u32;
using rex::u64;
using rex::u8;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

std::atomic<int> g_violations{0};

void CountViolation(rex::platform::LockRank, rex::platform::LockRank) {
  ++g_violations;
}

constexpr PPCRegister PPCContext::* kGPRs[] = {
    &PPCContext::r14, &PPCContext::r15, &PPCContext::r16, &PPCContext::r17, &PPCContext::r18,
    &PPCContext::r19, &PPCContext::r20, &PPCContext::r21, &PPCContext::r22, &PPCContext::r23,
    &PPCContext::r24, &PPCContext::r25, &PPCContext::r26, &PPCContext::r27, &PPCContext::r28,
    &PPCContext::r29, &PPCContext::r30, &PPCContext::r31};

constexpr PPCRegister PPCContext::* kFPRs[] = {
    &PPCContext::f14, &PPCContext::f15, &PPCContext::f16, &PPCContext::f17, &PPCContext::f18,
    &PPCContext::f19, &PPCContext::f20, &PPCContext::f21, &PPCContext::f22, &PPCContext::f23,
    &PPCContext::f24, &PPCContext::f25, &PPCContext::f26, &PPCContext::f27, &PPCContext::f28,
    &PPCContext::f29, &PPCContext::f30, &PPCContext::f31};

constexpr PPCVRegister PPCContext::* kVRs[] = {&PPCContext::v14, &PPCContext::v31, &PPCContext::v64,
                                               &PPCContext::v95, &PPCContext::v127};

u32 g_main_fiber = 0;
std::atomic<u32> g_fiber_kthread{0};

void Fill(PPCContext& ctx, u64 gpr, rex::f64 fpr, u8 vr) {
  for (const auto reg : kGPRs) {
    (ctx.*reg).u64 = gpr;
  }
  for (const auto reg : kFPRs) {
    (ctx.*reg).f64 = fpr;
  }
  for (const auto reg : kVRs) {
    std::memset(&(ctx.*reg), vr, sizeof(PPCVRegister));
  }
}

void FiberBody(PPCContext& ctx, u8* base) {
  g_fiber_kthread = Caller(ctx, base, rex::kernel::GetCurrent()).Load32(ctx.r13.u32 + 0x100);
  Fill(ctx, 0xBAD, -1.0, 0xEE);
  ctx.SetCR(0x12345678);
  ctx.lr = 0x8200BEEF;
  ctx.fpscr.StoreToHost(rex::ppc::kRoundUp);
  ctx.r3.u64 = g_main_fiber;
  rexshim_SwitchToFiber(ctx, base);
}

std::atomic<bool> g_returning_fiber_ran{false};

void ReturningFiberBody(PPCContext& ctx, u8* base) {
  (void)base;
  g_returning_fiber_ran = true;
  // Leave state behind that differs from the caller's in every saved register and in the stack
  // pointers, so only a restore of the caller's guest state passes.
  Fill(ctx, 0xBAD, -1.0, 0xEE);
  ctx.SetCR(0x12345678);
  ctx.lr = 0x8200BEEF;
  ctx.fpscr.StoreToHost(rex::ppc::kRoundUp);
  // Return without switching away: FiberEntryPoint switches back to the main fiber.
}

std::atomic<bool> g_cross_thread_entry_ran{false};
std::atomic<bool> g_cross_thread_returned{false};
std::atomic<bool> g_cross_thread_state_kept{false};

void CrossThreadFiberBody(PPCContext&, u8*) {
  g_cross_thread_entry_ran = true;
}

}  // namespace

REX_TEST_CASE("fibers: a switch away and back keeps the nonvolatile state", "[kernel][fibers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    u8* base = memory->GetVirtualMembase();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    g_main_fiber = ctx.r3.u32;
    CHECKED_ELSE(g_main_fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }

    const u32 body = StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&FiberBody, 0);
    CHECKED_ELSE(body != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 used = memory->GetTitlePages();
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    const u32 fiber = ctx.r3.u32;
    CHECKED_ELSE(fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(memory->GetTitlePages() == used + 16);

    Fill(ctx, 0x1234, 3.25, 0x5A);
    ctx.SetCR(0x89ABCDEF);
    ctx.lr = 0x82001234;
    ctx.fpscr.StoreToHost(rex::ppc::kRoundDown);
    ctx.r3.u64 = fiber;
    rexshim_SwitchToFiber(ctx, base);

    for (const auto reg : kGPRs) {
      CHECK((ctx.*reg).u64 == 0x1234);
    }
    for (const auto reg : kFPRs) {
      CHECK((ctx.*reg).f64 == 3.25);
    }
    for (const auto reg : kVRs) {
      CHECK((ctx.*reg).u64[0] == 0x5A5A5A5A5A5A5A5Aull);
      CHECK((ctx.*reg).u64[1] == 0x5A5A5A5A5A5A5A5Aull);
    }
    CHECK(ctx.GetCR() == 0x89ABCDEF);
    CHECK(ctx.lr == 0x82001234);
    CHECK(ctx.fpscr.LoadFromHost() == rex::ppc::kRoundDown);
    CHECK(g_fiber_kthread == c.Load32(ctx.r13.u32 + 0x100));

    ctx.r3.u64 = fiber;
    rexshim_DeleteFiber(ctx, base);
    CHECK(memory->GetTitlePages() == used);
    rexshim_ConvertFiberToThread(ctx, base);
    ctx.fpscr.StoreToHost(rex::ppc::kRoundNearest);
  });
}

REX_TEST_CASE("fibers: a fiber entry that returns restores the caller's guest state",
              "[kernel][fibers]") {
  g_returning_fiber_ran = false;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    u8* base = memory->GetVirtualMembase();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    const u32 main_fiber = ctx.r3.u32;
    CHECKED_ELSE(main_fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }

    const u32 body = StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(
        &ReturningFiberBody, 0);
    CHECKED_ELSE(body != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 used = memory->GetTitlePages();
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    const u32 fiber = ctx.r3.u32;
    CHECKED_ELSE(fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    CHECK(memory->GetTitlePages() == used + 16);

    auto* pcr = memory->TranslateVirtual<rex::kernel::X_KPCR*>(static_cast<u32>(ctx.r13.u64));
    auto* kthread = memory->TranslateVirtual<rex::kernel::X_KTHREAD*>(
        static_cast<u32>(pcr->prcb_data.current_thread));
    const u32 saved_sp = ctx.r1.u32;
    const u32 saved_stack_alloc_base = static_cast<u32>(kthread->stack_alloc_base);
    const u32 saved_stack_base = static_cast<u32>(kthread->stack_base);
    const u32 saved_stack_limit = static_cast<u32>(kthread->stack_limit);

    Fill(ctx, 0x1234, 3.25, 0x5A);
    ctx.SetCR(0x89ABCDEF);
    ctx.lr = 0x82001234;
    ctx.fpscr.StoreToHost(rex::ppc::kRoundDown);
    ctx.r3.u64 = fiber;
    rexshim_SwitchToFiber(ctx, base);

    CHECK(g_returning_fiber_ran.load());
    for (const auto reg : kGPRs) {
      CHECK((ctx.*reg).u64 == 0x1234);
    }
    for (const auto reg : kFPRs) {
      CHECK((ctx.*reg).f64 == 3.25);
    }
    for (const auto reg : kVRs) {
      CHECK((ctx.*reg).u64[0] == 0x5A5A5A5A5A5A5A5Aull);
      CHECK((ctx.*reg).u64[1] == 0x5A5A5A5A5A5A5A5Aull);
    }
    CHECK(ctx.GetCR() == 0x89ABCDEF);
    CHECK(ctx.lr == 0x82001234);
    CHECK(ctx.r1.u32 == saved_sp);
    CHECK(ctx.fpscr.LoadFromHost() == rex::ppc::kRoundDown);
    CHECK(static_cast<u32>(kthread->fiber_ptr) == main_fiber);
    CHECK(static_cast<u32>(kthread->stack_alloc_base) == saved_stack_alloc_base);
    CHECK(static_cast<u32>(kthread->stack_base) == saved_stack_base);
    CHECK(static_cast<u32>(kthread->stack_limit) == saved_stack_limit);
    CHECK(static_cast<u32>(pcr->stack_base_ptr) == saved_stack_base);
    CHECK(static_cast<u32>(pcr->stack_end_ptr) == saved_stack_limit);

    // The returned fiber stays allocated until the guest deletes it.
    const auto info = c.GetRuntime().GetThreadRegistry().FindFiber(fiber);
    CHECK(info.has_value());
    CHECK(memory->GetTitlePages() == used + 16);
    ctx.r3.u64 = fiber;
    rexshim_DeleteFiber(ctx, base);
    CHECK_FALSE(c.GetRuntime().GetThreadRegistry().FindFiber(fiber).has_value());
    CHECK(memory->GetTitlePages() == used);
    rexshim_ConvertFiberToThread(ctx, base);
  });
}

REX_TEST_CASE("fibers: a fiber cannot be switched to from another host thread",
              "[kernel][fibers]") {
  g_cross_thread_entry_ran = false;
  g_cross_thread_returned = false;
  g_cross_thread_state_kept = false;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    auto* memory = StateOf(c.GetRuntime()).GetAddressSpace();
    u8* base = memory->GetVirtualMembase();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    CHECKED_ELSE(ctx.r3.u32 != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }

    const u32 body = StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(
        &CrossThreadFiberBody, 0);
    CHECKED_ELSE(body != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    const u32 fiber = ctx.r3.u32;
    CHECKED_ELSE(fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }

    const u32 handle = c.Spawn([fiber](Caller& t) {
      PPCContext& worker = t.GetContext();
      auto* worker_memory = StateOf(t.GetRuntime()).GetAddressSpace();
      u8* worker_base = worker_memory->GetVirtualMembase();
      worker.r14.u64 = 0x4242;
      worker.SetCR(0x11223344);
      worker.lr = 0x8200CAFE;
      const u32 sp = worker.r1.u32;
      worker.r3.u64 = fiber;
      rexshim_SwitchToFiber(worker, worker_base);
      g_cross_thread_returned = true;
      auto* pcr =
          worker_memory->TranslateVirtual<rex::kernel::X_KPCR*>(static_cast<u32>(worker.r13.u64));
      auto* kthread = worker_memory->TranslateVirtual<rex::kernel::X_KTHREAD*>(
          static_cast<u32>(pcr->prcb_data.current_thread));
      g_cross_thread_state_kept = worker.r14.u64 == 0x4242 && worker.GetCR() == 0x11223344 &&
                                   worker.lr == 0x8200CAFE && worker.r1.u32 == sp &&
                                   static_cast<u32>(kthread->fiber_ptr) == 0;
    });
    CHECK(handle != 0);
    Join(c, handle);

    // The target never ran and still belongs to this thread, which can delete it.
    CHECK(c.GetRuntime().GetThreadRegistry().FindFiber(fiber).has_value());
    ctx.r3.u64 = fiber;
    rexshim_DeleteFiber(ctx, base);
    CHECK_FALSE(c.GetRuntime().GetThreadRegistry().FindFiber(fiber).has_value());
    rexshim_ConvertFiberToThread(ctx, base);
  });
  CHECK_FALSE(g_cross_thread_entry_ran.load());
  CHECK(g_cross_thread_returned.load());
  CHECK(g_cross_thread_state_kept.load());
}

REX_TEST_CASE("fibers: ResolveGuestStackSize allows 12 KB fiber stacks", "[kernel][fibers]") {
  CHECK(rex::kernel::ResolveGuestStackSize(0x2000, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0x10000, 12 * 1024) == 0x10000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x3001, 0x10000, 12 * 1024) == 0x4000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x2FFF, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x3000, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0x4000, 0x10000, 12 * 1024) == 0x4000);
  CHECK(rex::kernel::ResolveGuestStackSize(1, 0x10000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0x1000, 12 * 1024) == 0x3000);
  CHECK(rex::kernel::ResolveGuestStackSize(0, 0, 12 * 1024) == 0x10000);
}

REX_TEST_CASE("Teardown frees a fiber context in a physical heap without breaking the lock order",
              "[kernel][fibers][lock_order]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  g_violations = 0;
  rex::platform::LockOrderHandler previous = nullptr;
  {
    KernelFixture fixture;
    fixture.RunOnGuestThread([](Caller& c) {
      const u32 context = StateOf(c.GetRuntime())
                              .GetAddressSpace()
                              ->SystemHeapAlloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
      REQUIRE(context != 0);
      c.GetRuntime().GetThreadRegistry().RegisterFiber(
          context, rex::kernel::GuestFiber{nullptr, 0, context, 0, true,
                                           rex::platform::GetCallerSystemThreadID()});
    });
    previous = rex::platform::SetLockOrderHandler(&CountViolation);
  }
  rex::platform::SetLockOrderHandler(previous);
  CHECK(g_violations == 0);
}

#if !REX_PLATFORM_WIN32
// Windows ends the thread inside its own DeleteFiber, so only the other hosts run this.
namespace {

std::atomic<u32> g_self_deleting_fiber{0};
std::atomic<bool> g_delete_returned{false};
std::atomic<bool> g_main_fiber_resumed{false};

void SelfDeletingFiberBody(PPCContext& ctx, u8* base) {
  ctx.r3.u64 = g_self_deleting_fiber;
  rexshim_DeleteFiber(ctx, base);
  g_delete_returned = true;
}

}  // namespace

REX_TEST_CASE("fibers: a fiber that deletes itself ends its thread without freeing its own stack",
              "[kernel][fibers]") {
  g_self_deleting_fiber = 0;
  g_delete_returned = false;
  g_main_fiber_resumed = false;
  KernelFixture fixture;
  fixture.RunUntilGuestThreadEnds([](Caller& c) {
    PPCContext& ctx = c.GetContext();
    u8* base = StateOf(c.GetRuntime()).GetAddressSpace()->GetVirtualMembase();
    ctx.r3.u64 = 0;
    rexshim_ConvertThreadToFiber(ctx, base);
    CHECKED_ELSE(ctx.r3.u32 != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    const u32 body =
        StateOf(c.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&SelfDeletingFiberBody, 0);
    CHECKED_ELSE(body != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    ctx.r3.u64 = 0;
    ctx.r4.u64 = body;
    ctx.r5.u64 = 0;
    rexshim_CreateFiber(ctx, base);
    g_self_deleting_fiber = ctx.r3.u32;
    CHECKED_ELSE(g_self_deleting_fiber != 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    ctx.r3.u64 = g_self_deleting_fiber;
    rexshim_SwitchToFiber(ctx, base);
    // The fiber deleted itself: the thread stops when control comes back to its main fiber.
    g_main_fiber_resumed = true;
  });
  CHECK_FALSE(g_delete_returned);
  CHECK_FALSE(g_main_fiber_resumed);
}
#endif
