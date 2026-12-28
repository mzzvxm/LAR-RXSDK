#include <rex/platform.h>
#if REX_PLATFORM_ANDROID

#include <rex/platform/thread.h>

#include <android/log.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

#include "base/fiber_stack_guard.h"

extern "C" void rex_fiber_switch(void** save_stack_pointer, void* load_stack_pointer);
extern "C" void rex_fiber_start();

/** Called by rex_fiber_start when a fiber entry returns. Reports it and stops the process. */
extern "C" [[noreturn]] void rex_fiber_entry_returned() {
  constexpr const char* kMessage = "A fiber entry returned. A fiber must switch away instead.";
  std::fputs(kMessage, stderr);
  std::fputc('\n', stderr);
  __android_log_assert(nullptr, "rexglue", "%s", kMessage);
}

namespace rex::platform {

namespace {
thread_local Fiber* g_current_fiber = nullptr;

// Slots of 8 bytes in the frame rex_fiber_switch pushes. x19 to x30, d8 to d15, FPCR, then padding.
constexpr size_t kFrameSlots = 22;
constexpr size_t kSlotEntry = 0;     // x19
constexpr size_t kSlotArgument = 1;  // x20
constexpr size_t kSlotReturn = 11;   // x30
constexpr size_t kSlotFpcr = 20;

u64 ReadFpcr() {
  u64 value;
  asm volatile("mrs %0, fpcr" : "=r"(value));
  return value;
}

size_t FiberPageSize() {
  return detail::FiberPageSizeFrom(sysconf(_SC_PAGESIZE));
}
}  // namespace

Fiber* Fiber::GetCurrent() {
  return g_current_fiber;
}

Fiber* Fiber::ConvertCurrentThread() {
  auto f = std::make_unique<Fiber>();
  f->is_thread_fiber_ = true;
  g_current_fiber = f.get();
  return f.release();
}

Fiber* Fiber::Create(size_t stack_size, void (*entry)(void*), void* arg) {
  const size_t page_size = FiberPageSize();
  const auto layout = detail::ComputeFiberStackLayout(stack_size, page_size);
  if (!layout.valid) {
    return nullptr;
  }
  // Allocate the owner first so an exception cannot leave the mapping behind.
  auto f = std::make_unique<Fiber>();
  void* base = mmap(nullptr, layout.mapping_size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) {
    return nullptr;
  }
  if (mprotect(base, layout.guard_size, PROT_NONE) != 0) {
    munmap(base, layout.mapping_size);
    return nullptr;
  }
  f->stack_mapping_ = base;
  f->stack_mapping_size_ = layout.mapping_size;
  // The stack grows down from the high end of the mapping; the low page stays inaccessible.
  const uintptr_t top = reinterpret_cast<uintptr_t>(base) + layout.mapping_size;
  auto* frame = reinterpret_cast<u64*>(top - kFrameSlots * sizeof(u64));
  std::memset(frame, 0, kFrameSlots * sizeof(u64));
  frame[kSlotEntry] = reinterpret_cast<u64>(entry);
  frame[kSlotArgument] = reinterpret_cast<u64>(arg);
  frame[kSlotReturn] = reinterpret_cast<u64>(&rex_fiber_start);
  frame[kSlotFpcr] = ReadFpcr();
  f->stack_pointer_ = frame;
  return f.release();
}

void Fiber::SwitchTo(Fiber* target) {
  Fiber* from = g_current_fiber;
  if (target == from) {
    return;
  }
  g_current_fiber = target;
  rex_fiber_switch(&from->stack_pointer_, target->stack_pointer_);
}

void Fiber::Destroy() {
  if (is_thread_fiber_) {
    if (g_current_fiber == this) {
      g_current_fiber = nullptr;
    }
  } else {
    assert(this != g_current_fiber && "Destroy called on the currently running fiber");
    if (stack_mapping_) {
      munmap(stack_mapping_, stack_mapping_size_);
      stack_mapping_ = nullptr;
      stack_mapping_size_ = 0;
    }
  }
  delete this;
}

}  // namespace rex::platform

#endif  // REX_PLATFORM_ANDROID
