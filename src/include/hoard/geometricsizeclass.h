// -*- C++ -*-

/*

  The Hoard Multiprocessor Memory Allocator
  www.hoard.org

  Author: Emery Berger, http://www.emeryberger.com
  Copyright (c) 1998-2020 Emery Berger

  See the LICENSE file at the top-level directory of this
  distribution and at http://github.com/emeryberger/Hoard.

*/

#ifndef HOARD_GEOMETRIC_SIZECLASS_H
#define HOARD_GEOMETRIC_SIZECLASS_H

#include <cmath>
#include <cstdlib>
#include <cassert>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wself-assign"
#endif

#include <heaplayers.h>

namespace Hoard {

  // Helper function to statically compute integer logarithms.
  template <size_t BaseNumerator,
	    size_t BaseDenominator,
	    size_t Value>
  class ilog;

  template <size_t BaseNumerator, size_t BaseDenominator>
  class ilog<BaseNumerator, BaseDenominator, 1> {
  public:
    enum { VALUE = 0 };
  };


  template <size_t BaseNumerator,
	    size_t BaseDenominator,
	    size_t Value>
  class ilog {
  public:
    enum { VALUE = 1 + ilog<BaseNumerator,
	   BaseDenominator,
	   (Value * BaseDenominator) / BaseNumerator>::VALUE };
  };

  /// @class GeometricSizeClass
  /// @brief Manages geometrically-increasing size classes.

  template <size_t MaxOverhead = 20,  // Percent internal fragmentation
	    size_t Alignment = 16>   // Minimum required alignment.
  class GeometricSizeClass {
  public:

    GeometricSizeClass()
    {
      assert (test());
    }

    /// Return the size class for a given size.
    /// Uses CLZ to approximate the class from the bit position, then a
    /// short linear scan (at most ~5 entries) instead of full binary search.
    static int size2class (const size_t sz) {
#if defined(__GNUC__) || defined(__clang__)
      if (sz <= Alignment) return 0;
      // Get the starting class for this bit position.
      int bit = 63 - __builtin_clzll(sz);
      int start = classForBit(bit);
      // Linear scan from the approximate starting point (bounded by ~5 iterations).
      while (start < NUM_SIZECLASSES - 1 && c2s(start) < sz) {
	start++;
      }
      assert (c2s(start) >= sz);
      assert ((start == 0) || (c2s(start-1) < sz));
      return start;
#else
      // Fallback: binary search for compilers without __builtin_clzll.
      int left  = 0;
      int right = NUM_SIZECLASSES - 1;
      while (left < right) {
	int mid = (left + right)/2;
	if (c2s(mid) < sz) {
	  left = mid + 1;
	} else {
	  right = mid;
	}
      }
      assert (c2s(left) >= sz);
      assert ((left == 0) || (c2s(left-1) < sz));
      return left;
#endif
    }

    /// Return the maximum size for a given size class.
    static size_t constexpr class2size (const int cl) {
      return c2s (cl);
    }

#if defined(__LP64__) || defined(_LP64) || defined(_WIN64) || defined(__x86_64__)
    // The maximum size of an object, in 64-bit land.
    enum { MaxObjectSize = (1UL << 31) };
#else
    // The maximum size of an object for 32-bit architectures.
    enum { MaxObjectSize = (1UL << 25) };
#endif

  private:

    /// Verify that this class is working properly.
    static bool test() {
      // Iterate just up to 1MB for now.
      for (size_t sz = Alignment; sz < 1048576; sz += Alignment) {
	int cl = size2class (sz);
	if (sz > class2size(cl)) {
	  assert (sz <= class2size(cl));
	  return false;
	}
      }
      for (int cl = 0; cl < NUM_SIZECLASSES; cl++) {
	size_t sz = class2size (cl);
	if (cl != size2class(sz)) {
	  assert (cl == size2class(sz));
	  return false;
	}
      }
      return true;
    }

    /// The total number of size classes.
    enum { NUM_SIZECLASSES = ilog<100+MaxOverhead,
	   100,
	   MaxObjectSize>::VALUE };

    /// The tables, computed at compile time. They used to be function-local
    /// statics built on first use, so every c2s() call -- several per
    /// size2class -- paid a guard check and a store, which made size2class
    /// the top cost of large-object malloc/free on macOS.
    struct Tables {
      size_t sizes[NUM_SIZECLASSES];
      int forBit[64];
    };

    /// Each class is base = 1 + MaxOverhead/100 times the previous one,
    /// rounded down to the alignment, then bumped by the alignment until the
    /// ratio reaches base. Exact integer arithmetic. It reproduces the
    /// former floating-point construction exactly for the classes Hoard uses
    /// (<20, 16>); for bases not exact in binary (e.g. 1.14) the old code
    /// could misjudge a ratio of exactly base and skip a class.
    static constexpr Tables makeTables() {
      Tables t {};
      size_t sz = Alignment;
      for (int i = 0; i < NUM_SIZECLASSES; i++) {
	t.sizes[i] = sz;
	size_t newSz = sz + (sz * MaxOverhead) / 100;
	newSz -= newSz % Alignment;
	while (newSz * 100 < sz * (100 + MaxOverhead)) {
	  newSz += Alignment;
	}
	sz = newSz;
      }
      // For each bit position, the first class whose max size is >= 2^bit.
      for (int b = 0; b < 64; b++) {
	const size_t target = (size_t) 1 << b;
	int cl = 0;
	while (cl < NUM_SIZECLASSES - 1 && t.sizes[cl] < target) {
	  cl++;
	}
	t.forBit[b] = cl;
      }
      return t;
    }

    static constexpr Tables _tables = makeTables();

    static constexpr int classForBit (int bit) {
      return _tables.forBit[bit];
    }

    /// The maximum size for a given size class.
    static constexpr size_t c2s (int cl) {
      return _tables.sizes[cl];
    }

  };

}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif

