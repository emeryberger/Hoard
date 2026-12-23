# Formal models of Hoard

Two complementary developments:

- **TLA+ (`tla/`)**: the concurrency protocol. Locks, superblock ownership
  transfer, the lock-free delayed-free queue. Model-checked with TLC.
- **Lean 4 (`lean/`)**: the arithmetic. The emptiness threshold, the blowup
  (memory-consumption) bound, statistics accounting, the delayed-queue cap
  for any number of threads, and the TLAB's capacity. Machine-checked
  proofs, core Lean only (no Mathlib), no `sorry`.

The C++ the models describe is named in each file's header comment. Each
bug the models found has a counterexample in the model and a white-box
reproducer in `tests/whitebox/` that fails on the old code and passes on the
fixed code.

## Running

```sh
# Lean (toolchain pinned in lean/lean-toolchain; builds in seconds)
cd formal/lean && lake build

# TLA+ (needs tla2tools.jar: https://github.com/tlaplus/tlaplus/releases)
cd formal/tla
java -cp tla2tools.jar tlc2.TLC -workers auto -config MCHoardLocking_Safety.cfg MCHoardLocking.tla
java -cp tla2tools.jar tlc2.TLC -workers auto -config MCHoardLockingLive.cfg     MCHoardLockingLive.tla
java -cp tla2tools.jar tlc2.TLC -workers auto -config MCHoardLocking_ShippedPush.cfg MCHoardLocking.tla  # expect DelayedBound violation

# White-box tests against the real headers
cmake -B build-wb -S tests/whitebox -DHEAP_LAYERS_DIR=<Heap-Layers checkout> && cmake --build build-wb
for t in statsdrift threshold delayedcap; do build-wb/$t; done
```

## What is proved / checked

