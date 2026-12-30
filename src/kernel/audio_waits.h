#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <rex/logging/log_category.h>
#if defined(__linux__)
#include <sched.h>
#include <sys/resource.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace rex::kernel::audio_waits {
using Clock = std::chrono::steady_clock;
inline std::atomic<unsigned> mixer_entry{};
inline std::atomic<bool> tracing{};
inline thread_local bool worker = false, mixer = false;

struct Sample {
  const char* label = "unobserved";
  unsigned object = 0, owner = 0;
  long long us = 0;
  int cpu = -1, priority = 0;
  unsigned entry = 0, tid = 0;
  long long held_us = 0, cpu_us = 0;
};
inline Sample longest[2];
inline std::mutex guard;
inline unsigned watched = 0;
inline Sample release;

inline void Location([[maybe_unused]] Sample& s) {
#if defined(__linux__)
  s.cpu = sched_getcpu();
  s.priority = getpriority(PRIO_PROCESS, 0);
#elif defined(_WIN32)
  s.cpu = static_cast<int>(GetCurrentProcessorNumber());
  s.priority = GetThreadPriority(GetCurrentThread());
#endif
}

inline void Identify(unsigned entry) {
  if (!worker && mixer_entry.load(std::memory_order_relaxed) == entry && entry) {
    mixer = true;
  }
}

inline long long ThreadTimeUs() {
#if defined(_WIN32)
  FILETIME created{}, exit{}, kernel{}, user{};
  if (GetThreadTimes(GetCurrentThread(), &created, &exit, &kernel, &user)) {
    return ((static_cast<long long>(kernel.dwHighDateTime) << 32) + kernel.dwLowDateTime +
            (static_cast<long long>(user.dwHighDateTime) << 32) + user.dwLowDateTime) / 10;
  }
#elif defined(__linux__)
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
#endif
  return 0;
}
inline thread_local Clock::time_point held_since{};
inline thread_local long long held_cpu{};
inline thread_local unsigned held_address{};
inline void Holding(unsigned address) {
  if (!tracing.load(std::memory_order_relaxed)) return;
  held_since = Clock::now();
  held_cpu = ThreadTimeUs();
  held_address = address;
}

inline std::atomic<unsigned> watch_address{};
inline void Released(unsigned address, unsigned owner, unsigned entry = 0, unsigned tid = 0) {
  if (watch_address.load(std::memory_order_relaxed) != address) return;
  std::lock_guard lock(guard);
  if (watched == address) {
    release = {"unlock", address, owner};
    Location(release);
    release.entry = entry;
    release.tid = tid;
    if (held_address == address) {
      release.held_us =
          std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - held_since).count();
      release.cpu_us = ThreadTimeUs() - held_cpu;
    }
  }
}

class Span {
 public:
  Span(const char* label, unsigned object = 0, unsigned owner = 0)
      : active_((worker || mixer) && tracing.load(std::memory_order_relaxed)),
        sample_{label, object, owner} {
    if (!active_) return;
    start_ = Clock::now();
    if (owner) {
      std::lock_guard lock(guard);
      release = {};
      watched = object;
      watch_address.store(object);
    }
  }
  ~Span() {
    if (!active_) return;
    sample_.us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_).count();
    std::lock_guard lock(guard);
    if (sample_.owner && watched == sample_.object) {
      watch_address.store(0);
      watched = 0;
      if (release.owner == sample_.owner) {
        sample_.cpu = release.cpu;
        sample_.priority = release.priority;
        sample_.entry = release.entry;
        sample_.tid = release.tid;
        sample_.held_us = release.held_us;
        sample_.cpu_us = release.cpu_us;
      }
    }
    auto& slot = longest[mixer ? 1 : 0];
    if (sample_.us > slot.us) slot = sample_;
  }
 private:
  bool active_;
  Sample sample_;
  Clock::time_point start_;
};

inline void Callback(long long credit, long long host) {
  static thread_local Clock::time_point previous{}, window{};
  static thread_local unsigned reports = 0;
  const auto now = Clock::now();
  const auto gap = std::chrono::duration_cast<std::chrono::microseconds>(now - previous).count();
  const bool first = previous == Clock::time_point{};
  previous = now;
  Sample w, m;
  {
    std::lock_guard lock(guard);
    w = longest[0];
    m = longest[1];
    longest[0] = longest[1] = {};
  }
  if (first || gap <= 40000) return;
  if (now >= window) {
    reports = 0;
    window = now + std::chrono::minutes(1);
  }
  if (reports >= 10) return;
  ++reports;
  REXAPU_INFO("audio wait us: gap={} credit={} client_mutex={} worker={} {} obj={:08X} "
              "owner={:08X} unlock_cpu={} priority={} mixer={} {} obj={:08X} owner={:08X} "
              "unlock_cpu={} priority={} owner_entry={:08X} tid={} held={} cpu_us={}", gap, credit, host, w.label, w.us, w.object,
              w.owner, w.cpu, w.priority, m.label, m.us, m.object, m.owner, m.cpu, m.priority,
              m.entry, m.tid, m.held_us, m.cpu_us);
}
}  // namespace rex::kernel::audio_waits
