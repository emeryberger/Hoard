// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

#ifndef HOARD_HOARDSUPERBLOCKHEADER_H
#define HOARD_HOARDSUPERBLOCKHEADER_H

#include <cstring>
#include <stdio.h>


#if defined(_WIN32)
#pragma warning( push )
#pragma warning( disable: 4355 ) // this used in base member initializer list
#endif

#include "heaplayers.h"
#include "utility/cpp23compat.h"
#include "hoardconstants.h"
#include "../util/purge.h"
#include "../util/atomicfreelist.h"

#include <atomic>
#include <cstdlib>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
#endif

namespace Hoard {

  template <class LockType,
	    int SuperblockSize,
	    typename HeapType,
	    template <class LockType_,
		      int SuperblockSize_,
		      typename HeapType_>
	    class Header_>
  class HoardSuperblock;

  template <class LockType,
	    int SuperblockSize,
	    typename HeapType>
  class HoardSuperblockHeader;
  
  template <class LockType,
	    int SuperblockSize,
	    typename HeapType>
  class HoardSuperblockHeaderHelper {
  public:

    enum { Alignment = sizeof(void *) * 2 };

  public:

    typedef HoardSuperblock<LockType, SuperblockSize, HeapType, HoardSuperblockHeader> BlockType;
    
    HoardSuperblockHeaderHelper (size_t sz, size_t bufferSize, char * start)
      : _magicNumber (MAGIC_NUMBER ^ (size_t) this),
	_objectSize (sz),
	_start (start),
	_objectSizeIsPowerOfTwo (!(sz & (sz - 1)) && sz),
	_magicShift (computeMagicShift(sz)),
	_magicMul (computeMagicMul(sz)),
	_totalObjects ((unsigned int) (bufferSize / sz)),
	_reapableObjects (_totalObjects),
	_objectsFree (_totalObjects),
	_position (start),
	_owner (nullptr),
	_prev (nullptr),
	_next (nullptr)
    {
      assert ((HL::align<Alignment>((size_t) start) == (size_t) start));
      assert (_objectSize >= Alignment);
      assert ((_totalObjects == 1) || (_objectSize % Alignment == 0));
    }

    virtual ~HoardSuperblockHeaderHelper() {
      clear();
    }

    INLINE void * malloc() {
      assert (isValid());
      // Fast path: bump-pointer allocation from reap region.
      void * ptr = reapAlloc();
      assert ((ptr == nullptr) || ((size_t) ptr % Alignment == 0));
      if (HL_EXPECT_FALSE(!ptr)) {
	// Slow path: allocate from freelist. Do NOT drain the delayed queue
	// here: a drain changes _objectsFree, and the owning HoardManager must
	// subtract the drained count from its in-use statistics, which it
	// cannot do if the count is swallowed at this level. Draining is done
	// (and reported) by ManageOneSuperblock and HoardManager instead; see
	// formal/lean/HoardFormal/Accounting.lean.
	ptr = freeListAlloc();
	assert ((ptr == nullptr) || ((size_t) ptr % Alignment == 0));
      }
      if (HL_EXPECT_TRUE(ptr != nullptr)) {
	assert (getSize(ptr) >= _objectSize);
	assert ((size_t) ptr % Alignment == 0);
      }
      return ptr;
    }

    /// Allocate up to n objects at once (bump region first, then the
    /// freelist); returns how many. Equivalent to n calls of malloc() that
    /// stop at the first failure, with the counters updated once. Like
    /// malloc(), never drains the delayed queue.
    INLINE size_t mallocMany (void ** out, size_t n) {
      assert (isValid());
      size_t k = (n < _reapableObjects) ? n : (size_t) _reapableObjects;
      if (k) {
	char * p = _position;
	const size_t osz = _objectSize;
	for (size_t i = 0; i < k; i++) {
	  out[i] = p;
	  p += osz;
	}
	_position = p;
	_reapableObjects -= k;
      }
      size_t got = k;
      while (got < n) {
	auto * ptr = _freeList.get();
	if (ptr == nullptr) {
	  break;
	}
	out[got++] = ptr;
      }
      assert (_objectsFree >= got);
      _objectsFree -= got;
      return got;
    }

    /// Free n objects of this superblock at once. Equivalent to n calls of
    /// free(): the superblock can only become completely empty on the LAST
    /// object of the run (objectsFree cannot exceed totalObjects), so the
    /// empty test runs once at the end.
    INLINE void freeMany (void ** objs, size_t n) {
      assert (isValid());
      for (size_t i = 0; i < n; i++) {
	assert ((size_t) objs[i] % Alignment == 0);
	_freeList.insert (reinterpret_cast<FreeSLList::Entry *>(objs[i]));
      }
      _objectsFree += (unsigned int) n;
      assert (_objectsFree <= _totalObjects);
      if (HL_EXPECT_FALSE(_objectsFree == _totalObjects)) {
	clear();
      }
    }

    INLINE void free (void * ptr) {
      assert ((size_t) ptr % Alignment == 0);
      assert (isValid());
      _freeList.insert (reinterpret_cast<FreeSLList::Entry *>(ptr));
      _objectsFree++;
      // Clearing is rare - only when superblock becomes completely empty.
      if (HL_EXPECT_FALSE(_objectsFree == _totalObjects)) {
	clear();
      }
    }

    void clear() {
      assert (isValid());
      // Clear out the freelist.
      _freeList.clear();
      // All the objects are now free.
      _objectsFree = _totalObjects;
      _reapableObjects = _totalObjects;
      _position = (char *) (HL::align<Alignment>((size_t) _start));
    }

    /// @brief Returns the actual start of the object.
    /// Force-inlined: this sits on the free fast path, and the
    /// multiplicative-inverse branch is just big enough that compilers
    /// otherwise outline it into a call.
#if defined(_MSC_VER)
    __forceinline void * normalize (void * ptr) const {
#else
    __attribute__((always_inline)) inline void * normalize (void * ptr) const {
#endif
      assert (isValid());
      auto offset = (size_t) ptr - (size_t) _start;
      void * p;

      if (_objectSizeIsPowerOfTwo) {
	p = (void *) ((size_t) ptr - (offset & (_objectSize - 1)));
      } else {
	// Use multiplicative inverse to replace expensive modulo.
	// A multiply+shift (~4 cycles) instead of division (~30+ cycles).
	auto remainder = fastModulo(offset);
	p = (void *) ((size_t) ptr - remainder);
      }
      return p;
    }


    size_t getSize (void * ptr) const {
      assert (isValid());
      auto offset = (size_t) ptr - (size_t) _start;
      size_t newSize;
      if (_objectSizeIsPowerOfTwo) {
	newSize = _objectSize - (offset & (_objectSize - 1));
      } else {
	newSize = _objectSize - fastModulo(offset);
      }
      return newSize;
    }

    /// Get object size without validation (for fast path).
    size_t getObjectSizeUnchecked() const {
      return _objectSize;
    }

    // Accessors for the TLAB's superblock cache: the TLAB copies these
    // read-only fields so consecutive frees to the same superblock can
    // normalize pointers without touching this header at all.
    const char * getStart() const { return _start; }
    bool objectSizeIsPowerOfTwo() const { return _objectSizeIsPowerOfTwo; }
    bool isRetainedUnpurged() const { return _retainedUnpurged; }
    void setRetainedUnpurged (bool v) { _retainedUnpurged = v; }

    size_t getMagicMul() const { return _magicMul; }
    unsigned getMagicShift() const { return _magicShift; }

    bool isValidSuperblock() const {
      return isValid();
    }

    size_t getObjectSize() const {
      return _objectSize;
    }

    unsigned int getTotalObjects() const {
      return _totalObjects;
    }

    unsigned int getObjectsFree() const {
      return _objectsFree;
    }

    /// The owner is read WITHOUT any lock by RedirectFree::free/freeMany
    /// (to pick which heap lock to take) and by the TLAB's local/foreign
    /// classification, while owners write it under their locks; hence
    /// atomic. Relaxed suffices: readers re-check it under the owner's lock
    /// before touching the superblock, and the lock supplies the ordering
    /// (formal/tla/HoardLocking.tla, OwnerChangeSafe + RaceFree).
    HeapType * getOwner() const {
      return _owner.load (std::memory_order_relaxed);
    }

    void setOwner (HeapType * o) {
      _owner.store (o, std::memory_order_relaxed);
    }

    bool isValid() const {
      return (_magicNumber == (MAGIC_NUMBER ^ (size_t) this));
    }

    BlockType * getNext() const {
      return _next;
    }

    BlockType* getPrev() const {
      return _prev;
    }

    void setNext (BlockType* n) {
      _next = n;
    }

    void setPrev (BlockType* p) {
      _prev = p;
    }

    void lock() {
      _theLock.lock();
    }

    void unlock() {
      _theLock.unlock();
    }

    /// Purge (decommit) the data region so OS can reclaim physical RAM.
    /// Called when a superblock becomes completely empty.
    void purgeData() {
      purgePages(const_cast<char*>(_start), (size_t)_totalObjects * _objectSize);
    }

  private:

    /// Compute offset % _objectSize using precomputed multiplicative inverse.
    /// A multiply+shift (~4 cycles) instead of division (~30+ cycles).
    INLINE size_t fastModulo(size_t offset) const {
#if defined(_MSC_VER) && !defined(__clang__)
      // MSVC doesn't support __uint128_t; fall back to regular modulo.
      return offset % _objectSize;
#else
      size_t quotient = (size_t)(((__uint128_t)offset * _magicMul) >> _magicShift);
      return offset - quotient * _objectSize;
#endif
    }

    /// Compute the multiplicative inverse for a given divisor.
    static size_t computeMagicMul(size_t d) {
      if (d == 0 || (!(d & (d - 1)) && d)) return 0;  // power of two or zero
#if defined(_MSC_VER) && !defined(__clang__)
      return 0;  // Not used on MSVC (fastModulo falls back to %)
#else
      unsigned s = computeMagicShift(d);
      __uint128_t one = 1;
      __uint128_t power = one << s;
      return (size_t)((power + d - 1) / d);
#endif
    }

    /// Compute the shift amount for the multiplicative inverse.
    static unsigned computeMagicShift(size_t d) {
      if (d == 0 || (!(d & (d - 1)) && d)) return 0;  // power of two or zero
#if defined(_MSC_VER) && !defined(__clang__)
      return 0;  // Not used on MSVC
#else
      return 64 + (63 - __builtin_clzll(d));
#endif
    }

    MALLOC_FUNCTION INLINE void * reapAlloc() {
      assert (isValid());
      assert (_position);
      // Fast bump-pointer allocation from virgin memory.
      if (HL_EXPECT_TRUE(_reapableObjects > 0)) {
	auto * ptr = _position;
	_position = ptr + _objectSize;
	_reapableObjects--;
	_objectsFree--;
	assert ((size_t) ptr % Alignment == 0);
	return ptr;
      }
      return nullptr;
    }

    MALLOC_FUNCTION INLINE void * freeListAlloc() {
      assert (isValid());
      // Freelist mode.
      auto * ptr = reinterpret_cast<char *>(_freeList.get());
      if (ptr) {
	assert (_objectsFree >= 1);
	_objectsFree--;
      }
      return ptr;
    }

    enum { MAGIC_NUMBER = 0xcafed00d };

    // Field order matters for performance. Read-only normalize()/getSize()
    // fields are grouped first. Owner-side allocation mutables and
    // cross-thread ownership/linking fields start on separate cache lines so
    // writes from malloc/free/remote-free do not invalidate the line the TLAB
    // reads while classifying and normalizing pointers.

    /// A magic number used to verify validity of this header.
    const size_t _magicNumber;

    /// The object size.
    const size_t _objectSize;

    /// The start of reap allocation.
    const char * _start;

    /// True iff size is a power of two.
    const bool _objectSizeIsPowerOfTwo;

    /// True while this superblock sits in the global heap's retain cache:
    /// empty, but with its data pages deliberately NOT purged so the next
    /// reuse does not have to fault them back in. Purely global-heap
    /// bookkeeping (see ShardedGlobalHeap::put/get); fits in the header's
    /// existing padding, so the header stays 256 bytes.
    bool _retainedUnpurged = false;

    /// Shift amount for the multiplicative inverse.
    const unsigned _magicShift;

    /// Multiplicative inverse of _objectSize for fast modulo computation.
    const size_t _magicMul;

    /// Total objects in the superblock.
    const unsigned int _totalObjects;

    /// The number of objects available to be 'reap'ed.
    alignas(CACHE_LINE_SIZE) unsigned int _reapableObjects;

    /// The number of objects available for (re)use.
    unsigned int _objectsFree;

    /// The cursor into the buffer following the header.
    char * _position;

    /// The list of freed objects.
    FreeSLList _freeList;

    /// The owner of this superblock (see getOwner()).
    alignas(CACHE_LINE_SIZE) std::atomic<HeapType *> _owner;

    /// The preceding superblock in a linked list.
    BlockType* _prev;

    /// The succeeding superblock in a linked list.
    BlockType* _next;

    /// The lock.
    LockType _theLock;

    /// Lock-free queue for delayed cross-thread frees.
    /// Bounded to preserve blowup guarantees.
    /// On its own cache line: remote threads write here concurrently.
    alignas(CACHE_LINE_SIZE) AtomicFreeList _delayedFreeList;

    /// Count of objects in the delayed free queue.
    /// Used to bound the queue size and preserve blowup.
    std::atomic<unsigned int> _delayedFreeCount{0};

#if HOARD_LOCKFREE_REMOTE
    /// Lock-free remote-free protocol (formal/tla/HoardDelegation.tla).
    /// 1 while this superblock sits on (or is being pushed to) exactly one
    /// heap's notify list; set by the remote freer that wins the 0 -> 1
    /// CAS, cleared only by the token holder of the owning heap, just
    /// before it drains. The intrusive link is valid only while queued.
    std::atomic<uint32_t> _notifyQueued{0};
    std::atomic<void *> _notifyNext{nullptr};
#endif

  public:
    // ========== Lock-Free Delayed Free API ==========
    //
    // Cross-thread frees use this lock-free queue instead of locking.
    // The owner thread drains the queue during malloc.
    //
    // BLOWUP BOUNDS: Delayed frees are bounded to 1/4 of total objects.
    // This ensures at most 25% additional memory per superblock, which
    // is absorbed into Hoard's existing O(1) blowup guarantee.

    /// Maximum delayed frees per superblock. The queue is a shock
    /// absorber, not a ledger: pushes skip the emptiness accounting, so
    /// objects parked here are invisible until the owner drains them —
    /// and an idle or dead owner may never drain. A small cap forces
    /// sustained cross-thread frees onto the locked path, whose
    /// bookkeeping lets emptied superblocks flow to the global heap for
    /// reuse instead of stranding memory. (Bounded by 1/4 of total
    /// objects so small-capacity superblocks keep their blowup bound.)
    unsigned int maxDelayedFrees() const {
      unsigned int quarter = _totalObjects / 4 + 1;
      return (quarter < 256) ? quarter : 256;
    }

    /// Try to push to delayed free queue (lock-free, bounded).
    /// @return true if pushed, false if queue full (caller should use slow path)
    ///
    /// The cap must hold for any number of concurrent pushers: the blowup
    /// bound charges at most maxDelayedFrees() parked objects per
    /// superblock. A separate load-check followed by fetch_add (as this used
    /// to do) lets every pusher that loads before any of them increments
    /// pass, overshooting to max + N - 1. Reserving the slot with the
    /// fetch_add itself, and backing out on failure, is exact
    /// (formal/lean/HoardFormal/DelayedQueue.lean, dq_bound). The cheap
    /// relaxed load in front keeps a full queue from being hammered with
    /// increments.
    inline bool tryPushDelayedFree(void* ptr) {
      const unsigned int max = maxDelayedFrees();
      if (_delayedFreeCount.load(std::memory_order_relaxed) >= max) {
        return false;  // Queue full, use slow path
      }
      if (_delayedFreeCount.fetch_add(1, std::memory_order_relaxed) >= max) {
        _delayedFreeCount.fetch_sub(1, std::memory_order_relaxed);
        return false;  // Lost the race for the last slot
      }
      // Push to lock-free queue
      _delayedFreeList.push(ptr);
      return true;
    }

#if HOARD_LOCKFREE_REMOTE
    /// Remote free, lock-free and UNBOUNDED: promptness (not a cap) keeps
    /// the blowup bound, because the freer then makes sure the owner's token
    /// holder processes this superblock (RedirectFree::free).
    /// @return true iff the caller must queue this superblock for its owner.
    ///
    /// Batched: the freer queues the superblock only once enough frees are
    /// pending to be worth a token acquisition (notifyThreshold), or when the
    /// pending frees would leave it completely empty (so an idle owner's
    /// empty superblocks still flow to the global heap and get purged).
    /// Fewer than notifyThreshold() frees can thus stay pending on a
    /// superblock whose owner never allocates from it again -- a per-
    /// superblock bound of at most 1/8 of its objects, the same kind of
    /// bound the old delayed-queue cap provided, but without its locked
    /// fallback.
    inline bool pushRemoteFree (void * ptr) {
      const auto pending =
	_delayedFreeCount.fetch_add (1, std::memory_order_relaxed) + 1;
      _delayedFreeList.push (ptr);
      // Racy read of the owner's free count: only decides WHEN to notify.
      const auto freeNow = __atomic_load_n (&_objectsFree, __ATOMIC_RELAXED);
      if (pending < notifyThreshold() && pending + freeNow < _totalObjects) {
	return false;
      }
      // Dekker with clearNotify(): either our push is seen by the drain
      // that follows the clear, or our CAS sees the cleared flag.
      std::atomic_thread_fence (std::memory_order_seq_cst);
      uint32_t idle = 0;
      return _notifyQueued.compare_exchange_strong (idle, 1,
                                                    std::memory_order_seq_cst);
    }
#ifndef HOARD_EXP_NOTIFY_DIV
#define HOARD_EXP_NOTIFY_DIV 8
#endif
#ifndef HOARD_EXP_NOTIFY_NUM
#define HOARD_EXP_NOTIFY_NUM 1
#endif
    unsigned int notifyThreshold() const {
      const unsigned int eighth =
	_totalObjects * HOARD_EXP_NOTIFY_NUM / HOARD_EXP_NOTIFY_DIV + 1;
      return (eighth < 64) ? eighth : 64;
    }
    /// Token holder of the owner, just before draining.
    inline void clearNotify() {
      _notifyQueued.store (0, std::memory_order_seq_cst);
      std::atomic_thread_fence (std::memory_order_seq_cst);
    }
    inline BlockType * getNotifyNext() const {
      return reinterpret_cast<BlockType *>(_notifyNext.load (std::memory_order_relaxed));
    }
    inline void setNotifyNext (void * n) {
      _notifyNext.store (n, std::memory_order_relaxed);
    }
#endif

    /// Remote frees pushed but not yet drained (approximate; diagnostics).
    unsigned int pendingRemoteFrees() const {
      return _delayedFreeCount.load (std::memory_order_relaxed);
    }

    /// Check if delayed frees are pending (fast check for drain trigger).
    inline bool hasDelayedFrees() const {
      return !_delayedFreeList.isEmpty();
    }

    /// Drain all delayed frees to local freelist.
    /// @return Number of objects freed.
    /// Called by owner thread during malloc to process cross-thread frees.
    inline unsigned int drainDelayedFrees() {
      auto* list = _delayedFreeList.popAll();
      if (!list) return 0;

      unsigned int count = 0;
#if HOARD_EXP_SPLICE
      // Splice the whole remote list onto the freelist: the links are
      // already in FreeSLList's format (one pointer at offset 0), so walk it
      // read-only for the count and tail, then patch the tail alone --
      // instead of rewriting every object's link (an extra coherence
      // upgrade per object on lines the remote freers just dirtied).
      static_assert (sizeof(FreeSLList) == sizeof(void *) &&
		     sizeof(AtomicFreeList::Entry) == sizeof(void *),
		     "splice assumes single-pointer list heads and links");
      {
	auto * first = list;
	auto * tail = list;
	count = 1;
	for (auto * n = tail->next.load(std::memory_order_relaxed); n != nullptr;
	     n = tail->next.load(std::memory_order_relaxed)) {
	  tail = n;
	  count++;
	}
	void * oldHead;
	memcpy (&oldHead, &_freeList, sizeof(void *));
	tail->next.store (reinterpret_cast<AtomicFreeList::Entry *>(oldHead),
			  std::memory_order_relaxed);
	void * newHead = first;
	memcpy (&_freeList, &newHead, sizeof(void *));
	_objectsFree += count;
      }
#else
      while (list != nullptr) {
        auto* next = list->next.load(std::memory_order_relaxed);
        // Free to local freelist (same as normal free path)
        _freeList.insert(reinterpret_cast<FreeSLList::Entry*>(list));
        _objectsFree++;
        count++;
        list = reinterpret_cast<AtomicFreeList::Entry*>(next);
      }
#endif
      // Release the drained slots. Never underflows: every linked entry
      // reserved its slot before linking, so count <= _delayedFreeCount.
      _delayedFreeCount.fetch_sub(count, std::memory_order_relaxed);
      return count;
    }
  };

  // A helper class that pads the header to the desired alignment.

  template <class LockType,
	    int SuperblockSize,
	    typename HeapType>
  class HoardSuperblockHeader :
    public HoardSuperblockHeaderHelper<LockType, SuperblockSize, HeapType> {
  public:

    
    HoardSuperblockHeader (size_t sz, size_t bufferSize)
      : HoardSuperblockHeaderHelper<LockType,SuperblockSize,HeapType> (sz, bufferSize, (char *) (this + 1))
    {
      static_assert(sizeof(HoardSuperblockHeader) % Parent::Alignment == 0,
		    "Superblock header size must be a multiple of the parent's alignment.");
    }

  private:

    //    typedef Header_<LockType, SuperblockSize, HeapType> Header;
    typedef HoardSuperblockHeaderHelper<LockType,SuperblockSize,HeapType> Parent;
    char _dummy[Parent::Alignment - (sizeof(Parent) % Parent::Alignment)];
  };

}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#if defined(_WIN32)
#pragma warning( pop )
#endif

#endif
