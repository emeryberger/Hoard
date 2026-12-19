// The delayed (cross-thread) free queue must never exceed maxDelayedFrees(),
// however many threads push at once (formal/lean/HoardFormal/DelayedQueue.lean,
// dq_bound). The previous load-check-then-fetch_add let concurrent pushers
// overshoot to max + N - 1. Each round races 16 threads to push into one
// superblock's queue and counts successful pushes.
#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>
#include "common.h"

using namespace Hoard;

int main() {
  static SmallHeap heap;
  const size_t sz = 1024;                 // capacity 255, maxDelayed 64
  const int Threads = 16, Rounds = 300;
  const unsigned cap = 64;
  unsigned worst = 0;
  for (int r = 0; r < Rounds; r++) {
    // A fresh, fully allocated superblock per round: its objects are live,
    // so pushing them is a legitimate cross-thread free, and nothing else
    // touches the superblock while the threads race.
    std::vector<void *> objs;
    SmallSuperblockType * s = nullptr;
    while (!s || objs.size() < s->getTotalObjects()) {
      void * p = heap.malloc (sz);
      auto * ps = SmallSuperblockType::getSuperblock (p);
      if (ps->getObjectsFree() + 1 == ps->getTotalObjects()) { s = ps; objs.clear(); }
      if (ps == s) objs.push_back (p);
    }
    std::atomic<int> go {0};
    std::atomic<unsigned> next {0}, ok {0};
    std::vector<std::thread> ts;
    for (int t = 0; t < Threads; t++) {
      ts.emplace_back ([&] {
        while (!go.load()) {}
        for (;;) {
          unsigned i = next.fetch_add (1);
          if (i >= cap + Threads) break;   // enough attempts to fill past cap
          if (s->tryPushDelayedFree (objs[i])) ok++;
        }
      });
    }
    go = 1;
    for (auto & t : ts) t.join();
    if (ok > worst) worst = ok;
  }
  printf ("max successful pushes in a round: %u (cap %u)\n", worst, cap);
  if (worst > cap) { printf ("FAIL: delayed queue overshot its cap\n"); return 1; }
  printf ("PASS\n");
  return 0;
}
