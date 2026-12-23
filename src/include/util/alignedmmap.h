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

#include <unordered_map>

#include "heaplayers.h"
#include "mmapalloc.h"
#include "ownershipmap.h"

#define TRACK_SIZE 0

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

  private:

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
