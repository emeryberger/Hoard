// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

/**
 * @file manageonesuperblock.h
 * @author Emery Berger <http://www.emeryberger.com>
 */


#ifndef HOARD_MANAGEONESUPERBLOCK_H
#define HOARD_MANAGEONESUPERBLOCK_H

/**
 * @class  ManageOneSuperblock
 * @brief  A layer that caches exactly one superblock, thus avoiding costly lookups.
 * @author Emery Berger <http://www.cs.umass.edu/~emery>
 */

#if defined(__GNUC__) || defined(__clang__)
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#else
// MSVC doesn't have __builtin_expect, so just evaluate the expression
#define likely(x) (x)
#define unlikely(x) (x)
#endif

namespace Hoard {

  template <class SuperHeap>
  class ManageOneSuperblock : public SuperHeap {
  public:

    ManageOneSuperblock()
      : _current (nullptr),
	_drained (0)
    {}

    typedef typename SuperHeap::SuperblockType SuperblockType;

    /// Get memory from the current superblock.
    inline void * malloc (size_t sz) {
      if (likely(_current)) {
	void * ptr = _current->malloc (sz);
	if (ptr) {
	  assert (_current->getSize(ptr) >= sz);
	  return ptr;
	}
      }
      // No memory -- get another superblock.
      return slowMallocPath (sz);
    }

    /// Allocate up to n objects from the CURRENT superblock only, without
    /// draining or switching superblocks (0 if there is none or it is
    /// exhausted). The caller accounts for them in its statistics.
    inline size_t mallocManyCurrent (void ** out, size_t n) {
      if (likely(_current)) {
	return _current->mallocMany (out, n);
      }
      return 0;
    }

    /// Try to free the pointer to this superblock first.
    inline void free (void * ptr) {
      SuperblockType * s = SuperHeap::getSuperblock (ptr);
      if (likely(s == _current)) {
	_current->free (ptr);
      } else {
	// It wasn't ours, so free it remotely.
	SuperHeap::free (ptr);
      }
    }

    /// Batch free of a run of objects that all belong to superblock s.
    ///
    /// MUST mirror free() above: _current is held OUTSIDE the parent's
    /// emptiness-class lists, so objects going to it must NOT touch that
    /// bookkeeping. Without this override the run would fall through to
    /// EmptyClass::freeRun, which would transfer the cached superblock INTO
    /// the emptiness lists -- where it does not belong -- and corrupt them.
    inline void freeRun (SuperblockType * s, void ** objs, size_t n) {
      if (likely(s == _current)) {
	_current->freeMany (objs, n);
      } else {
	SuperHeap::freeRun (s, objs, n);
      }
    }

    /// Drain an owned superblock's pending remote frees. MUST mirror free():
    /// the cached _current is not on the emptiness lists.
    inline unsigned int drainSuperblock (SuperblockType * s) {
      if (s == _current) {
	return _current->drainDelayedFrees();
      }
      return SuperHeap::drainSuperblock (s);
    }

    /// Get the current superblock and remove it.
    SuperblockType * get() {
      if (likely(_current)) {
	SuperblockType * s = _current;
	_current = nullptr;
	return s;
      } else {
	// There's none cached, so just get one from the superheap.
	return SuperHeap::get();
      }
    }

    /// The superblock to give back to the parent heap. (Tried: emptiest
    /// listed one first instead of the current one -- mixed, -22%..+7% live
    /// objects migrated across benchmarks; not adopted.)
    SuperblockType * getForRelease() {
      return get();
    }

    /// Put the superblock into the cache.
    inline void put (SuperblockType * s) {
      if (!s || (s == _current) || (!s->isValidSuperblock())) {
	// Ignore if we already are holding this superblock, of if we
	// got a nullptr, or if it's invalid.
	return;
      }
      if (_current) {
	// We have one already -- push it out.
	SuperHeap::put (_current);
      }
      _current = s;
    }

    /// Whether s is the superblock this bin is allocating from.
    inline bool isCurrent (const SuperblockType * s) const {
      return s == _current;
    }

    /// Whether the current superblock has pending cross-thread frees.
    inline bool hasDelayedFrees() const {
      return _current && _current->hasDelayedFrees();
    }

    /// Drain delayed frees from the current superblock.
    /// Called during malloc to process cross-thread frees.
    /// @return Number of objects drained.
    inline unsigned int drainDelayedFrees() {
      if (likely(_current)) {
        return _current->drainDelayedFrees();
      }
      return 0;
    }

    /// Objects drained from delayed queues by malloc's slow path since the
    /// last call; the caller (HoardManager::getObject) must subtract them
    /// from its in-use statistics. Resets the count.
    inline unsigned int takeDrained() {
      auto d = _drained;
      _drained = 0;
      return d;
    }

  private:

    /// Obtain a superblock and return an object from it.
    void * slowMallocPath (size_t sz) {
      void * ptr = nullptr;
      while (!ptr) {
	// If we don't have a superblock, get one.
	if (!_current) {
	  _current = SuperHeap::get();
	  if (!_current) {
	    // Out of memory.
	    return nullptr;
	  }
	}
	// Reclaim any cross-thread frees parked on it before deciding it is
	// full. Counted, not swallowed: see takeDrained().
	if (_current->hasDelayedFrees()) {
	  _drained += _current->drainDelayedFrees();
	}
	// Try to allocate memory from it.
	ptr = _current->malloc (sz);
	if (!ptr) {
	  // No memory left: put the superblock away and get a new one next time.
	  SuperHeap::put (_current);
	  _current = nullptr;
	}
      }
      return ptr;
    }

    /// The current superblock.
    SuperblockType * _current;

    /// Objects drained by slowMallocPath, not yet reported (takeDrained).
    unsigned int _drained;

  };

}

#endif
