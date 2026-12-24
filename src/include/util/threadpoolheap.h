// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

#ifndef HOARD_THREADPOOLHEAP_H
#define HOARD_THREADPOOLHEAP_H

#include <atomic>
#include <cassert>

#if defined(__linux__)
#include <sched.h>
#elif defined(__APPLE__)
#include <pthread.h>
#endif

#include "heaplayers.h"
#include "array.h"

#ifndef HOARD_HEAP_QUARANTINE
#define HOARD_HEAP_QUARANTINE 8
#endif
//#include "cpuinfo.h"

namespace Hoard {

  template <int NumThreads,
	    int NumHeaps,
	    class PerThreadHeap_>
  class ThreadPoolHeap : public PerThreadHeap_ {
  public:
    
    typedef PerThreadHeap_ PerThreadHeap;
    
    enum { MaxThreads = NumThreads };
    enum { NumThreadsMask = NumThreads - 1};
    enum { NumHeapsMask = NumHeaps - 1};
    
    enum { MaxHeaps = NumHeaps };
    
    ThreadPoolHeap()
    {
      static_assert((NumHeaps & NumHeapsMask) == 0,
		    "Number of heaps must be a power of two.");
      static_assert((NumThreads & NumThreadsMask) == 0,
		    "Number of threads must be a power of two.");
    
      // Note: The tidmap values should be set externally.
      int j = 0;
      for (int i = 0; i < NumThreads; i++) {
	setTidMap(i, j % NumHeaps);
	j++;
      }
    }
    
    inline PerThreadHeap& getHeap (void) {
#if !defined(HOARD_DISABLE_CPU_HEAP_SELECTION)
#if defined(__linux__)
      // Use CPU-based selection for NUMA locality.
      // Threads on the same CPU use the same heap, reducing cross-node traffic.
      int cpu = sched_getcpu();
      if (cpu >= 0) {
        return _heap(cpu & NumHeapsMask);
      }
#elif defined(__APPLE__)
      // pthread_cpu_number_np is available since macOS 11.0 and is very fast
      // (~2ns, no syscall - reads from thread-local commpage).
      size_t cpu;
      if (pthread_cpu_number_np(&cpu) == 0) {
        return _heap(static_cast<int>(cpu) & NumHeapsMask);
      }
#endif
#endif
      // Fallback: hash thread ID to heap
      auto tid = HL::CPUInfo::getThreadId();
      auto heapno = _tidMap(tid & NumThreadsMask);
      return _heap(heapno);
    }

    /// Assign a home heap for a new thread's TLAB. The TLAB refills
    /// exclusively from its home heap for its whole lifetime, which
    /// gives every thread a STABLE ownership identity: the TLAB free
    /// path compares superblock owners against the home heap to
    /// classify frees as local or foreign, and that predicate must not
    /// shift when the scheduler moves the thread between CPUs (a
    /// CPU-keyed heap would reclassify the thread's entire working set
    /// on every migration and churn it through remote frees).
    ///
    /// Heaps are handed out as threads come and go: releaseHomeHeap() puts
    /// a dead thread's heap at the back of a FIFO, and a new thread takes
    /// the heap released longest ago once more than HOARD_HEAP_QUARANTINE
    /// are waiting (else a never-used heap, while any remain). Concurrently
    /// live threads get distinct heaps, and a program that keeps replacing
    /// its threads uses about live + quarantine heaps rather than all of
    /// them. Plain round-robin spread such a program over all NumHeaps
    /// heaps, each holding partly used superblocks of every class it had
    /// touched (mstress, 16 threads replaced 20 times, ~2.6MB live: peak
    /// RSS 154MB -> 74MB; larson 16-4096B 64 threads 660MB -> 507MB).
    ///
    /// The quarantine matters: a dead thread's successor (larson hands its
    /// blocks over) frees them back into the dead thread's heap for a
    /// while, and a heap reused at once had a new thread allocating from
    /// superblocks under that remote-free traffic (larson 0.67x at every
    /// thread count). With every heap held, heaps are shared round-robin.
    inline PerThreadHeap& assignHomeHeap() {
      Pool& p = pool();
      p.lock.lock();
      int i;
      if ((p.released > HOARD_HEAP_QUARANTINE) || ((p.fresh >= NumHeaps) && (p.released > 0))) {
	// Reuse the heap released longest ago.
	i = p.ring[p.head];
	p.head = (p.head + 1) % NumHeaps;
	p.released--;
      } else if (p.fresh < NumHeaps) {
	i = p.fresh++;
      } else {
	// Every heap is held by a live thread: share, round-robin.
	i = (int) (p.next++ & NumHeapsMask);
      }
      p.refs[i]++;
      p.lock.unlock();
      return _heap(i);
    }

    /// The thread holding h as its home heap is going away.
    inline void releaseHomeHeap (PerThreadHeap& h) {
      const int i = (int) (&h - &_heap(0));
      assert ((i >= 0) && (i < NumHeaps));
      Pool& p = pool();
      p.lock.lock();
      assert (p.refs[i] > 0);
      if (--p.refs[i] == 0) {
	p.ring[(p.head + p.released) % NumHeaps] = i;
	p.released++;
      }
      p.lock.unlock();
    }
    
    inline void * malloc (size_t sz) {
      return getHeap().malloc (sz);
    }
    
    inline void free (void * ptr) {
      getHeap().free (ptr);
    }
    
    inline void clear() {
      getHeap().clear();
    }
    
    inline size_t getSize (void * ptr) {
      return PerThreadHeap::getSize (ptr);
    }
    
    void setTidMap (int index, int value) {
      assert ((value >= 0) && (value < MaxHeaps));
      _tidMap(index) = value;
    }
    
    int getTidMap (int index) const {
      return _tidMap(index); 
    }
    
    void setInusemap (int index, int value) {
      _inUseMap(index) = value;
    }
    
    int getInusemap (int index) const {
      return _inUseMap(index);
    }
    
    
  private:

    /// Home-heap bookkeeping. Constant-initialized (zerofill): threads may
    /// be assigned heaps before any dynamic initializer runs.
    /// Taken only at thread creation and exit.
    struct PoolLock {
      std::atomic_flag f;
      void lock() {
	while (f.test_and_set (std::memory_order_acquire)) {
	  while (f.test (std::memory_order_relaxed)) {}
	}
      }
      void unlock() { f.clear (std::memory_order_release); }
    };
    struct Pool {
      PoolLock lock;
      int fresh;              // heaps [fresh, NumHeaps) never assigned
      int head;               // oldest entry of ring
      int released;           // entries in ring: unheld, in release order
      unsigned int next;      // round-robin cursor once all are held
      int refs[NumHeaps];     // live threads holding each heap
      int ring[NumHeaps];
    };
    static Pool& pool() {
      constinit static Pool p {};
      return p;
    }

    /// Which heap is assigned to which thread, indexed by thread.
    Array<MaxThreads, int> _tidMap;
    
    /// Which heap is in use (a reference count).
    Array<MaxHeaps, int> _inUseMap;
    
    /// The array of heaps we choose from.
    Array<MaxHeaps, PerThreadHeap> _heap;
    
  };
  
}

#endif
