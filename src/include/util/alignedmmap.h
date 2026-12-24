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
 * @file alignedmmap.h
 * @author Emery Berger <http://www.emeryberger.com>
 */


#ifndef HOARD_ALIGNEDMMAP_H
#define HOARD_ALIGNEDMMAP_H

#include <atomic>
#include <cstdlib>
#include <unordered_map>

#include "heaplayers.h"
#include "mmapalloc.h"
#include "ownershipmap.h"

#define TRACK_SIZE 0

#ifndef HOARD_USE_THP
#define HOARD_USE_THP 1
#endif

// Whether EVERY superblock comes from the huge-page arena (Linux); otherwise
// only densely used ones do, or all with HOARD_THP=1 at run time. See arenaFor.
#ifndef HOARD_ARENA_THP
#define HOARD_ARENA_THP 0
#endif

// Address-space reservation from which never-freed superblock chunks are
// carved (0 = one mmap per chunk). 1GB on 64-bit Linux.
#ifndef HOARD_ARENA_SIZE
#if defined(__linux__) && (__SIZEOF_POINTER__ == 8)
#define HOARD_ARENA_SIZE (1UL << 30)
#else
#define HOARD_ARENA_SIZE 0
#endif
#endif

using namespace std;
using namespace HL;

namespace Hoard {

  /**
   * @class AlignedMmapInstance
   * @brief Memory allocated from here is aligned with respect to Alignment.
   * @author Emery Berger <http://www.cs.umass.edu/~emery>
   */

  template <size_t Alignment,
	    class LockType>
  class AlignedMmap;

  template <size_t Alignment_>
  class AlignedMmapInstance {
  public:

    AlignedMmapInstance()
#if TRACK_SIZE
      : MyMap (16381) // entries in the hash map.
#endif
    {}

    enum { Alignment = Alignment_ };
    enum : size_t { HugePageSize = (2UL * 1024 * 1024 > Alignment_) ? 2UL * 1024 * 1024 : Alignment_ };
    /// Arena reservations are huge-page aligned so THP can back them.
    enum : size_t { ArenaAlign = HugePageSize };

    void clear() {
      // NOP: this heap never holds any memory.
    }

    inline void * malloc (size_t sz) {

      // Round up sz to the nearest multiple of Alignment (which is
      // itself a multiple of the page size for all instantiations we
      // use). This keeps regions an exact number of Alignment-sized
      // chunks, making OwnershipMap chunk ownership exact. The extra
      // tail is virtual address space only: it is never touched, so it
      // consumes no physical memory.
      sz = HL::align<Alignment>(HL::align<HL::MmapWrapper::Size>(sz));

#if defined(__linux__) && defined(MADV_HUGEPAGE) && HOARD_USE_THP
      // Large regions (big objects): 2MB-align and allow transparent huge
      // pages. A single object owns the whole region, so huge pages cannot
      // inflate RSS beyond what it touches at 2MB granularity; a 40MB array
      // otherwise costs 10K page faults to touch.
      if (sz >= HugePageSize) {
	return mapAligned<HugePageSize> (sz);
      }
#endif

      // If the memory is already suitably aligned, just track size requests.
      if ((size_t) HL::MmapWrapper::Alignment % (size_t) Alignment == 0) {
	void * ptr = HL::MmapWrapper::map (sz);
	if (ptr == nullptr) {
	  return nullptr;   // see below: never register [0, sz)
	}
#if TRACK_SIZE
	MyMap.set (ptr, sz);
#endif
	assert ((size_t) ptr % Alignment == 0);
	OwnershipMap<Alignment>::set (ptr, sz);
	return ptr;
      }

      void * ptr = nullptr;

      // Try a map call and hope that it's suitably aligned. If we get lucky,
      // we're done.

      ptr = HL::MmapWrapper::map (sz);
      if (ptr == nullptr) {
	// Out of memory. Must not fall through: nullptr is "aligned", and
	// registering [0, sz) in the ownership map would make xxowns() claim
	// every low address for Hoard from then on.
	return nullptr;
      }

      if ((size_t) ptr == HL::align<Alignment>((size_t) ptr)) {
	// We're done.
#if TRACK_SIZE
	MyMap.set (ptr, sz);
#endif
	OwnershipMap<Alignment>::set (ptr, sz);
	return ptr;
      }

      // Try again.
      HL::MmapWrapper::unmap ((void *) ptr, sz);

      return slowMap (sz);
    }

