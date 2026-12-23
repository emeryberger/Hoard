// -*- C++ -*-
/*
  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Lock and slow-path instrumentation (opt-in: -DHOARD_LOCK_STATS=1).

  Counts, per lock site, acquisitions, contended acquisitions (the first
  try failed) and nanoseconds spent waiting, plus counts of the slow-path
  events that take those locks. Printed to stderr at exit.

  Counters are sharded by thread so that counting does not itself add
  cross-thread cache-line traffic to the paths being measured. The
  measuring lock is a plain test-and-test-and-set spinlock on every
  platform (it needs a try-acquire), so contended timings are those of a
  spinlock, not of os_unfair_lock; acquisition and contention COUNTS do not
  depend on that choice.
*/
#ifndef HOARD_LOCKSTATS_H
#define HOARD_LOCKSTATS_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

#if HOARD_LOCK_STATS
namespace Hoard {
namespace lockstats {

  enum Site {
    PerThreadHeap,   // HoardManager<SmallHeap>::_theLock
    Superblock,      // superblock lock (RedirectFree::free slow path)
    GlobalShard,     // ShardedGlobalHeap shard HoardManager::_theLock
    SuperblockStore, // AlignedSuperblockHeap (each HoardManager's source)
    Mmap,            // AlignedMmap (the one OS-mapping lock)
    BigHeap,         // ThreadHeap<64, LockedHeap<ThresholdSegHeap>>
    HeapManager,     // HoardHeapType HeapManager lock
    NumSites
  };

  enum Event {
    TlabRefill,          // mallocMany batches
    TlabRefillObjects,
    TlabFlush,           // freeMany batches (TLAB overflow)
    TlabFlushObjects,
    RemoteFreeDelayed,   // lock-free delayed push succeeded
    RemoteFreeLocked,    // queue full: superblock + owner lock path
    RemoteFreeRetry,     // owner changed under us, retried
    DelayedDrain,        // drains that found work
    DelayedDrainObjects,
    SuperblockFromGlobal,
    SuperblockFromOS,
    SuperblockToGlobal,
    RemoteFreePush,      // lock-free protocol: object pushed (always)
    RemoteNotify,        // ... and the superblock was queued for its owner
    NotifyProcessed,     // notify-list entries drained by a token holder
    NotifyProcessedObjects,
    NotifyForwarded,     // owner had changed: entry forwarded
    DeferredHelp,        // deferred help found no release since: helped
    LiveObjectsToGlobal, // in-use objects inside superblocks released to global
    LiveSmallObjectsToGlobal, // ... of which in classes < 64 bytes
    SuperblockToGlobalByHelper,
    LiveObjectsToGlobalByHelper,
    NumEvents
  };

  enum { Shards = 64 };

  struct alignas(128) Shard {
    std::atomic<uint64_t> acq[NumSites];
    std::atomic<uint64_t> contended[NumSites];
    std::atomic<uint64_t> waitNs[NumSites];
    std::atomic<uint64_t> tryOk[NumSites];
    std::atomic<uint64_t> tryFail[NumSites];
    std::atomic<uint64_t> events[NumEvents];
  };

  // Zero-initialized storage (constant-initialized: no dynamic init).
  inline Shard g_shards[Shards];

  inline unsigned shardIndex() {
#if defined(_WIN32)
    return (unsigned) GetCurrentThreadId() % Shards;
#else
    // Thread-unique and cheap; mixing spreads aligned pthread_t values.
    auto t = (uintptr_t) pthread_self();
    t ^= t >> 17;
    t *= 0x9E3779B97F4A7C15ULL;
    return (unsigned) (t >> 58) % Shards;
#endif
  }

  inline void count (Event e, uint64_t n = 1) {
    g_shards[shardIndex()].events[e].fetch_add (n, std::memory_order_relaxed);
  }

