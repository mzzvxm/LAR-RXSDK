/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <condition_variable>
#include <forward_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>

#include <rex/assert.h>
#include <rex/platform/thread.h>
#include <rex/platform/timer.h>

#include "base/timer_queue_state.h"

#if REX_PLATFORM_WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace rex::platform {

using WaitItem = TimerQueueWaitItem;

namespace {

#if REX_PLATFORM_WIN32

// Sleeps the queue thread until a due time or Notify(). The standard condition variable can't do
// this here: libc++ waits in whole milliseconds and rounds down, so a wait shorter than 1 ms
// returns at once and a 1 ms timer keeps a processor core busy.
class QueueWait {
 public:
  QueueWait()
      : wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
        timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_ALL_ACCESS)) {
    // Windows before version 1803 has no high-resolution timers.
    if (!timer_) {
      timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    REX_ASSERT(wake_ != nullptr && timer_ != nullptr);
  }

  ~QueueWait() {
    CloseHandle(timer_);
    CloseHandle(wake_);
  }

  QueueWait(const QueueWait&) = delete;
  QueueWait& operator=(const QueueWait&) = delete;

  // A call made while the queue thread is not waiting ends its next wait.
  void Notify() { SetEvent(wake_); }

  void Wait() { WaitForSingleObject(wake_, INFINITE); }

  void WaitUntil(WaitItem::clock::time_point due) {
    const auto remaining = due - WaitItem::clock::now();
    if (remaining <= WaitItem::clock::duration::zero()) {
      return;
    }
    // Negative means relative to now, in 100 ns units.
    LARGE_INTEGER relative;
    relative.QuadPart = -std::chrono::ceil<rex::HundredNanoseconds>(remaining).count();
    if (!SetWaitableTimer(timer_, &relative, 0, nullptr, nullptr, FALSE)) {
      WaitForSingleObject(wake_, 1);
      return;
    }
    const HANDLE handles[] = {wake_, timer_};
    WaitForMultipleObjects(2, handles, FALSE, INFINITE);
  }

 private:
  HANDLE wake_;
  HANDLE timer_;
};

#endif  // REX_PLATFORM_WIN32

}  // namespace

class TimerQueue {
 public:
  using clock = WaitItem::clock;
  static_assert(clock::is_steady);

  TimerQueue() {
    dispatch_thread_ =
        Spawn("rex::platform::TimerQueue",
              [this](const std::stop_token& stop_token) { TimerThreadMain(stop_token); });
  }

  void TimerThreadMain(const std::stop_token& stop_token) {
#if REX_PLATFORM_WIN32
    const std::stop_callback wake_on_stop(stop_token, [this] { wait_.Notify(); });
    // The thread sleeps between ticks, so on a busy system it has to run ahead of the threads that
    // are using the processors or each tick waits for one of their time slices to end.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
    const auto comp = [](const std::shared_ptr<WaitItem>& left,
                         const std::shared_ptr<WaitItem>& right) {
      return left->due_ < right->due_;
    };

    while (!stop_token.stop_requested()) {
      std::vector<std::shared_ptr<WaitItem>> arrived;
#if REX_PLATFORM_WIN32
      bool has_new = false;
      {
        std::lock_guard lock(mutex_);
        has_new = !pending_.empty();
      }
      if (!has_new) {
        if (wait_queue_.empty()) {
          wait_.Wait();
        } else {
          wait_.WaitUntil(wait_queue_.front()->due_);
        }
      }
      {
        std::lock_guard lock(mutex_);
        arrived.swap(pending_);
      }
#else
      {
        std::unique_lock lock(mutex_);
        const auto has_pending = [this] { return !pending_.empty(); };
        if (wait_queue_.empty()) {
          wake_.wait(lock, stop_token, has_pending);
        } else {
          wake_.wait_until(lock, stop_token, wait_queue_.front()->due_, has_pending);
        }
        arrived.swap(pending_);
      }
#endif

      if (!arrived.empty()) {
        std::forward_list<std::shared_ptr<WaitItem>> wait_items(
            std::make_move_iterator(arrived.begin()), std::make_move_iterator(arrived.end()));
        wait_items.sort(comp);
        wait_queue_.merge(wait_items, comp);
      }

      std::forward_list<std::shared_ptr<WaitItem>> rescheduled;
      while (!wait_queue_.empty() && wait_queue_.front()->due_ <= clock::now()) {
        auto wait_item = std::move(wait_queue_.front());
        wait_queue_.pop_front();

        auto state = WaitItem::State::kIdle;
        if (wait_item->state_.compare_exchange_strong(state, WaitItem::State::kInCallback,
                                                      std::memory_order_acq_rel)) {
          REX_ASSERT(wait_item->callback_ != nullptr);
          wait_item->callback_(wait_item->userdata_);

          if (wait_item->interval_ != clock::duration::zero() &&
              wait_item->state_.load(std::memory_order_acquire) !=
                  WaitItem::State::kInCallbackSelfDisarmed) {
            wait_item->due_ += wait_item->interval_;
            wait_item->state_.store(WaitItem::State::kIdle, std::memory_order_release);
            wait_item->state_.notify_all();
            rescheduled.push_front(std::move(wait_item));
          } else {
            wait_item->state_.store(WaitItem::State::kDisarmed, std::memory_order_release);
            wait_item->state_.notify_all();
          }
        } else {
          REX_ASSERT(WaitItem::State::kDisarmed == state);
        }
      }
      rescheduled.sort(comp);
      wait_queue_.merge(rescheduled, comp);
    }
  }

