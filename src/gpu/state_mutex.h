/**
 * @file    gpu/state_mutex.h
 * @brief   The lock of the renderer's state, which the render thread may keep
 *          from one record to the next.
 *
 * On the render thread nearly every record locks it: a draw and the seven or
 * so state changes before it, about 12 % of that thread's time in locking and
 * unlocking what nobody else wants. Between Begin() and End() a BatchLock of
 * the thread that called Begin() leaves the lock taken, and the queue gives it
 * back (Release) as soon as another thread has asked for it.
 *
 * A plain lock (std::lock_guard) of the same thread between Begin() and End()
 * would wait for itself: only code that uses BatchLock, or nothing of this
 * lock, may run there (rq::RunKept, rq::RunDraw).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <atomic>
#include <mutex>

#include <rex/types.h>

namespace bd::gpu {

class StateMutex {
public:
  void lock() {
    if (mutex_.try_lock())
      return;
    wanted_.fetch_add(1, std::memory_order_relaxed);
    mutex_.lock();
    wanted_.fetch_sub(1, std::memory_order_relaxed);
  }
  bool try_lock() { return mutex_.try_lock(); }
  void unlock() { mutex_.unlock(); }

  // The calling thread may keep the lock from here to End().
  void Begin() { keeper_.store(ThisThread(), std::memory_order_relaxed); }
  void End() {
    Release();
    keeper_.store(nullptr, std::memory_order_relaxed);
  }
  // Between two records, the keeper only: gives a kept lock back.
  void Release() {
    if (kept_) {
      kept_ = false;
      mutex_.unlock();
    }
  }
  void ReleaseIfWanted() {
    if (wanted_.load(std::memory_order_relaxed) != 0) [[unlikely]]
      Release();
  }

  // For BatchLock: takes the lock and says whether it stays taken after.
  bool LockKept() {
    // Only the keeper ever reads its own name here, whatever others store.
    if (keeper_.load(std::memory_order_relaxed) != ThisThread()) {
      lock();
      return false;
    }
    if (!kept_) {
      lock();
      kept_ = true;
    }
    return true;
  }

private:
  // A value no other running thread has.
  static const void *ThisThread() {
#if defined(__SWITCH__)
    const void *tls;
    __asm__("mrs %0, tpidrro_el0" : "=r"(tls));
    return tls;
#else
    static thread_local char here;
    return &here;
#endif
  }

  std::mutex mutex_;
  std::atomic<u32> wanted_{0}; // threads waiting for it
  std::atomic<const void *> keeper_{nullptr};
  bool kept_ = false; // the keeper's own
};

class BatchLock {
public:
  explicit BatchLock(StateMutex &mutex)
      : mutex_(mutex), kept_(mutex.LockKept()) {}
  ~BatchLock() {
    if (!kept_)
      mutex_.unlock();
  }
  BatchLock(const BatchLock &) = delete;
  BatchLock &operator=(const BatchLock &) = delete;

private:
  StateMutex &mutex_;
  bool kept_;
};

} // namespace bd::gpu