  inline uint64_t nowNs() {
    return (uint64_t) std::chrono::duration_cast<std::chrono::nanoseconds>
      (std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  inline void report() {
    static const char * siteNames[NumSites] = {
      "per-thread heap", "superblock", "global shard", "superblock store",
      "mmap", "big heap", "heap manager" };
    static const char * eventNames[NumEvents] = {
      "tlab refill batches", "tlab refill objects", "tlab flush batches",
      "tlab flush objects", "remote free: delayed (lock-free)",
      "remote free: locked", "remote free: owner-changed retries",
      "delayed drains", "delayed drained objects", "superblock <- global",
      "superblock <- OS", "superblock -> global",
      "remote free: pushed (lock-free protocol)", "remote free: notified owner",
      "notify entries processed", "notify objects drained",
      "notify entries forwarded",
      "deferred help: no release since, helped",
      "live objects in superblocks -> global",
      "  of which < 64 bytes",
      "superblock -> global (by helper)",
      "live objects -> global (by helper)" };
    uint64_t acq[NumSites] = {}, con[NumSites] = {}, ns[NumSites] = {};
    uint64_t tok[NumSites] = {}, tfail[NumSites] = {};
    uint64_t ev[NumEvents] = {};
    for (auto & s : g_shards) {
      for (int i = 0; i < NumSites; i++) {
        acq[i] += s.acq[i].load(); con[i] += s.contended[i].load();
        ns[i] += s.waitNs[i].load();
        tok[i] += s.tryOk[i].load(); tfail[i] += s.tryFail[i].load();
      }
      for (int i = 0; i < NumEvents; i++) ev[i] += s.events[i].load();
    }
    fprintf (stderr, "\n=== Hoard lock stats ===\n%-18s %14s %12s %8s %12s\n",
             "site", "acquisitions", "contended", "%", "wait ms");
    for (int i = 0; i < NumSites; i++) {
      if (!acq[i]) continue;
      fprintf (stderr, "%-18s %14llu %12llu %7.3f%% %12.2f\n", siteNames[i],
               (unsigned long long) acq[i], (unsigned long long) con[i],
               100.0 * (double) con[i] / (double) acq[i], (double) ns[i] / 1e6);
    }
    for (int i = 0; i < NumSites; i++) {
      if (tok[i] + tfail[i]) {
        fprintf (stderr, "%-18s try_lock ok %llu, failed %llu\n", siteNames[i],
                 (unsigned long long) tok[i], (unsigned long long) tfail[i]);
      }
    }
    fprintf (stderr, "--- events ---\n");
    for (int i = 0; i < NumEvents; i++) {
      if (ev[i]) fprintf (stderr, "%-36s %14llu\n", eventNames[i],
                          (unsigned long long) ev[i]);
    }
  }

  struct Reporter {
    Reporter() { atexit (report); }
  };
  inline Reporter g_reporter;

  /// A TTAS spinlock that records per-site statistics. Same size as a
  /// 4-byte lock word, so superblock headers keep their layout across the
  /// SmallHeap / global-heap views of the same superblock.
  template <int S>
  class CountingLock {
  public:
    CountingLock() : _word (0) {}
    void lock() {
      auto & sh = g_shards[shardIndex()];
      if (_word.exchange (1, std::memory_order_acquire) == 0) {
        sh.acq[S].fetch_add (1, std::memory_order_relaxed);
        return;
      }
      auto t0 = nowNs();
      int spins = 0;
      for (;;) {
        while (_word.load (std::memory_order_relaxed) != 0) {
          if (++spins > 1000) { std::this_thread::yield(); spins = 0; }
        }
        if (_word.exchange (1, std::memory_order_acquire) == 0) break;
      }
      sh.waitNs[S].fetch_add (nowNs() - t0, std::memory_order_relaxed);
      sh.contended[S].fetch_add (1, std::memory_order_relaxed);
      sh.acq[S].fetch_add (1, std::memory_order_relaxed);
    }
    bool try_lock() {
      auto & sh = g_shards[shardIndex()];
      if (_word.load (std::memory_order_relaxed) == 0 &&
          _word.exchange (1, std::memory_order_acquire) == 0) {
        sh.acq[S].fetch_add (1, std::memory_order_relaxed);
        sh.tryOk[S].fetch_add (1, std::memory_order_relaxed);
        return true;
      }
      sh.tryFail[S].fetch_add (1, std::memory_order_relaxed);
      return false;
    }
    void unlock() { _word.store (0, std::memory_order_release); }
  private:
    std::atomic<uint32_t> _word;
  };

} // namespace lockstats
} // namespace Hoard
#endif // HOARD_LOCK_STATS

#if HOARD_LOCK_STATS
#define HOARD_COUNT(e)      ::Hoard::lockstats::count (::Hoard::lockstats::e)
#define HOARD_COUNTN(e, n)  ::Hoard::lockstats::count (::Hoard::lockstats::e, (n))
#else
#define HOARD_COUNT(e)      ((void) 0)
#define HOARD_COUNTN(e, n)  ((void) 0)
#endif

#endif