  std::weak_ptr<WaitItem> QueueTimer(std::shared_ptr<WaitItem> wait_item) {
    std::weak_ptr<WaitItem> wait_item_weak = wait_item;
    wait_item->due_ = std::max(clock::now() - wait_item->interval_, wait_item->due_);
    {
      std::lock_guard lock(mutex_);
      pending_.push_back(std::move(wait_item));
    }
#if REX_PLATFORM_WIN32
    wait_.Notify();
#else
    wake_.notify_one();
#endif
    return wait_item_weak;
  }

  std::jthread::id GetDispatchThreadID() const { return dispatch_thread_.get_id(); }

 private:
  std::mutex mutex_;
#if REX_PLATFORM_WIN32
  QueueWait wait_;
#else
  std::condition_variable_any wake_;
#endif
  std::vector<std::shared_ptr<WaitItem>> pending_;
  std::forward_list<std::shared_ptr<WaitItem>> wait_queue_;
  std::jthread dispatch_thread_;
};

namespace {

std::mutex g_timer_queue_mutex;
std::unique_ptr<TimerQueue> g_timer_queue;

TimerQueue& Queue() {
  std::lock_guard lock(g_timer_queue_mutex);
  if (!g_timer_queue) {
    g_timer_queue = std::make_unique<TimerQueue>();
  }
  return *g_timer_queue;
}

}  // namespace

void detail::ShutdownTimerQueue() {
  std::unique_ptr<TimerQueue> queue;
  {
    std::lock_guard lock(g_timer_queue_mutex);
    queue = std::move(g_timer_queue);
  }
}

bool detail::IsTimerQueueRunning() {
  std::lock_guard lock(g_timer_queue_mutex);
  return g_timer_queue != nullptr;
}

void TimerQueueWaitItem::Disarm() {
  State state;

  if (std::this_thread::get_id() == parent_queue_->GetDispatchThreadID()) {
    state = State::kInCallback;
    if (state_.compare_exchange_strong(state, State::kInCallbackSelfDisarmed,
                                       std::memory_order_acq_rel)) {
      return;
    }
  }

  state = State::kIdle;
  // No callback may run after Disarm() returns, since owners free the memory the callbacks use.
  while (!state_.compare_exchange_weak(state, State::kDisarmed, std::memory_order_acq_rel)) {
    if (state == State::kDisarmed) {
      break;
    }
    if (state == State::kInCallback || state == State::kInCallbackSelfDisarmed) {
      state_.wait(state, std::memory_order_acquire);
    }
    state = State::kIdle;
  }
}

std::weak_ptr<WaitItem> QueueTimerOnce(std::function<void(void*)> callback, void* userdata,
                                       WaitItem::clock::time_point due) {
  TimerQueue& queue = Queue();
  return queue.QueueTimer(std::make_shared<WaitItem>(std::move(callback), userdata, &queue, due,
                                                     WaitItem::clock::duration::zero()));
}

std::weak_ptr<WaitItem> QueueTimerRecurring(std::function<void(void*)> callback, void* userdata,
                                            WaitItem::clock::time_point due,
                                            WaitItem::clock::duration interval) {
  TimerQueue& queue = Queue();
  return queue.QueueTimer(
      std::make_shared<WaitItem>(std::move(callback), userdata, &queue, due, interval));
}

}  // namespace rex::platform