    inline void free (void * ptr, size_t sz) {
      // Mirror malloc's rounding so we clear exactly the chunks we set.
      sz = HL::align<Alignment>(HL::align<HL::MmapWrapper::Size>(sz));
      // Clear ownership before unmapping so there is no window where
      // the map claims an unmapped (or foreign-remapped) region.
      OwnershipMap<Alignment>::clear (ptr, sz);
      HL::MmapWrapper::unmap (ptr, sz);
    }
    
#if 0
    inline void free (void * ptr) {

      // Find the object. If we don't find it, we didn't allocate it.
      // For now, just ignore such an invalid free...

      size_t requestedSize = getSize (ptr);

      if (requestedSize == 0) {
	return;
      }

      HL::MmapWrapper::unmap (ptr, requestedSize);

      // Finally, undo the mapping.
      MyMap.erase (ptr);
    }
  
    inline size_t getSize (void * ptr) {
      return MyMap.get (ptr);
    }
#endif

    /// Map sz bytes whose START is ChunkAlign-aligned (ChunkAlign a
    /// multiple of Alignment) and, on Linux, mark the region MADV_HUGEPAGE
    /// so transparent huge pages can back it. The length is rounded exactly
    /// as malloc rounds it, so free(ptr, sz) unmaps exactly this region.
    template <size_t ChunkAlign>
    void * mapAligned (size_t sz, bool huge = true) {
      static_assert (ChunkAlign % Alignment == 0, "chunk alignment must be a multiple of Alignment");
      sz = HL::align<Alignment>(HL::align<HL::MmapWrapper::Size>(sz));
#if defined(_WIN32)
      return malloc (sz);
#else
      char * ptr = (char *) HL::MmapWrapper::map (sz + ChunkAlign);
      if (ptr == nullptr) {
	return nullptr;
      }
      char * newptr = (char *) HL::align<ChunkAlign>((size_t) ptr);
      const size_t prolog = (size_t) newptr - (size_t) ptr;
      if (prolog > 0) {
	HL::MmapWrapper::unmap (ptr, prolog);
      }
      const size_t epilog = ChunkAlign - prolog;
      if (epilog > 0) {
	HL::MmapWrapper::unmap (newptr + sz, epilog);
      }
#if defined(__linux__) && defined(MADV_HUGEPAGE) && HOARD_USE_THP
      if (huge) {
	madvise (newptr, sz, MADV_HUGEPAGE);
      }
#else
      (void) huge;
#endif
      OwnershipMap<Alignment>::set (newptr, sz);
      return newptr;
#endif
    }

    /// A ChunkAlign-aligned chunk of sz bytes that is NEVER freed
    /// (SuperblockStore keeps its superblocks forever and purges them
    /// instead). Chunks are carved by bumping a pointer through large
    /// address-space reservations (HOARD_ARENA_SIZE), so growing the heap
    /// usually costs no system call at all. Every mmap/munmap takes the
    /// process-wide mmap lock for WRITING, which stalls every concurrent
    /// page fault and madvise: with one mmap + two trimming munmaps per
    /// 2MB chunk, linux-scalability at 50 threads spent half its wall time
    /// blocked (5K voluntary context switches vs mimalloc's 400). Untouched
    /// reserved space costs no memory (MAP_NORESERVE-style anonymous
    /// memory is only committed on first touch).
    template <size_t ChunkAlign>
    void * mallocChunk (size_t sz, bool huge) {
#if defined(_WIN32) || !HOARD_ARENA_SIZE
      (void) huge;
      if constexpr (ChunkAlign == Alignment) {
	return malloc (sz);   // the usual map-and-hope-it's-aligned path
      } else {
	return mapAligned<ChunkAlign> (sz, false);
      }
#else
      static_assert (HOARD_ARENA_SIZE % ChunkAlign == 0, "arena must be a whole number of chunks");
      static_assert (ArenaAlign % ChunkAlign == 0, "arena alignment must be a multiple of the chunk alignment");
      sz = HL::align<ChunkAlign>(sz);
      if (sz > (size_t) HOARD_ARENA_SIZE / 4) {
	return mapAligned<ChunkAlign> (sz, huge);
      }
      // Two arenas: superblocks that will be used densely come from one
      // backed by transparent huge pages, the rest from one that is not
      // (see arenaFor). Each arena is marked once (one VMA, never split).
      const int k = arenaFor (huge);
      _arenaLock.lock();
      if ((size_t) (_arenaEnd[k] - _arenaCur[k]) < sz) {
	// Abandon the tail of the old arena (it stays reserved, untouched,
	// and unregistered) and reserve a new one.
	char * a = (char *) mapAlignedReserve<ArenaAlign> (HOARD_ARENA_SIZE, k == 1);
	if (a == nullptr) {
	  _arenaLock.unlock();
	  return mapAligned<ChunkAlign> (sz, huge);
	}
	_arenaCur[k] = a;
	_arenaEnd[k] = a + HOARD_ARENA_SIZE;
      }
      char * p = _arenaCur[k];
      _arenaCur[k] += sz;
      _arenaLock.unlock();
      // Register ownership only for the carved part, so xxowns() never
      // claims reserved-but-unused space.
      OwnershipMap<Alignment>::set (p, sz);
      return p;
#endif
    }