| Property | Where | Result |
|---|---|---|
| Freelist and emptiness-list mutations are race-free: at most one thread per superblock, always holding the lock of its *current* owner | `HoardLocking.tla` `RaceFree` | holds |
| Ownership moves only while one thread holds both the old and new owner's locks, so `lock(o); owner(s) == o` pins a superblock | `OwnerChangeSafe` | holds |
| Deadlock freedom: locks are only taken in the order superblock < per-thread heap < global heap, with at most one per-thread heap lock held | `LockOrder` | holds |
| Every malloc/free/freeMany completes, including the ownership-retry loop (no deadlock or livelock; strong fairness, bounded moves) | `Termination` (2-thread instance) | holds |
| Delayed queue never exceeds `maxDelayedFrees()` | `DelayedBound` (TLC); `DelayedQueue.lean` `dq_bound`, **any number of threads** | fixed code: holds; shipped: **violated** |
| Recorded in-use count == Σ (total − objectsFree) over owned superblocks | `Accounting.lean` `astep_preserves` | fixed code: holds; shipped: **violated** |
| Per-heap bound `7a ≤ 8u + 7K + 15c` after every operation (the extra `8c`: the owner's refill drain skips the test, and its slack is confined to the current superblock) | `HeapBound.lean` `reachable_inv`, `inv_bound` | holds; the exact `7(K + c)` bound is not inductive under that drain (`untested_drain_exceeds_exact_bound`) |
| Program-level blowup: `4a ≤ 8(live + TLAB) + 7K + 15c` for every size class, charging delayed-queue objects as waste | `program_bound_classes` | holds |
| Hoard's theorem, P heaps + global heap: memory ever mapped `7c·M ≤ 8·U_max + P(7K + 15c)` | `system_bound` | holds |
| Threshold predicate evaluated without overflow | `Threshold.lean` `shipped_overflow` | shipped: **wraps at 2^29 objects** |
| TLAB capacity: `bytes ≤ T(1 + N/8)`, i.e. ≤ 96MB per thread at the 16MB cap with all N = 40 classes cached (56MB with N = 20) | `TLAB.lean` `tlab_bound_hoard` | holds; the documented `bytes ≤ T` is false (`refill_exceeds`) |
| Size-class table: 40 classes, all 16-aligned, ≥ 7 objects per superblock, delayed cap ≤ 3/8 of a superblock | `SizeClasses.lean` | holds (by `decide`) |

## Bugs found (all fixed on this branch)

1. **Emptiness statistics drift** (`hoardsuperblockheader.h`). `HoardSuperblockHeader::malloc()`
   drained the delayed-free queue itself and threw the count away. HoardManager's
   in-use statistic then over-counted by every object drained there,
   permanently, so the emptiness threshold fired late or never, and the heap kept
   memory past its blowup bound. Fix: ManageOneSuperblock drains when it installs a
   superblock and reports the count (`takeDrained`); `getObject` subtracts it.
   Reproducer: `tests/whitebox/statsdrift.cpp` (drift of exactly the 100 drained objects).
2. **Delayed-queue cap was not a cap** (`tryPushDelayedFree`). The pusher did a load-check
   and *then* a `fetch_add`, so N concurrent pushers overshoot to `max + N − 1`.
   Fix: reserve with `fetch_add`, back out on failure. Reproducer:
   `tests/whitebox/delayedcap.cpp` (66 of 64 on the old code).
3. **Release ran once, not until the invariant held** (`slowPathFree`). `freeMany` drops `u` by
   up to 64 at once and tested the threshold once. A delayed-queue drain lowers `u`
   with no test at all. And the superblock given away can be the nearly-full current
   one. Any of these can leave the heap below the threshold indefinitely. Fix:
   `slowPathFree` loops while the threshold is crossed (it terminates, because an
   empty heap is never below it), and `getObject` runs the test after the owner's
   refill drain too. An earlier revision left that one drain untested, because
   testing it made a heap give away the superblock it was refilling from and fetch
   it straight back (see "Superblock ping-pong" below). With real sharding (bug 8)
   the test costs nothing measurable (rptest at 16/64 threads: 2.6/6.7 s with or
   without it), so it was restored. `HeapBound.lean` still models the untested drain
   (`drainCur`, charged `+8c`); that model is a superset of the code's behaviours,
   so its bound holds for the code.
4. **32-bit overflow in the threshold** (`hoardThresholdFunctionClass`). `8*u` and `7*a`
   were `unsigned int`, so they wrap once a heap holds 2^29 objects of one class
   (8 GiB of 16-byte objects), and a nearly full heap looks nearly empty. Fix: 64-bit
   arithmetic. Reproducer: `tests/whitebox/threshold.cpp`.
5. **Data race on `_owner`** (`hoardsuperblockheader.h`). RedirectFree and the TLAB read it with
   no lock while owners write it under theirs: undefined behaviour under the C++
   memory model. The TLA+ model's atomic-read assumption is only sound if it is
   atomic. Fix: `std::atomic`, relaxed (the owner-lock recheck supplies ordering).
6. **OOM registered address 0 as Hoard's** (`alignedmmap.h`). When `mmap` failed,
   `nullptr` passed the alignment check and `[0, sz)` was written into the ownership
   bitmap, so `xxowns()` claimed low addresses forever. Fix: check for null first.
7. **Wrong TLAB bound in the documentation** (`tlab.h`). `_localHeapBytes ≤ _adaptiveThreshold` does
   not hold, because refill adds up to T/8 to an empty bin without checking headroom. The
   true bound, now proved and documented, is T(1 + N/8): 3.5 × T with the 20 classes up
   to 1KB, 6 × T now that all 40 classes are cached (`HOARD_TLAB_MAX_OBJECT`).

8. **Global-heap shards collapsed** (`shardedglobalheap.h`). The shard was
   `getThreadId() % 64`, and `getThreadId()` is `pthread_self() >> 12`. Thread
   stacks are multiples of 64 pages (8MB on glibc, 512KB on macOS), so 64 threads
   landed on 7 distinct shards on Linux and 16 on macOS (an assertion-build rptest
   had every thread on shard 63). Found while chasing a hang in the assertion build
   (below). Fix: shards are assigned round-robin when each per-thread heap's
   `ShardedGlobalHeap` is constructed, plus per-shard, per-class availability hints
   so the miss path skips empty shards without locking them (2.0M → 5.4K shard-lock
   acquisitions in an 8-thread linux-scalability run). A hint never under-counts:
   `put` increments before inserting and `get` decrements after removing, since a
   false zero would map fresh memory while reusable superblocks sit in the global
   heap.

### Superblock ping-pong (a regression in an earlier revision of this branch)

Fixes 1 and 3 together made Hoard much slower at high thread counts (rptest at 64
threads: 249s vs 25s on the main branch). Honest accounting (fix 1) means a
consumer thread that drains remote frees really does see its `u` drop, and the
post-drain test (the first version of fix 3) then gave away the superblock it was
refilling from, only to fetch it straight back on the next refill. With the shards
collapsed (bug 8) every such round trip contended on one lock. The fix has two
parts: no test after the owner's refill drain (the `getObject` change above; the
blowup proof now charges one superblock per class for it), and real sharding. Real
sharding turned out to be sufficient on its own, and the post-drain test was later
restored (fix 3 above).
Bisection on a 192-core Linux host (rptest, 32 threads, 5 runs): main branch 8–10s,
earlier revision 21–43s, with the shard fix 10–11s.

