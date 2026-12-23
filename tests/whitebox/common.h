// Shared setup for white-box tests that instantiate Hoard's heap layers
// directly (without interposing malloc).
#pragma once
#include "hoard/hoardheap.h"

#if defined(__APPLE__)
// libhoard.cpp normally defines the ownership bitmap; these tests do not
// link it. (On ELF the header's inline definition suffices.)
namespace Hoard { namespace ownershipdetail {
  __attribute__((visibility("hidden"))) uint64_t bits[kNumWords];
} }
#endif
