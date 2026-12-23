// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

#ifndef HOARD_HOARDSUPERBLOCK_H
#define HOARD_HOARDSUPERBLOCK_H

#include <cassert>
#include <cstdlib>

#include "heaplayers.h"

namespace Hoard {

  template <class LockType,
	    int SuperblockSize,
	    typename HeapType,
	    template <class LockType_,
		      int SuperblockSize_,
		      typename HeapType_> class Header_>
  class HoardSuperblock {
  public:

    HoardSuperblock (size_t sz)
      : _header (sz, BufferSize)
    {
      assert (_header.isValid());
      assert (this == (HoardSuperblock *)
	      (((size_t) this) & ~((size_t) SuperblockSize-1)));
    }
    
    /// @brief Find the start of the superblock by bitmasking.
    /// @note  All superblocks <em>must</em> be naturally aligned, and powers of two.
    static inline constexpr HoardSuperblock * getSuperblock (void * ptr) {
      return (HoardSuperblock *)
	(((size_t) ptr) & ~((size_t) SuperblockSize-1));
    }

    constexpr INLINE size_t getSize (void * ptr) const {
      if (_header.isValid() && inRange (ptr)) {
	return _header.getSize (ptr);
      } else {
	return 0;
      }
    }


    /// Global-heap retain-cache bookkeeping (see ShardedGlobalHeap).
    INLINE bool isRetainedUnpurged() const {
      return _header.isRetainedUnpurged();
    }

    INLINE void setRetainedUnpurged (bool v) {
      _header.setRetainedUnpurged (v);
    }

    constexpr INLINE size_t getObjectSize() const {
      if (_header.isValid()) {
	return _header.getObjectSize();
      } else {
	return 0;
      }
    }

    /// Unchecked version - caller must ensure superblock is valid.
    /// Use only on hot paths where validation is done separately.
    constexpr INLINE size_t getObjectSizeUnchecked() const {
      return _header.getObjectSize();
    }

    // Accessors for the TLAB's superblock cache (see tlab.h).
    INLINE const char * getStart() const { return _header.getStart(); }
    INLINE bool objectSizeIsPowerOfTwo() const { return _header.objectSizeIsPowerOfTwo(); }
    INLINE size_t getMagicMul() const { return _header.getMagicMul(); }
    INLINE unsigned getMagicShift() const { return _header.getMagicShift(); }

    MALLOC_FUNCTION INLINE void * malloc (size_t) {
      assert (_header.isValid());
      auto * ptr = _header.malloc();
      if (ptr) {
	assert (inRange (ptr));
	assert ((size_t) ptr % HeapType::Alignment == 0);
      }
      return ptr;
    }

    /// Batch allocation from this superblock; see Header::mallocMany.
    INLINE size_t mallocMany (void ** out, size_t n) {
      assert (_header.isValid());
      return _header.mallocMany (out, n);
    }

    /// Free a run of objects that all belong to this superblock (the
    /// callers group them by getSuperblock, so the range test holds by
    /// construction; it is asserted). One validity check per run.
    INLINE void freeMany (void ** objs, size_t n) {
      if (HL_EXPECT_TRUE(_header.isValid())) {
#ifndef NDEBUG
	for (size_t i = 0; i < n; i++) {
	  assert (inRange (objs[i]));
	}
#endif
	_header.freeMany (objs, n);
      }
    }

    INLINE void free (void * ptr) {
      if (_header.isValid() && inRange (ptr)) {
	// Pointer is in range.
	_header.free (ptr);
      } else {
	// Invalid free.
      }
    }
    
    void clear() {
      if (_header.isValid()) {
	_header.clear();
      }
    }
    
    // ----- below here are non-conventional heap methods ----- //
    
    constexpr INLINE bool isValidSuperblock() const {
      auto b = _header.isValid();
      return b;
    }
    
    constexpr INLINE unsigned int getTotalObjects() const {
      assert (_header.isValid());
      return _header.getTotalObjects();
    }
    
