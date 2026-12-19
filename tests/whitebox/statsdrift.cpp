// White-box check of HoardManager's emptiness statistics.
//
// Invariant (formal/lean/HoardFormal/Accounting.lean, formal/tla/HoardHeap.tla):
// a heap's recorded in-use count for a size class equals the number of
// objects that are neither on a superblock freelist nor unallocated, i.e.
//     inUse == sum over owned superblocks of (total - objectsFree)
// where objects parked in a superblock's delayed (cross-thread) free queue
// still count as in use until drained.
//
// The scenario drives a superblock with pending delayed frees into the
// "current" slot through ManageOneSuperblock's slow path, which is where
// the drain used to happen inside HoardSuperblockHeader::malloc() without
// reporting its count. The in-use statistic then over-counted by the number
// of drained objects, forever, so the emptiness threshold fired late or
// never and the heap held on to memory past its blowup bound.

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "common.h"

using namespace Hoard;

static SmallHeap theHeap;   // one per-thread HoardManager, used standalone

static unsigned inUse (size_t sz) {
  unsigned u, a;
  theHeap.getStats (sz, u, a);
  return u;
}

static unsigned groundTruth (const std::vector<void *> & live,
                             const std::vector<SmallSuperblockType *> & sbs) {
  // The recorded count must match the view of the superblocks theHeap
  // currently owns (the emptiness threshold may have moved some to the
  // global heap).
  unsigned u = 0;
  for (auto * s : sbs) {
    if (s->getOwner() == &theHeap) {
      u += s->getTotalObjects() - s->getObjectsFree();
    }
  }
  (void) live;
  return u;
}

int main() {
  const size_t sz = 64;
  std::vector<void *> live;
  std::vector<SmallSuperblockType *> sbs;
  auto track = [&] (void * p) {
    auto * s = SmallSuperblockType::getSuperblock (p);
    bool seen = false;
    for (auto * t : sbs) seen |= (t == s);
    if (!seen) sbs.push_back (s);
    live.push_back (p);
  };

  // Fill the first superblock exactly, plus one object of the next.
  void * p0 = theHeap.malloc (sz);
  track (p0);
  auto * s1 = SmallSuperblockType::getSuperblock (p0);
  const unsigned C = s1->getTotalObjects();
  for (unsigned i = 1; i < C + 1; i++) {
    track (theHeap.malloc (sz));
  }
  if (sbs.size() != 2) { fprintf (stderr, "setup: expected 2 superblocks\n"); return 2; }

  // Free one s1 object locally: s1 (not current) moves off the "full" list.
  theHeap.free (live[0]);

  // Park 100 cross-thread frees in s1's delayed queue.
  for (unsigned i = 1; i <= 100; i++) {
    if (!s1->tryPushDelayedFree (live[i])) { fprintf (stderr, "push failed\n"); return 2; }
  }
  printf ("before: recorded inUse=%u, superblock truth=%u (+100 delayed counted as in use)\n",
          inUse (sz), groundTruth (live, sbs));

  // Exhaust the current superblock so the next malloc takes s1 via the slow
  // path; s1 is reap-exhausted, so its malloc drains the delayed queue.
  // (Allocate until a fresh superblock appears: by then s1 has been current.)
  const size_t before = sbs.size();
  while (sbs.size() == before) {
    track (theHeap.malloc (sz));
  }

  unsigned rec = inUse (sz), truth = groundTruth (live, sbs);
  printf ("after:  recorded inUse=%u, superblock truth=%u\n", rec, truth);
  if (rec != truth) {
    printf ("FAIL: in-use statistic drifted by %d objects\n", (int) rec - (int) truth);
    return 1;
  }
  printf ("PASS\n");
  return 0;
}