  private:

#if !defined(_WIN32)
    /// Like mapAligned, but without registering ownership.
    template <size_t ChunkAlign>
    void * mapAlignedReserve (size_t sz, bool huge) {
      char * ptr = (char *) HL::MmapWrapper::map (sz + ChunkAlign);
      if (ptr == nullptr) {
	return nullptr;
      }
      char * newptr = (char *) HL::align<ChunkAlign>((size_t) ptr);
      const size_t prolog = (size_t) newptr - (size_t) ptr;
      if (prolog > 0) {
	HL::MmapWrapper::unmap (ptr, prolog);
      }
      const size_t epilog = ChunkAlign - prolog;
      if (epilog > 0) {
	HL::MmapWrapper::unmap (newptr + sz, epilog);
      }
#if defined(__linux__) && defined(MADV_HUGEPAGE) && HOARD_USE_THP
      if (huge) {
	madvise (newptr, sz, MADV_HUGEPAGE);
      }
#else
      (void) huge;
#endif
      return newptr;
    }

    /// Which arena serves a chunk: 1 = backed by transparent huge pages,
    /// 0 = not. Huge pages make a sparsely used superblock resident 2MB at
    /// a time, and every heap's FIRST superblock of each size class is
    /// typically sparse (all-huge measured peak RSS mstress 140MB -> 577MB,
    /// alloc_test 70MB -> 328MB, larson 16-4096B 539MB -> 971MB). A heap
    /// maps a further superblock of a class only once the class has no free
    /// space left, so those later superblocks are filled by the bump pointer
    /// and touched densely: for classes up to a page they ask for huge pages
    /// (huge == true, see HoardManager::getAnotherSuperblock; 8-byte bulk
    /// allocation 0.098s -> 0.056s). HOARD_THP=1 puts every superblock on huge pages;
    /// building with HOARD_USE_THP=0 puts none. Called under no lock.
    int arenaFor (bool huge) {
#if HOARD_USE_THP
      int m = _thpMode.load (std::memory_order_relaxed);
      if (m < 0) {
	// Racing initializers compute the same value.
	const char * e = getenv ("HOARD_THP");
	m = (HOARD_ARENA_THP || (e && e[0] == '1' && e[1] == '\0')) ? 1 : 0;
	_thpMode.store (m, std::memory_order_relaxed);
      }
      return (huge || m == 1) ? 1 : 0;
#else
      (void) huge;
      return 0;
#endif
    }

    HL::SpinLockType _arenaLock;
    std::atomic<int> _thpMode { -1 };
    char * _arenaCur[2] = { nullptr, nullptr };
    char * _arenaEnd[2] = { nullptr, nullptr };
#endif

