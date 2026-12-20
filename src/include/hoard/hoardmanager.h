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
      Check<HoardManager, sanityCheck> check (this);
      const auto binIndex = binType::getSizeClass(sz);
      const auto realSize = binType::getClassSize(binIndex);
      assert (realSize >= sz);
      size_t got = 0;
      while (got < n) {
	auto * ptr = getObject (binIndex, realSize);
	if (HL_EXPECT_TRUE(ptr != nullptr)) {
	  out[got++] = ptr;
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
      std::lock_guard<LockType> l (_theLock);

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
      std::lock_guard<LockType> l (_theLock);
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

    /// Diagnostic hook (white-box tests, formal-model conformance): the
    /// in-use and allocated object counts this heap records for sz's class.
    void getStats (size_t sz, unsigned int & inUse, unsigned int & allocated) {
      const auto binIndex = binType::getSizeClass (sz);
      inUse = _stats(binIndex).getInUse();
      allocated = _stats(binIndex).getAllocated();
    }

    /// Size-class index (bin) of a request size, and the number of bins
    /// (used by ShardedGlobalHeap's per-shard availability hints).
    static int sizeClassOf (size_t sz) { return binType::getSizeClass (sz); }
    enum { NumSizeClasses = HL::bins<typename SuperblockType_::Header,
				     sizeof(SuperblockType_)>::NUM_BINS };

    INLINE void lock() {
      _theLock.lock();
    }

    INLINE void unlock() {
      _theLock.unlock();
    }

  private:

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
    /// This is what makes Hoard's per-heap invariant hold after every free
    /// (7a <= 8u + 7K; formal/lean/HoardFormal/HeapBound.lean; the owner's
    /// refill drain in getObject is the one untested decrement, see there).
    /// It must loop: a single release is not enough after a batch free
    /// (freeMany drops u by up to 64), or when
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
	SuperblockType * sb = _otherBins(binIndex).get ();
	// Crossing the threshold implies a > 0, so there is always one.
	assert (sb);
	if (!sb) {
	  return;
	}
	decStatsSuperblock (sb, binIndex);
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
      auto& stats = _stats(binIndex);
      stats.setInUse (stats.getInUse() - drained + (ptr ? 1 : 0));
      // No emptiness test here, although the drain lowers u. Every object
      // drained here sits in the CURRENT superblock (the getObject drain is
      // of _current; the slow path drains only the superblock it installs,
      // after putting away full ones), and this heap is about to allocate
      // from exactly those objects. So the unchecked slack is at most the
      // free slots of one superblock per class, which the blowup proof
      // charges explicitly (formal/lean/HoardFormal/HeapBound.lean:
      // 7a <= 8u + 7K + 15c instead of 7(K + c)); every other decrement of u
      // is still tested. Testing here made the heap give away the very
      // superblock it was refilling from, then fetch it straight back: with
      // honest accounting, a consumer thread that drains remote frees
      // ping-ponged superblocks through the global heap on almost every
      // refill (rptest at 64 threads went from 25 s to 249 s while the
      // global-heap shards were also collapsed).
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

      } else {
	// Nothing - get memory from the source.
	void * ptr = _sourceHeap.malloc (SuperblockSize);
	if (!ptr) {
	  return 0;
	}
	sb = new (ptr) SuperblockType (sz);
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
