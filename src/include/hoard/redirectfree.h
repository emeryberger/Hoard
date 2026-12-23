// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

#ifndef HOARD_REDIRECTFREE_H
#define HOARD_REDIRECTFREE_H

#include "heaplayers.h"
#include "../util/lockstats.h"

namespace Hoard {

  /**
   * @class RedirectFree
   * @brief Routes free calls to the Superblock's owner heap.
   * @note  We also lock the heap on calls to malloc.
   */

  template <class Heap,
	    typename SuperblockType_>
  class RedirectFree {
#if HOARD_LOCKFREE_REMOTE && HOARD_EXP_DEFER_HELP
#ifndef HOARD_EXP_DEFER_NOFLUSH
#define HOARD_EXP_DEFER_NOFLUSH 0   // positive control only (remoteprompt)
#endif
    /// Per-thread deferred helps for the lock-free remote-free protocol.
    ///
    /// A freer that wins a superblock's notify flag must make sure the owner
    /// processes it: either a release of the owner's lock re-checks the
    /// notify list after the push, or the freer helps (try_lock). Helping at
    /// once costs a remote lock acquisition on almost every notify when the
    /// owner is busy; but a busy owner's own next release does the work. So
    /// the help is deferred: the freer records the owner's unlock epoch
    /// (bumped under the lock, before the release fence) and, Slots notifies
    /// later, helps only if the epoch has not moved -- if it has, some
    /// release started after our push and its re-check saw it. Entries left
    /// at thread exit are resolved by the destructor. A thread that blocks
    /// forever can hold back at most Slots superblocks' pending frees: O(P)
    /// in total, within Hoard's O(U + P) bound.
    class DeferredHelps {
    public:
      typedef BaseHoardManager<SuperblockType_> * baseHeapType;
      enum { Slots = HOARD_EXP_DEFER_HELP };
      void defer (baseHeapType owner) {
	const auto i = _next;
	_next = (i + 1 == Slots) ? 0 : i + 1;
	resolve (i);
	_owner[i] = owner;
	_epoch[i] = owner->unlockEpoch();
      }
      ~DeferredHelps() {
	for (unsigned int i = 0; i < (HOARD_EXP_DEFER_NOFLUSH ? 0u : (unsigned) Slots); i++) {
	  resolve (i);
	}
      }
    private:
      void resolve (unsigned int i) {
	auto prev = _owner[i];
	if (prev) {
	  _owner[i] = nullptr;
	  if (prev->unlockEpoch() == _epoch[i]) {
	    HOARD_COUNT(DeferredHelp);
	    prev->help();
	  }
	}
      }
      baseHeapType _owner[Slots] = {};
      uint64_t _epoch[Slots] = {};
      unsigned int _next = 0;
    };
    static DeferredHelps & deferred() {
      static thread_local DeferredHelps d;
      return d;
    }
#endif

  public:

    enum { Alignment = Heap::Alignment };

    typedef SuperblockType_ SuperblockType;

    RedirectFree()
    {
    }

    inline void * malloc (size_t sz) {
      void * ptr = _theHeap.malloc (sz);
      assert (getSize(ptr) >= sz);
      assert ((size_t) ptr % Alignment == 0);
      return ptr;
    }

    /// Batch allocation (used by the TLAB to amortize the heap lock).
    inline size_t mallocMany (size_t sz, void ** out, size_t n) {
      return _theHeap.mallocMany (sz, out, n);
    }