    void * slowMap (size_t sz) {

#if defined(_WIN32)

      // VirtualFree(MEM_RELEASE) cannot release a subrange of an
      // allocation: it frees the entire region containing the base
      // pointer and ignores the size. The Unix approach below (map
      // oversized, trim the misaligned ends) therefore silently
      // releases the very region being returned - this is why
      // superblocks larger than the 64KB allocation granularity never
      // worked on Windows. Instead: reserve an oversized block just to
      // discover an aligned address, release it, then re-reserve
      // exactly at that address, retrying if another thread claims the
      // range in the window between the two calls.

#if HL_EXECUTABLE_HEAP
      const DWORD permflags = PAGE_EXECUTE_READWRITE;
#else
      const DWORD permflags = PAGE_READWRITE;
#endif
      for (int attempts = 0; attempts < 64; attempts++) {
        void * probe = VirtualAlloc (nullptr, sz + Alignment, MEM_RESERVE, PAGE_NOACCESS);
        if (probe == nullptr) {
          return nullptr;
        }
        auto * aligned =
          reinterpret_cast<void *>(HL::align<Alignment>((size_t) probe));
        VirtualFree (probe, 0, MEM_RELEASE);
        void * p = VirtualAlloc (aligned, sz, MEM_RESERVE | MEM_COMMIT, permflags);
        if (p != nullptr) {
          assert ((size_t) p % Alignment == 0);
          OwnershipMap<Alignment>::set (p, sz);
          return p;
        }
        // Lost the race for that address range; try again.
      }
      return nullptr;

#else

      // We have to align it ourselves. We get memory from
      // mmap, align a pointer in the space, and free the space before
      // and after the aligned segment.

      void * ptr = reinterpret_cast<char *>(HL::MmapWrapper::map (sz + Alignment));

      if (ptr == nullptr) {
	return nullptr;
      }

      char * newptr = (char *) HL::align<Alignment>((size_t) ptr);

      // Unmap the part before (prolog) and after.

      size_t prolog = (size_t) newptr - (size_t) ptr;

      if (prolog > 0) {
	// Get rid of the prolog.
	HL::MmapWrapper::unmap (ptr, prolog);
      }

      // Get rid of the epilog.
      size_t epilog = Alignment - prolog;
      HL::MmapWrapper::unmap ((char *) newptr + sz, epilog);

      // Now record the size associated with this pointer.

#if TRACK_SIZE
      MyMap.set (newptr, sz);
#endif
      OwnershipMap<Alignment>::set (newptr, sz);
      return newptr;

#endif // _WIN32
    }

    // Manage information in a map that uses a custom heap for
    // allocation.

    /// The key is an mmapped pointer.
    typedef void * keyType;

    /// The value is the requested size.
    typedef size_t valType;

    // The heap from which memory comes for the Map's purposes.
    // Objects come from chunks via mmap, and we manage these with a free list.
    class SourceHeap : public HL::FreelistHeap<BumpAlloc<65536, MmapAlloc> > { };

    /// The map type, with all the pieces in place.
    typedef std::unordered_map<keyType,
      valType,
      std::hash<keyType>,
      std::equal_to<keyType>,
      HL::STLAllocator<std::pair<keyType const, valType>,
		       SourceHeap>> mapType;

    /// The map that maintains the size of each mmapped chunk.
#if TRACK_SIZE
    mapType MyMap;
#endif

  };


  /**
   * @class AlignedMmap
   * @brief Route requests to the one aligned mmap instance.
   * @author Emery Berger <http://www.cs.umass.edu/~emery>
   */

  template <size_t Alignment_,
	    class LockType>
  class AlignedMmap :
    public ExactlyOneHeap<AlignedMmapInstance<Alignment_> > {
  public:
    template <size_t ChunkAlign>
    inline void * mallocChunk (size_t sz, bool huge) {
      return (*this)().template mallocChunk<ChunkAlign> (sz, huge);
    }
    // No lock. AlignedMmapInstance keeps no state of its own (TRACK_SIZE is
    // off): every call is mmap/munmap plus atomic updates to the ownership
    // bitmap, which clears a range's bits BEFORE unmapping it, so a range can
    // only be re-registered after the kernel has handed it out again. The
    // lock this used to take was held across the mmap syscall, which
    // serialized heap growth: 99.9% of acquisitions contended and 30 s of
    // summed waiting in a 0.86 s linux-scalability run at 64 threads.
    // (LockType is kept for interface compatibility.)
  };

}

#endif
