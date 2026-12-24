// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

#ifndef HOARD_HOARDMANAGER_H
#define HOARD_HOARDMANAGER_H

#include <cstdlib>
#include <new>
#include <mutex>

#ifndef HOARD_EXP_IDLE_EPOCH
// With lock-free remote frees, a helper may release after draining an
// owner's CURRENT superblock only once the owner has been idle for this
// many helper passes (see drainOwned; measured trade-off in formal/README.md).
#if HOARD_LOCKFREE_REMOTE
#define HOARD_EXP_IDLE_EPOCH 16
#else
#define HOARD_EXP_IDLE_EPOCH 0
#endif
#endif
#if HOARD_EXP_IDLE_EPOCH
#undef HOARD_EXP_OWNER_SKIP
#define HOARD_EXP_OWNER_SKIP 1
#endif
#ifndef HOARD_EXP_OWNER_SKIP
#define HOARD_EXP_OWNER_SKIP 0
#endif
#ifndef HOARD_EXP_NO_DRAIN_THRESHOLD
#define HOARD_EXP_NO_DRAIN_THRESHOLD 0
#endif

// Hoard-specific Heap Layers
#include "statistics.h"
#include "emptyclass.h"
#include "array.h"
#include "manageonesuperblock.h"
#include "basehoardmanager.h"
#include "emptyhoardmanager.h"


#include "heaplayers.h"
#include "utility/cpp23compat.h"
#include "../util/bins256k.h"
#include "../util/lockstats.h"

using namespace HL;

/**
 *
 * @class HoardManager
 * @brief Manages superblocks by emptiness, returning them to the parent heap when empty enough.
 * @author Emery Berger <http://www.emeryberger.com>
 *
 **/

namespace Hoard {

