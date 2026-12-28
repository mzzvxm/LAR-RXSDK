#pragma once

#include <cstddef>
#include <limits>

namespace rex::platform::detail {

// Returns the usable page size from a sysconf result, or 0 when the page size is unknown. A guessed
// page size could place the first frame inside the guard page on a device with larger pages.
inline size_t FiberPageSizeFrom(long page_size) {
  return page_size > 0 ? static_cast<size_t>(page_size) : 0;
}

// Layout of a fiber stack mapping: one inaccessible guard page at the low end, then the usable
// stack at the high end. The stack grows down from the top, so an overflow reaches the guard page.
struct FiberStackLayout {
  size_t guard_size = 0;
  size_t usable_size = 0;
  size_t mapping_size = 0;
  bool valid = false;
};

// Rounds stack_size up to whole pages and adds one guard page below the stack. A zero stack size
// still gets one usable page. Returns an invalid layout when the page size is zero or the sizes
// overflow.
inline FiberStackLayout ComputeFiberStackLayout(size_t stack_size, size_t page_size) {
  FiberStackLayout layout;
  if (page_size == 0) {
    return layout;
  }
  constexpr size_t kMax = std::numeric_limits<size_t>::max();
  size_t usable = stack_size < page_size ? page_size : stack_size;
  if (usable > kMax - (page_size - 1)) {
    return layout;
  }
  usable = (usable + page_size - 1) / page_size * page_size;
  if (usable > kMax - page_size) {
    return layout;
  }
  layout.guard_size = page_size;
  layout.usable_size = usable;
  layout.mapping_size = usable + page_size;
  layout.valid = true;
  return layout;
}

}  // namespace rex::platform::detail
