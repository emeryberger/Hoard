// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

#ifndef HOARD_HOARDHEAP_H
#define HOARD_HOARDHEAP_H

#include <assert.h>

#include "heaplayers.h"

using namespace HL;

// The minimum allocation grain for a given object -
// that is, we carve objects out of chunks of this size.


// 256KB superblocks on all platforms. Windows historically used 64KB
// with a note that larger sizes were "not working"; retrying now that
// the DllMain initialization deadlock and MSVC implicit-lifetime
// breakage are fixed. 256KB raises the Windows big-object threshold
// from 8KB to 32KB (fewer objects funneled through the serialized
// mmap layer) and enables the fine-grained bins256k size classes and
// the TLAB size-class LUT on Windows.
#define SUPERBLOCK_SIZE 262144UL
// unclear why this is not working with 524288UL and larger...


//#define SUPERBLOCK_SIZE (256*1048576)
//#define SUPERBLOCK_SIZE (512*1048576)
//#define SUPERBLOCK_SIZE (1024UL*1048576)

// The number of 'emptiness classes'; see the ASPLOS paper for details.
#define EMPTINESS_CLASSES 8


// Hoard-specific layers

#include "thresholdheap.h"
#include "hoardmanager.h"
#include "addheaderheap.h"
#include "threadpoolheap.h"
#include "redirectfree.h"
#include "ignoreinvalidfree.h"
#include "conformantheap.h"
#include "hoardsuperblock.h"
#include "hoardsuperblockheader.h"
#include "lockmallocheap.h"
#include "alignedsuperblockheap.h"
#include "alignedmmap.h"
#include "globalheap.h"
#include "shardedglobalheap.h"
#include "hoardconstants.h"

#include "thresholdsegheap.h"
#include "geometricsizeclass.h"
#include "../util/lockstats.h"
#include "../util/tokenlock.h"

// Note from Emery Berger: I plan to eventually eliminate the use of
// the spin lock, since the right place to do locking is in an
// OS-supplied library, and platforms have substantially improved the
// efficiency of these primitives.

#if defined(_WIN32)
typedef HL::WinLockType TheLockType;
#elif defined(__APPLE__)
// NOTE: On older versions of the Mac OS, Hoard CANNOT use Posix locks,
// since they may call malloc themselves. However, as of Snow Leopard,
// that problem seems to have gone away. Nonetheless, we use Mac-specific locks.
typedef HL::MacLockType TheLockType;
#elif defined(__SVR4)
typedef HL::SpinLockType TheLockType;
#else
typedef HL::SpinLockType TheLockType;
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
#endif

namespace Hoard {

  // Lock type per site. Identical to TheLockType unless HOARD_LOCK_STATS
  // instruments them (util/lockstats.h).
#if HOARD_LOCK_STATS
  typedef lockstats::CountingLock<lockstats::PerThreadHeap>   PerThreadHeapLock;
  typedef lockstats::CountingLock<lockstats::Superblock>      SuperblockLock;
  typedef lockstats::CountingLock<lockstats::GlobalShard>     GlobalShardLock;
  typedef lockstats::CountingLock<lockstats::SuperblockStore> SuperblockStoreLock;
  typedef lockstats::CountingLock<lockstats::Mmap>            MmapLock;
  typedef lockstats::CountingLock<lockstats::BigHeap>         BigHeapLock;
#elif HOARD_LOCKFREE_REMOTE
  // Heap locks must support try_lock (remote freers only ever try them).
  typedef TokenLock   PerThreadHeapLock;
  typedef TheLockType SuperblockLock;
  typedef TokenLock   GlobalShardLock;
  typedef TheLockType SuperblockStoreLock;
  typedef TheLockType MmapLock;
  typedef TheLockType BigHeapLock;
#else
  typedef TheLockType PerThreadHeapLock;
  typedef TheLockType SuperblockLock;
  typedef TheLockType GlobalShardLock;
  typedef TheLockType SuperblockStoreLock;
  typedef TheLockType MmapLock;
  typedef TheLockType BigHeapLock;
#endif

  class MmapSource : public AlignedMmap<SUPERBLOCK_SIZE, MmapLock> {};
  
  //
  // There is just one "global" heap, shared by all of the per-process heaps.
  //

  // Use sharded global heap for better scalability
  // put() always goes to local shard (no contention)
  // get() tries local first, then steals with power-of-two choices
  typedef ShardedGlobalHeap<SUPERBLOCK_SIZE, HoardSuperblockHeader, EMPTINESS_CLASSES, MmapSource, GlobalShardLock>
  TheGlobalHeap;
  
  //
  // When a thread frees memory and causes a per-process heap to fall
  // below the emptiness threshold given in the function below, it
  // moves a (nearly or completely empty) superblock to the global heap.
  //