  template <class SourceHeap,
	    class ParentHeap,
	    class SuperblockType_,
	    int EmptinessClasses,
	    class LockType,
	    class thresholdFunctionClass,
	    class HeapType>
  class HoardManager : public BaseHoardManager<SuperblockType_>,
		       public thresholdFunctionClass
  {
  public:

    HoardManager()
      : _magic (MAGIC_NUMBER)
    {}

    virtual ~HoardManager() {}

    typedef SuperblockType_ SuperblockType;

    enum { Alignment = SuperblockType::Header::Alignment };


    MALLOC_FUNCTION INLINE void * malloc (size_t sz)
    {
#if HOARD_LOCKFREE_REMOTE && HOARD_EXP_IDLE_EPOCH
      _ownerOps++;   // under the heap lock (see drainOwned)
#endif
      Check<HoardManager, sanityCheck> check (this);
      const auto binIndex = binType::getSizeClass(sz);
      const auto realSize = binType::getClassSize(binIndex);
      assert (realSize >= sz);

      // Fast path: get from local superblock bins.
      auto ptr = getObject (binIndex, realSize);
      if (HL_EXPECT_FALSE(!ptr)) {
	ptr = slowPathMalloc (realSize);
      }
      assert (SuperHeap::getSize(ptr) >= sz);
      assert ((size_t) ptr % Alignment == 0);
      return ptr;
    }


    /// Allocate up to n objects of size sz, storing them in out.
    /// Returns the number of objects actually allocated. Called with
    /// the heap lock already held (see LockMallocHeap::mallocMany);
    /// batching amortizes that lock acquisition over the whole batch.
    MALLOC_FUNCTION INLINE size_t mallocMany (size_t sz, void ** out, size_t n) {
#if HOARD_LOCKFREE_REMOTE && HOARD_EXP_IDLE_EPOCH
      _ownerOps++;   // under the heap lock (see drainOwned)
#endif
      Check<HoardManager, sanityCheck> check (this);
      const auto binIndex = binType::getSizeClass(sz);
      const auto realSize = binType::getClassSize(binIndex);
      assert (realSize >= sz);
      size_t got = 0;
      while (got < n) {
	// One object through the full single-object protocol (delayed-free
	// drain, superblock switch, and their threshold tests), then the rest
	// of the batch straight from the same current superblock: one bump
	// or freelist sweep and ONE statistics update instead of a call chain,
	// a delayed-queue probe and a stats read-modify-write per object.
	// Equivalent to repeated getObject calls that find no delayed frees
	// (draining is opportunistic, never required).
	auto * ptr = getObject (binIndex, realSize);
	if (HL_EXPECT_TRUE(ptr != nullptr)) {
	  out[got++] = ptr;
	  if (got < n) {
	    const size_t k = _otherBins(binIndex).mallocManyCurrent (out + got, n - got);
	    if (k) {
	      auto& stats = _stats(binIndex);
	      stats.setInUse (stats.getInUse() + k);
	      got += k;
	    }
	  }
	} else {
	  // Grab another superblock; if we can't, return what we have.
	  if (!getAnotherSuperblock (realSize)) {
	    break;
	  }
	}
      }
      return got;
    }

    /// Put a superblock on this heap.
    NO_INLINE void put (SuperblockType * s, size_t sz) {
      TokenGuard l (*this);

      assert (s->getOwner() != this);
      Check<HoardManager, sanityCheck> check (this);

      const auto binIndex = binType::getSizeClass(sz);

      // Check to see whether this superblock puts us over.
      auto& stats = _stats(binIndex);
      auto a = stats.getAllocated() + s->getTotalObjects();
      auto u = stats.getInUse() + (s->getTotalObjects() - s->getObjectsFree());

      if (thresholdFunctionClass::function (u, a, sz)) {
	// We've crossed the threshold function,
	// so we move this superblock up to the parent.
	_ph.put (reinterpret_cast<typename ParentHeap::SuperblockType *>(s), sz);
      } else {
	unlocked_put (s, sz);
      }
    }


    /// Get an empty (or nearly-empty) superblock.
    NO_INLINE SuperblockType * get (size_t sz, HeapType * dest) {
      TokenGuard l (*this);
      Check<HoardManager, sanityCheck> check (this);
      const auto binIndex = binType::getSizeClass (sz);
      auto * s = _otherBins(binIndex).get();
      if (s) {
	assert (s->isValidSuperblock());

	// Reconcile pending cross-thread delayed frees while we still
	// hold this (owning) heap's lock, and BEFORE computing the
	// statistics delta below, so the in-use count we subtract
	// reflects the drained objects.
	s->drainDelayedFrees();

	// Update the statistics, removing objects in use and allocated for s.
	decStatsSuperblock (s, binIndex);
	s->setOwner (dest);
      }
      // printf ("getting sb %x (size %d) on %x\n", (void *) s, sz, (void *) this);
      return s;
    }

    /// Return one object to its superblock and update stats.
    INLINE void free (void * ptr) {
      Check<HoardManager, sanityCheck> check (this);

      // Get the corresponding superblock.
      SuperblockType * s = SuperHeap::getSuperblock (ptr);
 
      assert (s->getOwner() == this);

      // Find out which bin it belongs to.
      // Note that we assume that all pointers have been correctly
      // normalized at this point.
      assert (s->normalize (ptr) == ptr);

      auto sz = s->getObjectSize ();
      auto binIndex = (int) binType::getSizeClass (sz);

      // Free the object.
      _otherBins(binIndex).free (ptr);


      // Update statistics.
      auto& stats = _stats(binIndex);
      auto u = stats.getInUse();
      auto a = stats.getAllocated();
      u--;
      stats.setInUse (u);

      // Free up superblocks if we've crossed the emptiness threshold.
      // This is rare - mark it as unlikely to help the fast path.
      if (HL_EXPECT_FALSE(thresholdFunctionClass::function (u, a, sz))) {
	slowPathFree (binIndex);
      }
    }

    /// Batch free: the counterpart of mallocMany, called with the heap lock
    /// already held (see RedirectFree::freeMany).
    ///
    /// The batch comes from a single TLAB bin, so every object has the SAME
    /// size class and this heap owns all of them. That lets the whole
    /// per-object preamble hoist out of the loop: the size-class lookup (which
    /// costs a superblock header load), the statistics read-modify-write, and
    /// the emptiness-threshold test each happen ONCE for the batch rather than
    /// once per object.
    ///
    /// Objects are also grouped into runs from the same superblock. The TLAB
    /// bin is LIFO and bulk frees arrive in allocation order, so runs are long
    /// in practice, and each run does the emptiness-class bookkeeping once
    /// (see EmptyClass::freeRun) instead of reading the superblock's fullness
    /// twice per object.
    INLINE void freeMany (void ** objs, size_t n) override {
#if HOARD_LOCKFREE_REMOTE && HOARD_EXP_IDLE_EPOCH
      _ownerOps++;   // under the heap lock (see drainOwned)
#endif
      if (n == 0) {
	return;
      }
      Check<HoardManager, sanityCheck> check (this);

      // Every object in the batch shares a size class: read it once.
      SuperblockType * first = SuperHeap::getSuperblock (objs[0]);
      assert (first->getOwner() == this);
      auto sz = first->getObjectSize ();
      auto binIndex = (int) binType::getSizeClass (sz);

      size_t i = 0;
      while (i < n) {
	SuperblockType * s = SuperHeap::getSuperblock (objs[i]);
	assert (s->getOwner() == this);
	assert (s->getObjectSize() == sz);

	// Collect the run of objects that belong to this same superblock.
	size_t run = i + 1;
	while (run < n && SuperHeap::getSuperblock (objs[run]) == s) {
	  run++;
	}
	_otherBins(binIndex).freeRun (s, &objs[i], run - i);
	i = run;
      }

      // Statistics: one update for the whole batch.
      auto& stats = _stats(binIndex);
      auto u = stats.getInUse();
      auto a = stats.getAllocated();
      assert (u >= n);
      u -= (unsigned int) n;
      stats.setInUse (u);

      // And one emptiness-threshold test. A batch can drop u by up to 64
      // objects at once, more than one released superblock may make up
      // for; slowPathFree loops until the heap is back above the threshold.
      if (HL_EXPECT_FALSE(thresholdFunctionClass::function (u, a, sz))) {
	slowPathFree (binIndex);
      }
    }

    /// Size-class index (bin) of a request size, and the number of bins.
    static int sizeClassOf (size_t sz) { return binType::getSizeClass (sz); }
    enum { NumSizeClasses = HL::bins<typename SuperblockType_::Header,
				     sizeof(SuperblockType_)>::NUM_BINS };

    /// Diagnostic hook (white-box tests, formal-model conformance): the
    /// in-use and allocated object counts this heap records for sz's class.
    void getStats (size_t sz, unsigned int & inUse, unsigned int & allocated) {
      const auto binIndex = binType::getSizeClass (sz);
      inUse = _stats(binIndex).getInUse();
      allocated = _stats(binIndex).getAllocated();
    }

    INLINE void lock() {
#if HOARD_LOCKFREE_REMOTE && HOARD_EXP_WAITER_SKIP
      // Announce a waiter so a releasing helper does not keep re-taking the
      // lock to process a notify list we will process ourselves on unlock.
      if (HL_EXPECT_FALSE(!_theLock.try_lock())) {
	_waiters.fetch_add (1, std::memory_order_relaxed);
	_theLock.lock();
	_waiters.fetch_sub (1, std::memory_order_relaxed);
      }
#else
      _theLock.lock();
#endif
    }

#if !HOARD_LOCKFREE_REMOTE
    INLINE void unlock() {
      _theLock.unlock();
    }
#else
    // ===== Lock-free remote-free protocol (formal/tla/HoardDelegation.tla) =====
    //
    // A remote free never waits for a lock. It pushes the object on its
    // superblock's lock-free list; the freer that flips the superblock's
    // notify flag 0 -> 1 pushes the superblock on its owner heap's notify
    // list and then HELPS: try_lock the owner, and if that succeeds,
    // process the list and release. If the try fails, the current holder
    // is guaranteed to process it, because every release goes through
    // unlock() below, which processes the list, releases, and re-checks it
    // (closing the window between a failed try_lock and the holder's last
    // look). So pending remote frees are reclaimed promptly whether or not
    // the owner ever allocates again -- the property the reverted unbounded
    // queue (d738f62) lacked, and the reason the bounded queue had a cap.
    //
    // Only a heap's own users ever WAIT for its lock; remote freers only try.

    INLINE bool try_lock() override {
      return _theLock.try_lock();
    }

    INLINE void unlock() override {
      unlockImpl (false);
    }

    void unlockAsHelper() override {
      unlockImpl (true);
    }

    /// helper: the releasing thread is a remote helper, not this heap's own
    /// thread, so the owner may be idle (see drainOwned).
    INLINE void unlockImpl (bool helper) {
      for (;;) {
#if HOARD_EXP_DEFER_HELP
	_unlockEpoch.store (_unlockEpoch.load (std::memory_order_relaxed) + 1,
			    std::memory_order_relaxed);
#endif
	BaseHoardManager<SuperblockType_> * fwd[MaxForward];
	int nf = 0;
	if (HL_EXPECT_FALSE(_notifyHead.load (std::memory_order_relaxed) != nullptr)) {
	  processNotify (fwd, nf, helper);
	}
	_theLock.unlock();
	// Help the heaps we forwarded entries to, now that we hold no token
	// of our own that they could be waiting for.
	for (int i = 0; i < nf; i++) {
	  fwd[i]->help();
	}
	// Re-check: a freer may have pushed after our last look and failed
	// its try_lock against us. (Dekker with the fence in RedirectFree.)
	std::atomic_thread_fence (std::memory_order_seq_cst);
	if (HL_EXPECT_TRUE(_notifyHead.load (std::memory_order_relaxed) == nullptr)) {
	  return;
	}
#if HOARD_EXP_WAITER_SKIP
	// A registered waiter will take the lock after our release and run
	// this procedure itself (its acquire synchronizes with our release,
	// so it sees at least the entries we just saw).
	if (_waiters.load (std::memory_order_relaxed) != 0) {
	  return;
	}
#endif
	if (!_theLock.try_lock()) {
	  return;   // the new holder will process it
	}
      }
    }

    uint64_t unlockEpoch() const override {
#if HOARD_EXP_DEFER_HELP
      return _unlockEpoch.load (std::memory_order_relaxed);
#else
      return 0;
#endif
    }

    /// Push s (already flagged) on this heap's notify list. Lock-free.
    void notifyPush (SuperblockType_ * s) override {
      auto * head = _notifyHead.load (std::memory_order_relaxed);
      do {
	s->setNotifyNext (head);
      } while (!_notifyHead.compare_exchange_weak (head, s,
						   std::memory_order_seq_cst,
						   std::memory_order_relaxed));
    }
#endif

  private:

#if HOARD_LOCKFREE_REMOTE
    enum { MaxForward = 8 };


    // Shares a line with _theLock on purpose: the owner reads it on every
    // unlock. Moving it to its own line cost 25% on prodcons (measured).
    std::atomic<SuperblockType_ *> _notifyHead { nullptr };
#if HOARD_LOCK_STATS
    bool _releasingAsHelper = false;   // diagnostics only
#endif
#if HOARD_EXP_DEFER_HELP
    std::atomic<uint64_t> _unlockEpoch { 0 };
#endif
#if HOARD_EXP_WAITER_SKIP
    std::atomic<uint32_t> _waiters { 0 };
#endif

#if HOARD_EXP_IDLE_EPOCH
    /// Owner operations (protected by the heap lock) and the count the last
    /// helper pass saw: unchanged means the owner has been idle since.
    unsigned int _ownerOps = 0;
    unsigned int _seenOps = ~0u;
    unsigned int _idlePasses = 0;
#endif

    /// Holding the token: drain every superblock on the notify list that we
    /// own; forward the rest to their current owners (recorded in fwd, to
    /// be helped after we release).
    NO_INLINE void processNotify (BaseHoardManager<SuperblockType_> ** fwd, int & nf,
				  bool helper) {
      auto * s = _notifyHead.exchange (nullptr, std::memory_order_seq_cst);
      while (s) {
	// Read the link first: once s is cleared or forwarded, it can be
	// re-queued and the link overwritten.
	auto * next = s->getNotifyNext();
	auto * o = reinterpret_cast<BaseHoardManager<SuperblockType_> *>(s->getOwner());
	if (o == this) {
	  // Ownership cannot leave this heap while we hold its token.
	  s->clearNotify();
	  drainOwned (s, helper);
	  HOARD_COUNT(NotifyProcessed);
	} else {
	  // Moved since it was queued: send it on. Its flag stays set, so it
	  // is on exactly one list at a time.
	  int i = 0;
	  while (i < nf && fwd[i] != o) { i++; }
	  if (i == nf) {
	    if (nf == MaxForward) {
	      // Too many distinct targets to help afterwards: keep the rest
	      // on our own list; unlock()'s re-check picks them up.
	      while (s) {
		next = s->getNotifyNext();
		notifyPush (s);
		s = next;
	      }
	      return;
	    }
	    fwd[nf++] = o;
	  }
	  o->notifyPush (s);
	  HOARD_COUNT(NotifyForwarded);
	}
	s = next;
      }
    }

#ifndef HOARD_LF_PROVEN_BOUND
#define HOARD_LF_PROVEN_BOUND 1
#endif
    void drainOwned (SuperblockType_ * s, bool helper) {
      const auto binIndex = binType::getSizeClass (s->getObjectSize());
      auto n = _otherBins(binIndex).drainSuperblock (s);
      if (n) {
	HOARD_COUNTN(NotifyProcessedObjects, n);
	auto& stats = _stats(binIndex);
	stats.setInUse (stats.getInUse() - n);
	// A drain lowers u exactly as a free does.
	const auto sz = binType::getClassSize (binIndex);
	// When the heap's own thread drains, it is active and about to reuse
	// these objects; releasing superblocks now only bounces them through
	// the global heap and back (HOARD_EXP_OWNER_SKIP). A remote helper's
	// drain must test: the owner may be idle, and this is what returns its
	// memory.
	bool test = helper || !HOARD_EXP_OWNER_SKIP;
#if HOARD_EXP_IDLE_EPOCH
	// Owner-idle detection: the owner is idle if it performed no
	// operation since the previous HOARD_EXP_IDLE_EPOCH helper passes.
	bool ownerIdle = false;
	if (helper) {
	  if (_ownerOps != _seenOps) {
	    _seenOps = _ownerOps;
	    _idlePasses = 0;
	  } else if (_idlePasses < HOARD_EXP_IDLE_EPOCH) {
	    _idlePasses++;
	  }
	  ownerIdle = (_idlePasses >= HOARD_EXP_IDLE_EPOCH);
	}
#else
	const bool ownerIdle = helper;
#endif
#if HOARD_LF_PROVEN_BOUND
	// The bound-preserving rule (formal/lean/HoardFormal/HeapBound.lean):
	// the only decrement that may skip the threshold test is a drain into
	// the heap's CURRENT superblock (the proof's drainCur step). Every
	// other drain is tested, by owner and helper alike. Skipping is
	// permitted, never required, so for the current superblock we choose:
	// the owner skips (it is about to allocate from it; releasing would
	// ping-pong), and a helper tests only once the owner looks idle. An
	// idle or exited owner never tests again, so never testing there
	// tripled mstress's peak; always testing released busy owners'
	// current superblocks and brought passive false sharing back.
	test = !_otherBins(binIndex).isCurrent (s) || ownerIdle;
#elif HOARD_EXP_IDLE_EPOCH
	// Unproven experiment: helpers release only for idle owners, the
	// owner never tests.
	test = ownerIdle;
#endif
	if (!HOARD_EXP_NO_DRAIN_THRESHOLD && test &&
	    thresholdFunctionClass::function (stats.getInUse(),
					      stats.getAllocated(), sz)) {
#if HOARD_LOCK_STATS
	  _releasingAsHelper = helper;
#endif
	  slowPathFree (binIndex);
#if HOARD_LOCK_STATS
	  _releasingAsHelper = false;
#endif
	}
      }
    }

    /// lock_guard that releases through unlock() (processing the list).
    struct TokenGuard {
      HoardManager & h;
      explicit TokenGuard (HoardManager & h_) : h (h_) { h.lock(); }
      ~TokenGuard() { h.unlock(); }
    };
#else
    struct TokenGuard {
      std::lock_guard<LockType> g;
      explicit TokenGuard (HoardManager & h) : g (h._theLock) {}
    };
#endif

    typedef BaseHoardManager<SuperblockType_> SuperHeap;

    enum { SuperblockSize = sizeof(SuperblockType_) };

    /// Ensure that the superblock size is a power of two.
    static_assert((SuperblockSize & (SuperblockSize-1)) == 0,
		  "Superblock size must be a power of two.");

    enum { MAGIC_NUMBER = 0xfeeddadd };

    /// A magic number used for debugging.
    const unsigned long _magic;

    inline int isValid() const {
      return (_magic == MAGIC_NUMBER);
    }

    static_assert(sizeof(typename SuperblockType::Header) % sizeof(double) == 0,
		  "Header size must be a multiple of the size of a double.");


    /// The type of the bin manager.
    typedef HL::bins<typename SuperblockType::Header, SuperblockSize> binType;

    /// How many bins do we need to maintain?
    enum { NumBins = binType::NUM_BINS };

    /// The emptiness threshold has been crossed: give superblocks to the
    /// parent heap until it no longer is.
    ///
    /// This is what makes Hoard's per-heap invariant hold after EVERY
    /// operation (7a <= 8u + 7K; formal/lean/HoardFormal/HeapBound.lean). It
    /// must loop: a single release is not enough after a batch free
    /// (freeMany drops u by up to 64), after a delayed-queue drain, or when
    /// the superblock given away is the nearly-full current one. The loop
    /// terminates: each iteration removes a superblock, and an empty heap
    /// (a == 0) is never below the threshold.
    NO_INLINE void slowPathFree (int binIndex) {
      Check<HoardManager, sanityCheck> check (this);
      const auto sz = binType::getClassSize (binIndex);
      for (;;) {
	auto& stats = _stats(binIndex);
	if (!thresholdFunctionClass::function (stats.getInUse(),
					       stats.getAllocated(), sz)) {
	  return;
	}
	SuperblockType * sb = _otherBins(binIndex).getForRelease ();
	// Crossing the threshold implies a > 0, so there is always one.
	assert (sb);
	if (!sb) {
	  return;
	}
#if HOARD_LOCK_STATS
	// Live = neither free nor a pending remote free (the transfer drains
	// those). Approximate: TLAB-cached objects still count as live.
	const auto liveNow = sb->getTotalObjects() - sb->getObjectsFree()
	  - std::min<unsigned int> (sb->pendingRemoteFrees(),
				    sb->getTotalObjects() - sb->getObjectsFree());
	HOARD_COUNTN(LiveObjectsToGlobal, liveNow);
	if (sb->getObjectSize() < 64) {   // objects that can share a cache line
	  HOARD_COUNTN(LiveSmallObjectsToGlobal, liveNow);
	}
#endif
#if HOARD_LOCK_STATS && HOARD_LOCKFREE_REMOTE
	if (_releasingAsHelper) {
	  HOARD_COUNT(SuperblockToGlobalByHelper);
	  HOARD_COUNTN(LiveObjectsToGlobalByHelper, liveNow);
	}
#endif
	decStatsSuperblock (sb, binIndex);
	HOARD_COUNT(SuperblockToGlobal);
	// Give it to the 'parent heap.'
	///////// NOTE: We change the superblock type here!
	///////// THIS HAD BETTER BE SAFE!
	_ph.put (reinterpret_cast<typename ParentHeap::SuperblockType *>(sb), sz);
	assert (sb->isValidSuperblock());
      }
    }


    NO_INLINE void unlocked_put (SuperblockType * s, size_t sz) {
      if (!s || !s->isValidSuperblock()) {
	return;
      }

      Check<HoardManager, sanityCheck> check (this);

      const auto binIndex = binType::getSizeClass(sz);

      // Reconcile pending cross-thread delayed frees before the
      // superblock is classified by emptiness and before its stats are
      // added below. Safe: the transfer chain still holds the previous
      // owner's lock (all freelist mutators must take it), and we hold
      // this heap's lock.
      s->drainDelayedFrees();

      // Now put it on this heap.
      s->setOwner (reinterpret_cast<HeapType *>(this));
      _otherBins(binIndex).put (s);

      // Update the heap statistics with the allocated and in use stats
      // for the superblock.

      addStatsSuperblock (s, binIndex);
      assert (s->isValidSuperblock());

    }

    void addStatsSuperblock (SuperblockType * s, int binIndex) {
      auto& stats = _stats(binIndex);
      auto a = stats.getAllocated();
      auto u = stats.getInUse();
      auto totalObjects = s->getTotalObjects();
      stats.setInUse (u + (totalObjects - s->getObjectsFree()));
      stats.setAllocated (a + totalObjects);
    }


    void decStatsSuperblock (SuperblockType * s, int binIndex) {
      auto& stats = _stats(binIndex);
      auto a = stats.getAllocated();
      auto u = stats.getInUse();
      auto totalObjects = s->getTotalObjects();
      stats.setInUse (u - (totalObjects - s->getObjectsFree()));
      stats.setAllocated (a - totalObjects);
    }

    MALLOC_FUNCTION NO_INLINE void * slowPathMalloc (size_t sz) {
      auto binIndex = binType::getSizeClass (sz);
      auto realSize = binType::getClassSize (binIndex);
      assert (realSize >= sz);
      for (;;) {
	Check<HoardManager, sanityCheck> check1 (this);
	auto * ptr = getObject (binIndex, realSize);
	if (ptr) {
	  return ptr;
	} else {
	  Check<HoardManager, sanityCheck> check2 (this);
	  // Return null if we can't allocate another superblock.
	  if (!getAnotherSuperblock (realSize)) {
	    //	  fprintf (stderr, "HoardManager::malloc - no memory.\n");
	    return 0;
	  }
	}
      }
    }

    /// Get one object of a particular size.
    MALLOC_FUNCTION INLINE void * getObject (int binIndex,
					     size_t sz) {
      Check<HoardManager, sanityCheck> check (this);
      // Reconcile pending cross-thread delayed frees on this bin's
      // current superblock first, so those objects recirculate and the
      // emptiness statistics stay truthful. Safe here: freelist
      // mutations on owned superblocks are serialized by this heap's
      // lock, which our caller holds (the locked cross-thread free
      // path takes it too before touching the freelist).
      unsigned int drained = 0;
      if (HL_EXPECT_FALSE(_otherBins(binIndex).hasDelayedFrees())) {
	drained = _otherBins(binIndex).drainDelayedFrees();
      }
      void * ptr = _otherBins(binIndex).malloc (sz);
      // malloc's slow path may install (and drain) another superblock;
      // every drained object leaves the in-use count.
      drained += _otherBins(binIndex).takeDrained();
      if (drained) { HOARD_COUNT(DelayedDrain); HOARD_COUNTN(DelayedDrainObjects, drained); }
      auto& stats = _stats(binIndex);
      stats.setInUse (stats.getInUse() - drained + (ptr ? 1 : 0));
      // A drain lowers u exactly as a free does, so it must face the same
      // emptiness test or the heap can sit below its threshold indefinitely.
      if (!HOARD_EXP_NO_DRAIN_THRESHOLD && !HOARD_EXP_OWNER_SKIP &&
	  HL_EXPECT_FALSE(drained != 0) &&
	  thresholdFunctionClass::function (stats.getInUse(),
					    stats.getAllocated(), sz)) {
	slowPathFree (binIndex);
      }
      return ptr;
    }

    friend class sanityCheck;

    class sanityCheck {
    public:
      inline static void precondition (HoardManager * h) {
	checkInvariant(h);
      }
      inline static void postcondition (HoardManager * h) {
	checkInvariant(h);
      }
    private:
      inline static void checkInvariant (HoardManager * h) {
	(void) h;
	assert (h->isValid());
      }
    };

  private:

    /// The largest object size whose superblocks may be backed by huge pages.
    enum : size_t { DenseObjectMax = 4096 };

    NO_INLINE void * getAnotherSuperblock (size_t sz) {

      // NB: This function should be on the slow path.

      // Try the parent heap.
      // NOTE: We change the superblock type here!
      auto * sb = reinterpret_cast<SuperblockType *>(_ph.get (sz, reinterpret_cast<ParentHeap *>(this)));

      if (sb) {
	if (!sb->isValidSuperblock()) {
	  // As above - drop any invalid superblocks.
	  sb = nullptr;
	}
	HOARD_COUNT(SuperblockFromGlobal);

      } else {
	// Nothing - get memory from the source. If this heap already holds
	// superblocks of this class, it maps another only because they are
	// full, so the new one will be filled densely (by the bump pointer):
	// it may be backed by huge pages. A heap's first superblock of a class
	// is often sparse and must not be (see AlignedMmapInstance::arenaFor).
	// Objects larger than a base page must not be either: a program that
	// writes only the start of each object touches a fraction of their
	// pages, but a huge page commits all of them (prodcons, 32KB objects:
	// peak RSS 2.6GB -> 11.4GB).
	void * ptr;
	if constexpr (requires { _sourceHeap.mallocDense(); }) {
	  const bool dense = (sz <= DenseObjectMax)
	    && (_stats(binType::getSizeClass (sz)).getAllocated() > 0);
	  ptr = dense ? _sourceHeap.mallocDense() : _sourceHeap.malloc (SuperblockSize);
	} else {
	  ptr = _sourceHeap.malloc (SuperblockSize);
	}
	if (!ptr) {
	  return 0;
	}
	sb = new (ptr) SuperblockType (sz);
	HOARD_COUNT(SuperblockFromOS);
      }

      // Put the superblock into its appropriate bin.
      if (sb) {
	unlocked_put (sb, sz);
      }
      return sb;
    }

    LockType _theLock;

    /// Usage statistics for each bin.
    Array<NumBins, Statistics> _stats;

    typedef SuperblockType * SuperblockTypePointer;

    typedef EmptyClass<SuperblockType, EmptinessClasses> OrganizedByEmptiness;

    typedef ManageOneSuperblock<OrganizedByEmptiness> BinManager;

    /// Bins that hold superblocks for each size class.
    Array<NumBins, BinManager> _otherBins;

    /// The parent heap.
    ParentHeap _ph;

    /// Where memory comes from.
    SourceHeap _sourceHeap;

  };

} // namespace Hoard

#endif
