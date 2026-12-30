#pragma once

#include <atomic>
#include <mutex>
#if defined(__linux__)
#include <cerrno>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace rex::kernel::audio_waits {
struct HostPriority {
  static unsigned Current() {
#if defined(_WIN32)
    return GetCurrentThreadId();
#elif defined(__linux__)
    return static_cast<unsigned>(syscall(SYS_gettid));
#else
    return 0;
#endif
  }
  static bool Raise([[maybe_unused]] unsigned tid, [[maybe_unused]] int& saved) {
#if defined(_WIN32)
    HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, FALSE, tid);
    if (!thread) return false;
    saved = GetThreadPriority(thread);
    const bool changed = saved < THREAD_PRIORITY_HIGHEST &&
                         SetThreadPriority(thread, THREAD_PRIORITY_HIGHEST);
    CloseHandle(thread);
    return changed;
#elif defined(__linux__)
    errno = 0;
    saved = getpriority(PRIO_PROCESS, tid);
    return !errno && saved > -10 && setpriority(PRIO_PROCESS, tid, -10) == 0;
#else
    return false;
#endif
  }
  static void Restore([[maybe_unused]] int saved) {
#if defined(_WIN32)
    if (GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_HIGHEST)
      SetThreadPriority(GetCurrentThread(), saved);
#elif defined(__linux__)
    if (getpriority(PRIO_PROCESS, 0) == -10) setpriority(PRIO_PROCESS, 0, saved);
#endif
  }
};

// Serialise the priority change with the final unlock. No guest call or
// contended guest wait may take place under this mutex.
template <typename Host>
class MixerLock {
 public:
  std::atomic<unsigned> address{};
  bool Matches(unsigned object) const {
    return object && address.load(std::memory_order_relaxed) == object;
  }
  void Acquired(unsigned object, unsigned owner) {
    if (!Matches(object)) return;
    std::lock_guard lock(mutex_);
    owner_ = owner;
    tid_ = Host::Current();
    if (waiter_ == owner) {
      waiter_ = 0;
    } else if (waiter_ && tid_) {
      raised_ = Host::Raise(tid_, saved_);
    }
  }
  void Waiting(unsigned object, unsigned waiter) {
    if (!Matches(object)) return;
    std::lock_guard lock(mutex_);
    // The mixer can arrive between the guest exchange and Acquired, or
    // another thread can win the handoff. Keep lending until the mixer wins.
    waiter_ = waiter;
    if (tid_ && owner_ != waiter && !raised_) raised_ = Host::Raise(tid_, saved_);
  }
  void Leaving(unsigned object, unsigned owner) {
    if (!Matches(object)) return;
    std::lock_guard lock(mutex_);
    if (owner_ != owner) return;
    if (raised_) Host::Restore(saved_);
    raised_ = false;
    owner_ = tid_ = 0;
  }

 private:
  std::mutex mutex_;
  unsigned owner_ = 0, tid_ = 0, waiter_ = 0;
  int saved_ = 0;
  bool raised_ = false;
};
inline MixerLock<HostPriority> mixer_lock;
}  // namespace rex::kernel::audio_waits