  class hoardThresholdFunctionClass {
  public:
    inline static bool function (unsigned int u,
				 unsigned int a,
				 size_t objSize)
    {
      /*
	Returns true iff we've crossed the emptiness threshold:
	  U < (EMPTINESS_CLASSES-1)/EMPTINESS_CLASSES * A
	    &&  (A < K  ||  U < A - K),        K = 2S / objSize.

	This is the predicate Hoard has always computed, made explicit and
	overflow-free (formal/lean/HoardFormal/Threshold.lean):
	- The products are taken in 64 bits. They used to be unsigned int,
	  which wraps once a heap holds 2^29 objects of one class (8GB of
	  16-byte objects), making a nearly full heap look nearly empty.
	- "A < K ||" used to be implicit: A - K was an unsigned 64-bit
	  subtraction that wraps to ~2^64 when A < K, so the slack test always
	  passed. The paper's predicate omits it (a heap may keep K objects'
	  worth of slack per class); this one releases more eagerly. Both
	  satisfy the per-heap bound 7A <= 8U + 7K that Hoard's blowup proof
	  needs.
      */
      const uint64_t U = u, A = a;
      const uint64_t K = (2 * SUPERBLOCK_SIZE) / objSize;
#ifndef HOARD_EXP_THRESH
#if HOARD_PAPER_THRESHOLD
#define HOARD_EXP_THRESH 1
#else
#define HOARD_EXP_THRESH 0
#endif
#endif
#if HOARD_EXP_THRESH == 1
      // The paper's predicate: a heap keeps up to K objects' worth of
      // slack per class, so a thread whose live set fits in fewer than two
      // superblocks never bounces them through the global heap.
      return (EMPTINESS_CLASSES * U < (EMPTINESS_CLASSES - 1) * A)
	&& (U + K < A);
#elif HOARD_EXP_THRESH == 2
      // Experiment: half the paper's slack (one superblock's worth).
      return (EMPTINESS_CLASSES * U < (EMPTINESS_CLASSES - 1) * A)
	&& (U + K / 2 < A);
#else
      return (EMPTINESS_CLASSES * U < (EMPTINESS_CLASSES - 1) * A)
	&& ((A < K) || (U < A - K));
#endif
    }
  };
  

  class SmallHeap;
  
  //  typedef Hoard::HoardSuperblockHeader<TheLockType, SUPERBLOCK_SIZE, SmallHeap> HSHeader;
  typedef HoardSuperblock<SuperblockLock, SUPERBLOCK_SIZE, SmallHeap, Hoard::HoardSuperblockHeader> SmallSuperblockType;

  //
  // The heap that manages small objects.
  //
  class SmallHeap : 
    public ConformantHeap<
    HoardManager<AlignedSuperblockHeap<SuperblockStoreLock, SUPERBLOCK_SIZE, MmapSource>,
		 TheGlobalHeap,
		 SmallSuperblockType,
		 EMPTINESS_CLASSES,
		 PerThreadHeapLock,
		 hoardThresholdFunctionClass,
		 SmallHeap> > 
  {};

  class BigHeap;

  typedef HoardSuperblock<SuperblockLock,
			  SUPERBLOCK_SIZE,
			  BigHeap,
			  Hoard::HoardSuperblockHeader>
  BigSuperblockType;

  // The heap that manages large objects.

#if 0

  // Old version: slow and now deprecated. Returns every large object
  // back to the system immediately.
  typedef ConformantHeap<HL::LockedHeap<TheLockType,
					AddHeaderHeap<BigSuperblockType,
						      SUPERBLOCK_SIZE,
						      MmapSource > > >
  bigHeapType;

#else

  // Experimental faster support for large objects.  MUCH MUCH faster
  // than the above (around 400x in some tests).  Keeps the amount of
  // retained memory at no more than X% more than currently allocated.

  class objectSource : public AddHeaderHeap<BigSuperblockType,
					    SUPERBLOCK_SIZE,
					    MmapSource> {};

  typedef HL::ThreadHeap<64, HL::LockedHeap<BigHeapLock,
					    ThresholdSegHeap<25,      // % waste
							     1048576, // at least 1MB in any heap
							     80,      // num size classes
							     GeometricSizeClass<20>::size2class,
							     GeometricSizeClass<20>::class2size,
							     GeometricSizeClass<20>::MaxObjectSize,
							     AdaptHeap<DLList, objectSource>,
							     objectSource> > >
  bigHeapType;
#endif

  class BigHeap : public bigHeapType {};

  enum { BigObjectSize = 
	 HL::bins<SmallSuperblockType::Header, SUPERBLOCK_SIZE>::BIG_OBJECT };

  //
  // Each thread has its own heap for small objects.
  // Aligned to cache line to prevent false sharing between per-thread heaps.
  //
  class alignas(CACHE_LINE_SIZE) PerThreadHoardHeap :
    public RedirectFree<LockMallocHeap<SmallHeap>,
			SmallSuperblockType> {
  private:
    // Padding to ensure each heap occupies at least one cache line,
    // preventing false sharing when heaps are stored in arrays.
    char _padding[CACHE_LINE_SIZE];
  };
  

  template <int N, int NH>
  class HoardHeap :
    public HL::ANSIWrapper<
    IgnoreInvalidFree<
      HL::HybridHeap<Hoard::BigObjectSize,
		     ThreadPoolHeap<N, NH, Hoard::PerThreadHoardHeap>,
		     Hoard::BigHeap> > >
  {
  public:
    
    enum { BIG_OBJECT = Hoard::BigObjectSize };
    
    HoardHeap() {
      enum { BIG_HEADERS = sizeof(Hoard::BigSuperblockType::Header),
	     SMALL_HEADERS = sizeof(Hoard::SmallSuperblockType::Header)};
      static_assert(BIG_HEADERS == SMALL_HEADERS,
		    "Headers must be the same size.");
    }
  };

}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif
