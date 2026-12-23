// prodcons: producer-consumer stress test for cross-thread (remote) frees.
//
// P producers allocate objects and hand them through single-producer /
// single-consumer rings to C consumers, which touch and free them. Every
// free is therefore a REMOTE free: the object belongs to a superblock owned
// by the producer's heap. Producer i feeds consumer i % C, so C < P gives
// fan-in (several producers' memory freed by one thread).
//
// Two phases:
//
//  1. throughput: each producer streams <objects> allocations; reports
//     millions of (malloc+free) pairs per second.
//
//  2. idle owner (unless <idle-objects> is 0): each producer allocates a
//     working set of <idle-objects> objects, hands it ALL over, and then
//     goes idle -- alive, but never allocating again. Once the consumers
//     have freed everything, resident memory is sampled while the producers
//     are still idle. An allocator that reclaims remote frees only when the
//     owner next allocates keeps this memory stranded; one that reclaims
//     promptly returns it.
//
// Resident memory is phys_footprint on macOS and Rss - LazyFree on Linux
// (memory released with MADV_FREE is not resident in any useful sense).
//
// usage: prodcons <producers> <consumers> <objects> <min-size> <max-size>
//                 [idle-objects] [ring-capacity]
// e.g.   prodcons 8 8 10000000 16 256 2000000 1024

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>
#endif
#include <sys/resource.h>

static size_t currentRSS() {
#if defined(__APPLE__)
  // phys_footprint is what Activity Monitor reports and what
  // MADV_FREE_REUSABLE lowers (plain resident_size does not drop until
  // memory pressure).
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info (mach_task_self(), TASK_VM_INFO, (task_info_t) &info, &count) == KERN_SUCCESS) {
    return (size_t) info.phys_footprint;
  }
  return 0;
#elif defined(__linux__)
  // Rss minus LazyFree: MADV_FREE'd pages stay counted in Rss until the
  // kernel is under memory pressure, but they are already given back.
  size_t rssKB = 0, lazyKB = 0;
  FILE * f = fopen ("/proc/self/smaps_rollup", "r");
  if (f) {
    char line[256];
    while (fgets (line, sizeof line, f)) {
      unsigned long v;
      if (sscanf (line, "Rss: %lu kB", &v) == 1) rssKB = v;
      else if (sscanf (line, "LazyFree: %lu kB", &v) == 1) lazyKB = v;
    }
    fclose (f);
  }
  return (rssKB - (lazyKB < rssKB ? lazyKB : rssKB)) * 1024;
#else
  return 0;
#endif
}

static size_t peakRSS() {
  struct rusage ru;
  getrusage (RUSAGE_SELF, &ru);
#if defined(__APPLE__)
  return (size_t) ru.ru_maxrss;          // bytes
#else
  return (size_t) ru.ru_maxrss * 1024;   // KB
#endif
}

// Bounded SPSC ring. Indices on separate cache lines.
class Ring {
public:
  explicit Ring (size_t cap) : _cap (cap), _buf (new void * [cap]) {}
  ~Ring() { delete [] _buf; }
  bool push (void * p) {
    auto t = _tail.load (std::memory_order_relaxed);
    if (t - _headCache == _cap) {
      _headCache = _head.load (std::memory_order_acquire);
      if (t - _headCache == _cap) return false;
    }
    _buf[t % _cap] = p;
    _tail.store (t + 1, std::memory_order_release);
    return true;
  }
  bool pop (void *& p) {
    auto h = _head.load (std::memory_order_relaxed);
    if (h == _tailCache) {
      _tailCache = _tail.load (std::memory_order_acquire);
      if (h == _tailCache) return false;
    }
    p = _buf[h % _cap];
    _head.store (h + 1, std::memory_order_release);
    return true;
  }
private:
  const size_t _cap;
  void ** const _buf;
  alignas(128) std::atomic<size_t> _tail {0};
  size_t _headCache = 0;
  alignas(128) std::atomic<size_t> _head {0};
  size_t _tailCache = 0;
};

struct alignas(128) Counter { std::atomic<size_t> v {0}; };

static inline uint64_t xorshift (uint64_t & s) {
  s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s;
}