## Deliberate deviation, documented, not changed

The shipped threshold computes `a - K` as an unsigned 64-bit subtraction. When
`a < K` it wraps, so the slack test always passes and a heap with less than
K = 2 superblocks' worth of a class releases on the 7/8 test alone. The paper
instead lets a heap keep K of slack (`shipped_ne_paper`). Both satisfy the
blowup bound (`not_crossed_bound`, `not_paperCrossed_bound`). The shipped
variant retains less memory but can bounce a superblock through the global heap
when a thread's live set hovers around one superblock. The fixed C++ keeps the
shipped behaviour and spells it out (`A < K ||`). Switching to the paper's
predicate is a policy and performance choice, separate from these fixes.

## Modelling assumptions

- TLA+ treats each read and write of `owner(s)` and of the delayed counter as
  atomic, and the CAS push loop and `popAll` as single atomic steps. Bug 5 is what
  makes the first of these true in C++.
- Model sizes: safety uses 3 threads, 2 per-thread heaps, 2 superblocks, cap 1,
  ≤ 3 ownership moves, and symmetry over the two threads that share a home heap
  (783,481,931 distinct states, exhaustive, about 37 min on a 192-core host). Liveness
  uses 2 threads and ≤ 2 moves (2,359,894 states, exhaustive). The Lean delayed-queue
  proof covers every number of threads.