    /// Batch free: the counterpart of mallocMany, used by the TLAB to
    /// amortize the heap lock when it overflows its threshold.
    ///
    /// free() below costs TWO lock acquisitions per object (the superblock,
    /// then its owning heap) once the lock-free delayed queue is full. A
    /// thread whose live set outgrows the TLAB pays that on EVERY free --
    /// which is the whole cost of bulk workloads (a 10M-object live set ran
    /// 2.7x slower than mimalloc, all of it here). Refill has been batched
    /// since the mallocMany work above; the return path never was.
    ///
    /// Objects in a TLAB bin are all home-owned when inserted, so in the
    /// common case the whole batch belongs to one heap and one lock covers
    /// it. Ownership can still change while an object sits in the bin (its
    /// superblock can be moved to the global heap), so this does not assume
    /// it: it re-reads the owner under the lock, exactly as free() does, and
    /// only frees objects that still belong to the heap it holds. Holding an
    /// owner's lock is what prevents its superblocks from being moved out
    /// from under us (HoardManager::get/put take that same lock).
    static inline void freeMany (void ** objs, size_t n) {
      typedef BaseHoardManager<SuperblockType> * baseHeapType;

      size_t i = 0;
      while (i < n) {
        auto * s =
          reinterpret_cast<SuperblockType *>(Heap::getSuperblock (objs[i]));
        assert (s->isValidSuperblock());

        auto owner = reinterpret_cast<baseHeapType>(s->getOwner());
        assert (owner != nullptr);

        owner->lock();
        if (reinterpret_cast<baseHeapType>(s->getOwner()) != owner) {
          // Ownership changed as we took the lock. Don't spin here: hand
          // this one object to the single-object protocol, which pins the
          // superblock and is guaranteed to terminate.
          owner->unlock();
          free (objs[i]);
          i++;
          continue;
        }

        // Find the run of objects still owned by this same heap. They cannot
        // move while we hold its lock.
        size_t run = i + 1;
        while (run < n) {
          auto * next =
            reinterpret_cast<SuperblockType *>(Heap::getSuperblock (objs[run]));
          if (reinterpret_cast<baseHeapType>(next->getOwner()) != owner) {
            break;   // different owner: re-lock on the next iteration
          }
          run++;
        }
        // Hand the whole run over at once: the owner hoists the size-class
        // lookup, the stats update and the threshold test out of the loop.
        owner->freeMany (&objs[i], run - i);
        i = run;

        owner->unlock();
      }
    }

    size_t getSize (void * ptr) {
      return Heap::getSize (ptr);
    }

    SuperblockType * getSuperblock (void * ptr) {
      return Heap::getSuperblock (ptr);
    }

    /// Free the given object, obeying the required locking protocol.
    /// Fast path: try lock-free delayed free queue first.
    /// Slow path: fall back to locking protocol if queue is full.
    static inline void free (void * ptr) {
      // Get the superblock header.
      SuperblockType * s = reinterpret_cast<SuperblockType *>(Heap::getSuperblock (ptr));

      assert (s->isValidSuperblock());

#if HOARD_LOCKFREE_REMOTE
      // Lock-free remote-free protocol: never waits (see HoardManager::unlock).
      typedef BaseHoardManager<SuperblockType> * baseHeapType;
      HOARD_COUNT(RemoteFreePush);
      if (!s->pushRemoteFree (ptr)) {
	return;    // already queued: its processor will drain our object
      }
      HOARD_COUNT(RemoteNotify);
      // We own the queued flag: put s on its owner's notify list. A stale
      // owner is fine -- that heap's processor forwards it.
      auto owner = reinterpret_cast<baseHeapType>(s->getOwner());
      assert (owner != nullptr);
      owner->notifyPush (s);
      // Dekker with unlock()'s re-check: either the holder sees our push,
      // or our try_lock sees its release.
      std::atomic_thread_fence (std::memory_order_seq_cst);
#if HOARD_EXP_DEFER_HELP
      // Defer the help to a later notify by this thread (see DeferredHelps).
      deferred().defer (owner);
#elif !HOARD_EXP_NO_HELP   // experiment only: loses progress for idle owners
      owner->help();
#endif
#else

      // Fast path: try lock-free delayed free.
      // The owner thread will drain these during its next malloc.
      // Bounded to 1/4 of superblock capacity to preserve blowup bounds.
      if (s->tryPushDelayedFree(ptr)) {
        HOARD_COUNT(RemoteFreeDelayed);
        return;
      }
      HOARD_COUNT(RemoteFreeLocked);

      // Slow path: queue full, use locking protocol.
      // This is rare - only when many cross-thread frees happen faster
      // than the owner thread can drain them.

      typedef BaseHoardManager<SuperblockType> * baseHeapType;
      baseHeapType owner;

      s->lock();

      // By acquiring the lock on the superblock (above),
      // we prevent it from moving up to a higher heap.
      // This eventually pins it down in one heap,
      // so this loop is guaranteed to terminate.
      // (It should generally take no more than two iterations.)

      for (;;) {
	owner = reinterpret_cast<baseHeapType>(s->getOwner());
	assert (owner != nullptr);
	assert (owner->isValid());
	// Lock the owner. If ownership changed between these two lines,
	// we'll detect it and try again.
	owner->lock();
	if (owner == reinterpret_cast<baseHeapType>(s->getOwner())) {
	  owner->free (ptr);
	  owner->unlock();
	  s->unlock();
	  return;
	}
	owner->unlock();
	HOARD_COUNT(RemoteFreeRetry);

	// Sleep a little.
	HL::Fred::yield();
      }
#endif
    }

  private:

    Heap _theHeap;

  };

}

#endif
