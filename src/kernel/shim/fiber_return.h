#pragma once

#include <utility>

#include <rex/types.h>

namespace rex::kernel::detail {

// Tracks how a host fiber switch ended so SwitchToFiber can put the caller's guest state back.
//
// A created fiber normally suspends by calling SwitchToFiber, which saves the caller's guest state
// and restores the target's. A created fiber can instead end its entry and switch straight back to
// the thread's main fiber, or delete itself and stop the thread; in both cases SwitchToFiber
// resumes with the target's guest state still in the thread state and must restore the caller's.
// A returned fiber stays allocated until the guest deletes it; only a deleted one is released.
class FiberSwitchState {
 public:
  struct Completion {
    bool restore_caller = false;
    u32 deleted_fiber = 0;
  };

  // A created fiber's entry is switching back to the main fiber after returning or after a stop.
  // A self-deleting fiber already marked itself deleted; the stop unwinding into its entry point
  // must not add a return mark.
  void MarkEntryReturned(u32 fiber_addr) {
    if (deleted_ == 0) {
      returned_ = fiber_addr;
    }
  }

  // The running created fiber is deleting itself.
  void MarkSelfDeleted(u32 fiber_addr) { deleted_ = fiber_addr; }

  // The host switch came back to the caller's fiber. Clears both marks and reports what is left to
  // do: release a deleted fiber and restore the caller's guest state.
  Completion Complete() {
    const u32 returned = std::exchange(returned_, 0u);
    Completion completion;
    completion.deleted_fiber = std::exchange(deleted_, 0u);
    completion.restore_caller = returned != 0 || completion.deleted_fiber != 0;
    return completion;
  }

 private:
  u32 returned_ = 0;
  u32 deleted_ = 0;
};

}  // namespace rex::kernel::detail