- The Lean heap model is per size class and abstracts superblocks to in-use counts
  (`Accounting.lean` justifies the abstraction: the recorded count equals the
  superblocks' own). It does not model cross-class reuse of empty superblocks,
  which Hoard does not do; its bound is per class, and purge-on-empty is what bounds RSS
  across classes.

## Lock-free remote frees (`tla/HoardDelegation.tla`, `-DHOARD_LOCKFREE_REMOTE=1`)

A model of the opt-in protocol in `RedirectFree::free`, `HoardManager::unlock` / `processNotify` and `HoardSuperblockHeader::pushRemoteFree`. A remote free never waits for a lock:

1. It pushes the object onto its superblock's lock-free list.
2. Once at least `T` frees are pending (or the superblock would become empty), the freer that wins the superblock's flag CAS pushes the superblock onto its owner heap's lock-free notify list.
3. That freer then *tries* to take the owner's lock. If it gets it, it processes the list and releases.

Every release of every heap lock, per-thread and global shard alike, runs the same procedure: process the list, release, help the heaps it forwarded entries to (try-lock only), then re-check the list. The re-check closes the lost-wakeup window. Only a heap's own users ever wait for its lock.

**Deferred help** (`-DHOARD_EXP_DEFER_HELP=<slots>`). Step 3 is a remote lock acquisition on most notifies when the owner is busy, and a busy owner's own next release would do the work anyway. So the freer instead records the owner's *unlock epoch*, which every release bumps under the lock before its release fence, in one of `Slots` per-thread slots. When that slot is reused (`Slots` notifies later), or at thread exit, the freer helps only if the epoch has not moved. If it has moved, some release began after the push, and that release's re-check saw it (the same Dekker argument as a failed try-lock). A thread that blocks forever can hold back at most `Slots` superblocks. The model gives each thread a set of deferrals `[h, s, moved]`; every release of `h` sets `moved`.

Properties checked:
- `Prompt`: once every thread is idle, every superblock has fewer than `T` unprocessed remote frees. The reverted unbounded queue (d738f62) lacked this.
- `RaceFree`: a superblock's freelist is mutated only by the holder of its owner heap's lock, one thread at a time.
- `OneList`: a superblock is never on two notify lists at once. The link is intrusive, so a double push would corrupt it.
- `WaitOrder`: threads only wait for their home heap's lock while holding nothing, or for a global shard's lock while not holding it, and a global-shard holder never waits. So there is no deadlock.
- `TokensMatchFrames`: no lock is ever leaked.
- `Termination`.
- With deferral, `Prompt` is required once every thread is idle *and has flushed* its deferrals. `PromptD`: before the flush, every superblock still holding `T` or more frees is the one recorded by an outstanding deferral that no release has covered. So the number held back is at most the number of outstanding deferrals.

**Memory bound.** A notify drain lowers `u`, so it must be followed by the threshold test, as every other decrement is. The only exception `HeapBound.lean` allows is a drain into the bin's *current* superblock (the `drainCur` step, covered by the ghost `f`). That holds whoever performs the drain, owner or helper. `HoardManager::drainOwned` enforces exactly this under `HOARD_LF_PROVEN_BOUND` (default 1). Within that freedom, a drain into the current superblock is tested by a helper only once the owner has been idle for `HOARD_EXP_IDLE_EPOCH` helper passes (default 16 with lock-free), and is never tested by the owner. Measured on cloudnew (pinned), with live objects under 64 bytes released to the global heap as the passive false-sharing proxy:

| Current-superblock drain by a helper | mstress-16 peak | small live → global: larson-wide / mstress-16 |
|---|---|---|
| never tested | 212 MB | 0 / 353 |
| always tested | 61 MB | 3826 / 531 |
| tested once owner is idle for 4 passes | 74 MB | 901 / 576 |
| tested once owner is idle for 16 passes (default) | 92 MB | 836 / 370 |
| (lock-based, for comparison) | 140 MB | 63 / 340 |

Throughput is the same across all four rules. The earlier experiments `HOARD_EXP_OWNER_SKIP` (owner drains of *any* notified superblock go untested) and `HOARD_EXP_IDLE_EPOCH` (helper drains go untested until the owner idles) fall outside the proof; they are reachable only with `-DHOARD_LF_PROVEN_BOUND=0`. The TLA model treats a release after a drain as nondeterministic, so its safety and liveness results cover both.

The model includes the nesting that occurs in the code: a drain can cross the emptiness threshold and release a superblock to the global heap while holding the home lock, and releasing the global shard lock then helps other heaps.

| Config | Threads | Result |
|---|---|---|
| `MCHoardDelegation.cfg` (T = 1, safety) | 3 | 54.7M distinct states, no error |
| `MCHoardDelegation_Batch.cfg` (T = 2, safety) | 3 | 35.0M distinct states, no error |
| `MCHoardDelegation_Live.cfg` (Termination) | 2 | 178K distinct states, no error |

Positive controls:
- Dropping the release-time re-check violates `Prompt`.
- Clearing a forwarded superblock's flag violates `OneList`.
- Deferral: letting a release of *any* heap count as "moved" violates `PromptD`; dropping deferrals at the flush without helping violates `Prompt`. In the C++, `tests/whitebox/remoteprompt.cpp` built with `-DHOARD_EXP_DEFER_HELP=4` passes; with the thread-exit flush disabled (`-DHOARD_EXP_DEFER_NOFLUSH=1`) it fails, with up to 52K objects stranded.
