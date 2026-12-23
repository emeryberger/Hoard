// -*- C++ -*-
/*
  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  TokenLock: the heap lock used by the lock-free remote-free protocol
  (HOARD_LOCKFREE_REMOTE). Same as the platform lock, plus try_lock():
  remote freers only ever TRY a heap's lock (to help process its notify
  list); only a heap's own users wait for it.
*/
#ifndef HOARD_TOKENLOCK_H
#define HOARD_TOKENLOCK_H

#include <atomic>
#include <cstdint>
#include <thread>

#if defined(__APPLE__)
#include <os/lock.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace Hoard {

#if defined(__APPLE__)

  class TokenLock {
  public:
    TokenLock() : _l (OS_UNFAIR_LOCK_INIT) {}
    void lock()     { os_unfair_lock_lock (&_l); }
    bool try_lock() { return os_unfair_lock_trylock (&_l); }
    void unlock()   { os_unfair_lock_unlock (&_l); }
  private:
    os_unfair_lock _l;
  };

#elif defined(_WIN32)

  class TokenLock {
  public:
    TokenLock() { InitializeSRWLock (&_l); }
    void lock()     { AcquireSRWLockExclusive (&_l); }
    bool try_lock() { return TryAcquireSRWLockExclusive (&_l) != 0; }
    void unlock()   { ReleaseSRWLockExclusive (&_l); }
  private:
    SRWLOCK _l;
  };

#else

  /// Test-and-test-and-set spinlock, yielding after a bounded spin.
  class TokenLock {
  public:
    TokenLock() : _w (0) {}
    void lock() {
      if (_w.exchange (1, std::memory_order_acquire) == 0) {
        return;
      }
      contended();
    }
    bool try_lock() {
      return _w.load (std::memory_order_relaxed) == 0 &&
        _w.exchange (1, std::memory_order_acquire) == 0;
    }
    void unlock() { _w.store (0, std::memory_order_release); }
  private:
    __attribute__((noinline)) void contended() {
      for (;;) {
        int spins = 0;
        while (_w.load (std::memory_order_relaxed) != 0) {
#if defined(__x86_64__) || defined(__i386__)
          __builtin_ia32_pause();
#elif defined(__aarch64__)
          asm volatile ("yield");
#endif
          if (++spins == 1000) {
            std::this_thread::yield();
            spins = 0;
          }
        }
        if (_w.exchange (1, std::memory_order_acquire) == 0) {
          return;
        }
      }
    }
    std::atomic<uint32_t> _w;
  };

#endif

}

#endif
