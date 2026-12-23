// Lock-free remote-free protocol (HOARD_LOCKFREE_REMOTE): remote frees are
// reclaimed promptly even though the owner never allocates again
// (formal/tla/HoardDelegation.tla, Prompt). This is what the unbounded
// lock-free queue reverted in d738f62 got wrong.
//
// The main thread allocates from a heap and then goes idle; other threads
// free the objects concurrently through RedirectFree::free. Afterwards the
// superblocks must show:
//   * when every object was freed: nothing pending (the would-empty
//     trigger);
//   * when some objects stay live: fewer than notifyThreshold() pending per
//     superblock.
// Pending is measured per superblock, wherever it now lives.
#define HOARD_LOCKFREE_REMOTE 1
#include <atomic>
#include <map>
#include <cstdio>
#include <thread>
#include <vector>
#include "common.h"

using namespace Hoard;

static int check (const char * what, size_t sz, size_t n, int keepEvery, int freers) {
  // The per-thread heap layer itself (so its statistics are reachable);
  // frees go through RedirectFree::free exactly as in the allocator.
  static LockMallocHeap<SmallHeap> heaps[4];
  static int next = 0;
  auto & heap = heaps[next++];
  std::vector<void *> objs, keep;
  for (size_t i = 0; i < n; i++) {
    void * p = heap.malloc (sz);
    if (keepEvery && i % keepEvery == 0) keep.push_back (p);
    else objs.push_back (p);
  }
  // The owner (this thread) is now idle. Free everything else remotely.
  std::atomic<size_t> idx {0};
  std::vector<std::thread> ts;
  for (int t = 0; t < freers; t++) {
    ts.emplace_back ([&] {
      for (size_t i; (i = idx.fetch_add (1)) < objs.size(); ) {
        RedirectFree<LockMallocHeap<SmallHeap>, SmallSuperblockType>::free (objs[i]);
      }
    });
  }
  for (auto & t : ts) t.join();

  // Per-superblock ground truth, wherever the superblock now lives (the
  // heap may have handed it to the global heap): objects not yet reclaimed
  // = (total - live) - objectsFree.
  std::map<SmallSuperblockType *, unsigned> liveIn;
  for (auto * p : objs) liveIn[SmallSuperblockType::getSuperblock (p)] += 0;
  for (auto * p : keep) liveIn[SmallSuperblockType::getSuperblock (p)]++;
  unsigned worst = 0, total = 0, T = 0, pendingAll = 0;
  for (auto & [s, live] : liveIn) {
    total = s->getTotalObjects();
    T = total / 8 + 1 < 64 ? total / 8 + 1 : 64;
    const unsigned pending = (total - live) - s->getObjectsFree();
    pendingAll += pending;
    if (pending > worst) worst = pending;
  }
  const unsigned bound = keepEvery ? T - 1 : 0;
  printf ("%-20s size %5zu: %zu superblocks, %u objects pending in all, worst %u per superblock (bound %u)\n",
          what, sz, liveIn.size(), pendingAll, worst, bound);
  if (worst > bound) {
    printf ("FAIL: remote frees left unreclaimed behind an idle owner\n");
    return 1;
  }
  return 0;
}

int main() {
  int fail = 0;
  fail |= check ("all freed", 64, 200000, 0, 8);
  fail |= check ("all freed", 1024, 20000, 0, 8);
  fail |= check ("1 in 50 kept live", 80, 200000, 50, 8);
  fail |= check ("1 in 50 kept live", 4096, 5000, 50, 8);
  printf (fail ? "FAIL\n" : "PASS\n");
  return fail;
}