    /// Return the number of free objects in this superblock.
    constexpr INLINE unsigned int getObjectsFree() const {
      assert (_header.isValid());
      assert (_header.getObjectsFree() >= 0);
      assert (_header.getObjectsFree() <= _header.getTotalObjects());
      return _header.getObjectsFree();
    }
    
    inline void lock() {
      assert (_header.isValid());
      _header.lock();
    }
    
    inline void unlock() {
      assert (_header.isValid());
      _header.unlock();
    }
    
    constexpr inline HeapType * getOwner() const {
      assert (_header.isValid());
      return _header.getOwner();
    }

    inline void setOwner (HeapType * o) {
      assert (_header.isValid());
      assert (o != nullptr);
      _header.setOwner (o);
    }

    constexpr inline HoardSuperblock * getNext() const {
      assert (_header.isValid());
      return _header.getNext();
    }

    constexpr inline HoardSuperblock * getPrev() const {
      assert (_header.isValid());
      return _header.getPrev();
    }
    
    inline void setNext (HoardSuperblock * f) {
      assert (_header.isValid());
      assert (f != this);
      _header.setNext (f);
    }
    
    inline void setPrev (HoardSuperblock * f) {
      assert (_header.isValid());
      assert (f != this);
      _header.setPrev (f);
    }
    
    constexpr INLINE bool inRange (void * ptr) const {
      // Returns true iff the pointer is valid.
      auto ptrValue = (size_t) ptr;
      return ((ptrValue >= (size_t) _buf) &&
	      (ptrValue < (size_t) &_buf[BufferSize]));
    }
    
#if defined(_MSC_VER)
    __forceinline void * normalize (void * ptr) const {
#else
    __attribute__((always_inline)) inline void * normalize (void * ptr) const {
#endif
      auto * ptr2 = _header.normalize (ptr);
      assert (inRange (ptr));
      assert (inRange (ptr2));
      return ptr2;
    }

    /// Purge (decommit) the data region to reclaim physical RAM.
    inline void purgeData() {
      _header.purgeData();
    }

    // ========== Lock-Free Delayed Free API ==========
    //
    // These methods forward to the header's delayed free implementation.
    // Cross-thread frees use tryPushDelayedFree() to avoid locking.
    // The owner thread calls drainDelayedFrees() during malloc.

    /// Try to push to delayed free queue (lock-free, bounded).
    /// @return true if pushed, false if queue full (caller should use slow path)
    inline bool tryPushDelayedFree(void* ptr) {
      return _header.tryPushDelayedFree(ptr);
    }

#if HOARD_LOCKFREE_REMOTE
    inline bool pushRemoteFree (void * ptr) { return _header.pushRemoteFree (ptr); }
    inline void clearNotify() { _header.clearNotify(); }
    inline HoardSuperblock * getNotifyNext() const {
      return reinterpret_cast<HoardSuperblock *>(_header.getNotifyNext());
    }
    inline void setNotifyNext (void * n) { _header.setNotifyNext (n); }
#endif

    inline unsigned int pendingRemoteFrees() const {
      return _header.pendingRemoteFrees();
    }

    /// Check if delayed frees are pending.
    inline bool hasDelayedFrees() const {
      return _header.hasDelayedFrees();
    }

    /// Drain all delayed frees to local freelist (owner thread only).
    /// @return Number of objects freed.
    inline unsigned int drainDelayedFrees() {
      return _header.drainDelayedFrees();
    }

    typedef Header_<LockType, SuperblockSize, HeapType> Header;

  private:
    
    
    // Disable copying and assignment.
    
    HoardSuperblock (const HoardSuperblock&);
    HoardSuperblock& operator=(const HoardSuperblock&);
    
    enum { BufferSize = SuperblockSize - sizeof(Header) };
    
    /// The metadata.
    Header _header;

    
    /// The actual buffer. MUST immediately follow the header!
    char _buf[BufferSize];
  };

}


#endif