int main (int argc, char * argv[]) {
  if (argc < 6) {
    fprintf (stderr, "usage: %s <producers> <consumers> <objects> <min-size> <max-size> [idle-objects] [ring-capacity]\n", argv[0]);
    return 1;
  }
  const int P = atoi (argv[1]);
  const int C = atoi (argv[2]);
  const size_t N = strtoull (argv[3], nullptr, 10);
  const size_t minSz = strtoull (argv[4], nullptr, 10);
  const size_t maxSz = strtoull (argv[5], nullptr, 10);
  const size_t idleN = (argc > 6) ? strtoull (argv[6], nullptr, 10) : 0;
  const size_t cap = (argc > 7) ? strtoull (argv[7], nullptr, 10) : 1024;
  if (P < 1 || C < 1 || C > P || minSz < 1 || maxSz < minSz) {
    fprintf (stderr, "need 1 <= consumers <= producers and 1 <= min <= max\n");
    return 1;
  }

  std::vector<Ring *> rings;
  for (int i = 0; i < P; i++) rings.push_back (new Ring (cap));

  // Phase control.
  std::atomic<int> phase {0};            // 0 = throughput, 1 = idle fill
  std::atomic<int> producersDone {0};    // producers finished current phase
  std::atomic<bool> releaseProducers {false};
  std::vector<Counter> consumed (C);
  std::atomic<uint64_t> checksum {0};

  auto producer = [&] (int id) {
    uint64_t seed = 0x9E3779B97F4A7C15ULL * (uint64_t) (id + 1);
    Ring & r = *rings[id];
    auto produce = [&] (size_t count) {
      for (size_t i = 0; i < count; i++) {
        size_t sz = minSz + (size_t) (xorshift (seed) % (maxSz - minSz + 1));
        auto * p = (unsigned char *) malloc (sz);
        p[0] = (unsigned char) sz;
        p[sz - 1] = (unsigned char) id;
        while (!r.push (p)) {
          std::this_thread::yield();
        }
      }
    };
    produce (N);
    producersDone.fetch_add (1);
    while (phase.load() == 0) std::this_thread::yield();
    if (idleN) {
      // Allocate the whole working set first, so it is all live at once,
      // then hand it over.
      std::vector<void *> ws;
      ws.reserve (idleN);
      for (size_t i = 0; i < idleN; i++) {
        size_t sz = minSz + (size_t) (xorshift (seed) % (maxSz - minSz + 1));
        auto * p = (unsigned char *) malloc (sz);
        p[0] = (unsigned char) sz;
        ws.push_back (p);
      }
      for (auto * p : ws) {
        while (!r.push (p)) {
          std::this_thread::yield();
        }
      }
    }
    producersDone.fetch_add (1);
    // Idle owner: alive, never allocating again, until released.
    while (!releaseProducers.load()) {
      std::this_thread::sleep_for (std::chrono::milliseconds (1));
    }
  };

  auto consumer = [&] (int id) {
    uint64_t sum = 0;
    size_t n = 0;
    for (;;) {
      bool any = false;
      for (int p = id; p < P; p += C) {
        void * obj;
        // Drain in bursts so one ring does not starve the others.
        for (int k = 0; k < 64 && rings[p]->pop (obj); k++) {
          sum += ((unsigned char *) obj)[0];
          free (obj);
          n++;
          any = true;
        }
      }
      if (any) {
        consumed[id].v.store (n, std::memory_order_relaxed);
        continue;
      }
      if (phase.load() == 2) break;
      std::this_thread::yield();
    }
    consumed[id].v.store (n, std::memory_order_relaxed);
    checksum.fetch_add (sum);
  };

  auto totalConsumed = [&] () {
    size_t t = 0;
    for (auto & c : consumed) t += c.v.load (std::memory_order_relaxed);
    return t;
  };

  const size_t rssStart = currentRSS();
  std::vector<std::thread> threads;
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < C; i++) threads.emplace_back (consumer, i);
  for (int i = 0; i < P; i++) threads.emplace_back (producer, i);

  // Phase 1: throughput.
  while (totalConsumed() < N * (size_t) P) std::this_thread::yield();
  auto t1 = std::chrono::steady_clock::now();
  const size_t rssAfterStream = currentRSS();

  // Phase 2: idle owners.
  phase.store (1);
  size_t rssIdlePeak = 0, rssIdle = 0;
  if (idleN) {
    while (totalConsumed() < (N + idleN) * (size_t) P) {
      std::this_thread::yield();
    }
    while (producersDone.load() < 2 * P) std::this_thread::yield();
    // Everything has been freed; producers are alive and idle. Give a
    // background reclaimer, if the allocator has one, a moment.
    std::this_thread::sleep_for (std::chrono::milliseconds (200));
    rssIdle = currentRSS();
  }
  phase.store (2);
  rssIdlePeak = peakRSS();
  releaseProducers.store (true);
  for (auto & t : threads) t.join();

  const double secs = std::chrono::duration<double> (t1 - t0).count();
  const double mops = (double) (N * (size_t) P) / secs / 1e6;
  printf ("prodcons P=%d C=%d objects=%zu size=[%zu,%zu] ring=%zu\n",
          P, C, N, minSz, maxSz, cap);
  printf ("throughput: %.2f M malloc/free pairs per second (%.3f s)\n", mops, secs);
  printf ("rss: start %.1f MB, after stream %.1f MB, peak %.1f MB",
          rssStart / 1048576.0, rssAfterStream / 1048576.0, rssIdlePeak / 1048576.0);
  if (idleN) {
    printf (", all freed with idle owners %.1f MB (%zu objects/producer)",
            rssIdle / 1048576.0, idleN);
  }
  printf ("\nchecksum %llu\n", (unsigned long long) checksum.load());
  return 0;
}
