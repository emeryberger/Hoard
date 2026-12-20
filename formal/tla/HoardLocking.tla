---------------------------- MODULE HoardLocking ----------------------------
(***************************************************************************)
(* Hoard's locking and superblock-ownership protocol.                      *)
(*                                                                         *)
(* Models the code paths that touch a superblock's freelist or move a      *)
(* superblock between heaps:                                               *)
(*                                                                         *)
(*   RedirectFree::free       lock-free delayed push, else the locked      *)
(*                            protocol: lock(s); loop { o := owner(s);     *)
(*                            lock(o); if owner(s) = o break; unlock(o) }  *)
(*   RedirectFree::freeMany   o := owner(s) unlocked; lock(o); recheck;    *)
(*                            on mismatch fall back to the free protocol   *)
(*   HoardManager::malloc     lock(home); allocate / drain, or             *)
(*                            getAnotherSuperblock: lock(G) nested in      *)
(*                            lock(home), move a superblock G -> home      *)
(*   HoardManager::slowPathFree   (reached from any free under lock(o)):   *)
(*                            ShardedGlobalHeap::put clears/purges under   *)
(*                            lock(o) only, then lock(G) nested, moves     *)
(*                            o -> G and drains in G's unlocked_put        *)
(*   delayed-queue drain      (popAll then fetch_sub), only inside a       *)
(*                            critical section                             *)
(*                                                                         *)
(* Checked properties                                                      *)
(*   RaceFree        at most one thread is ever inside a freelist critical *)
(*                   section of a given superblock, and it holds the lock  *)
(*                   of that superblock's CURRENT owner                    *)
(*   OwnerChangeSafe ownership moves only while one thread holds BOTH the  *)
(*                   old and the new owner's locks (so "lock(o); check     *)
(*                   owner(s) = o" pins the superblock)                    *)
(*   LockOrder       locks are only ever acquired in the order             *)
(*                   superblock < per-thread heap < global heap, and at   *)
(*                   most one per-thread heap lock is held: hence no       *)
(*                   deadlock                                              *)
(*   DelayedBound    a delayed queue never holds more than MaxDelayed      *)
(*                   objects (fails with FixedPush = FALSE: the shipped    *)
(*                   load-then-fetch_add check lets concurrent pushers     *)
(*                   overshoot)                                            *)
(*   Termination     every operation completes (weak fairness, finitely    *)
(*                   many ownership moves): no deadlock, no livelock       *)
(*                                                                         *)
(* The model treats each read or write of owner(s) as atomic. That is only *)
(* sound for the C++ if _owner is a std::atomic: it is read without the    *)
(* lock by RedirectFree and the TLAB while owners write it.                *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS Threads,      \* model values
          PHeaps,       \* per-thread heaps (model values)
          G,            \* the global heap (model value)
          SB,           \* superblocks (model values)
          Home,         \* [Threads -> PHeaps], each thread's home heap
          InitOwner,    \* [SB -> PHeaps \cup {G}]
          MaxDelayed,   \* delayed-queue cap (maxDelayedFrees())
          MaxMoves,     \* bound on ownership moves (keeps the model finite)
          FixedPush     \* TRUE: fetch_add-then-check push; FALSE: shipped code

Heaps == PHeaps \cup {G}
NoT == "none"
NoH == "noheap"

ASSUME Home \in [Threads -> PHeaps]
ASSUME InitOwner \in [SB -> Heaps]
ASSUME MaxDelayed \in Nat \ {0}

VARIABLES
  owner,    \* [SB -> Heaps]
  hlock,    \* [Heaps -> Threads \cup {NoT}]
  slock,    \* [SB -> Threads \cup {NoT}]
  dq,       \* [SB -> Nat]  objects in the delayed queue
  dcnt,     \* [SB -> Int]  _delayedFreeCount
  crit,     \* [SB -> SUBSET Threads] threads inside a freelist critical section
  pc,       \* [Threads -> STRING]
  sbv,      \* [Threads -> SB]     superblock the current operation targets
  ov,       \* [Threads -> Heaps \cup {NoH}] owner observed / heap being released from
  rv,       \* [Threads -> SB]     superblock being released
  cread,    \* [Threads -> Int]    value read by the (shipped) count check
  drained,  \* [Threads -> Nat]    popAll result awaiting fetch_sub
  ret,      \* [Threads -> STRING] where slowPathFree returns to
  moves     \* Nat

vars == <<owner, hlock, slock, dq, dcnt, crit, pc, sbv, ov, rv, cread,
          drained, ret, moves>>

Init ==
  /\ owner = InitOwner
  /\ hlock = [h \in Heaps |-> NoT]
  /\ slock = [s \in SB |-> NoT]
  /\ dq = [s \in SB |-> 0]
  /\ dcnt = [s \in SB |-> 0]
  /\ crit = [s \in SB |-> {}]
  /\ pc = [t \in Threads |-> "idle"]
  /\ sbv = [t \in Threads |-> CHOOSE s \in SB : TRUE]
  /\ ov = [t \in Threads |-> NoH]
  /\ rv = [t \in Threads |-> CHOOSE s \in SB : TRUE]
  /\ cread = [t \in Threads |-> 0]
  /\ drained = [t \in Threads |-> 0]
  /\ ret = [t \in Threads |-> "idle"]
  /\ moves = 0

Goto(t, l) == pc' = [pc EXCEPT ![t] = l]
Acquire(t, h) == /\ hlock[h] = NoT
                 /\ hlock' = [hlock EXCEPT ![h] = t]
Release(t, h) == hlock' = [hlock EXCEPT ![h] = NoT]

\* Enter a freelist critical section on s, draining its delayed queue
\* (popAll); leaving it performs the matching fetch_sub.
EnterCrit(t, s) ==
  /\ crit' = [crit EXCEPT ![s] = @ \cup {t}]
  /\ drained' = [drained EXCEPT ![t] = dq[s]]
  /\ dq' = [dq EXCEPT ![s] = 0]
ExitCrit(t, s) ==
  /\ crit' = [crit EXCEPT ![s] = @ \ {t}]
  /\ dcnt' = [dcnt EXCEPT ![s] = @ - drained[t]]
  /\ drained' = [drained EXCEPT ![t] = 0]

-----------------------------------------------------------------------------
(* Operation dispatch *)

StartFree(t) ==
  /\ pc[t] = "idle"
  /\ \E s \in SB : sbv' = [sbv EXCEPT ![t] = s]
  /\ Goto(t, IF FixedPush THEN "push_faa" ELSE "push_read")
  /\ UNCHANGED <<owner, hlock, slock, dq, dcnt, crit, ov, rv, cread, drained, ret, moves>>

StartFreeMany(t) ==
  /\ pc[t] = "idle"
  /\ \E s \in SB : sbv' = [sbv EXCEPT ![t] = s]
  /\ Goto(t, "fm_read")
  /\ UNCHANGED <<owner, hlock, slock, dq, dcnt, crit, ov, rv, cread, drained, ret, moves>>

StartMalloc(t) ==
  /\ pc[t] = "idle"
  /\ Goto(t, "m_lockh")
  /\ UNCHANGED <<owner, hlock, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>

-----------------------------------------------------------------------------
(* RedirectFree::free, lock-free part: HoardSuperblockHeader::tryPushDelayedFree *)

\* Shipped: count = load(); if (count >= max) fail; fetch_add(1); push.
PushRead(t) ==
  /\ pc[t] = "push_read"
  /\ cread' = [cread EXCEPT ![t] = dcnt[sbv[t]]]
  /\ Goto(t, IF dcnt[sbv[t]] >= MaxDelayed THEN "slow_lock_sb" ELSE "push_inc")
  /\ UNCHANGED <<owner, hlock, slock, dq, dcnt, crit, sbv, ov, rv, drained, ret, moves>>
PushInc(t) ==
  /\ pc[t] = "push_inc"
  /\ dcnt' = [dcnt EXCEPT ![sbv[t]] = @ + 1]
  /\ Goto(t, "push_cas")
  /\ UNCHANGED <<owner, hlock, slock, dq, crit, sbv, ov, rv, cread, drained, ret, moves>>

\* Fixed: if (fetch_add(1) >= max) { fetch_sub(1); fail; } push.
PushFaa(t) ==
  /\ pc[t] = "push_faa"
  /\ dcnt' = [dcnt EXCEPT ![sbv[t]] = @ + 1]
  /\ Goto(t, IF dcnt[sbv[t]] >= MaxDelayed THEN "push_undo" ELSE "push_cas")
  /\ UNCHANGED <<owner, hlock, slock, dq, crit, sbv, ov, rv, cread, drained, ret, moves>>
PushUndo(t) ==
  /\ pc[t] = "push_undo"
  /\ dcnt' = [dcnt EXCEPT ![sbv[t]] = @ - 1]
  /\ Goto(t, "slow_lock_sb")
  /\ UNCHANGED <<owner, hlock, slock, dq, crit, sbv, ov, rv, cread, drained, ret, moves>>

\* The CAS loop that links the object in (atomic as a whole).
PushCas(t) ==
  /\ pc[t] = "push_cas"
  /\ dq' = [dq EXCEPT ![sbv[t]] = @ + 1]
  /\ Goto(t, "idle")
  /\ UNCHANGED <<owner, hlock, slock, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>

-----------------------------------------------------------------------------
(* RedirectFree::free, locked part *)

SlowLockSb(t) ==
  /\ pc[t] = "slow_lock_sb"
  /\ slock[sbv[t]] = NoT
  /\ slock' = [slock EXCEPT ![sbv[t]] = t]
  /\ Goto(t, "slow_read")
  /\ UNCHANGED <<owner, hlock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
SlowRead(t) ==
  /\ pc[t] = "slow_read"
  /\ ov' = [ov EXCEPT ![t] = owner[sbv[t]]]
  /\ Goto(t, "slow_lock_o")
  /\ UNCHANGED <<owner, hlock, slock, dq, dcnt, crit, sbv, rv, cread, drained, ret, moves>>
SlowLockO(t) ==
  /\ pc[t] = "slow_lock_o"
  /\ Acquire(t, ov[t])
  /\ Goto(t, "slow_check")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
SlowCheck(t) ==
  /\ pc[t] = "slow_check"
  /\ IF owner[sbv[t]] = ov[t]
       THEN /\ EnterCrit(t, sbv[t])          \* owner->free(ptr)
            /\ Goto(t, "slow_crit")
            /\ UNCHANGED <<hlock, dcnt>>
       ELSE /\ Release(t, ov[t])             \* ownership changed: retry
            /\ Goto(t, "slow_read")
            /\ UNCHANGED <<crit, drained, dq, dcnt>>
  /\ UNCHANGED <<owner, slock, sbv, ov, rv, cread, ret, moves>>
SlowCrit(t) ==
  /\ pc[t] = "slow_crit"
  /\ ExitCrit(t, sbv[t])
  \* HoardManager::free may cross the emptiness threshold: slowPathFree.
  /\ \/ /\ ov[t] \in PHeaps
        /\ ret' = [ret EXCEPT ![t] = "slow_unlock_o"]
        /\ Goto(t, "rel_choose")
     \/ /\ Goto(t, "slow_unlock_o")
        /\ UNCHANGED ret
  /\ UNCHANGED <<owner, hlock, slock, dq, sbv, ov, rv, cread, moves>>
SlowUnlockO(t) ==
  /\ pc[t] = "slow_unlock_o"
  /\ Release(t, ov[t])
  /\ Goto(t, "slow_unlock_sb")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
SlowUnlockSb(t) ==
  /\ pc[t] = "slow_unlock_sb"
  /\ slock' = [slock EXCEPT ![sbv[t]] = NoT]
  /\ Goto(t, "idle")
  /\ UNCHANGED <<owner, hlock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>

-----------------------------------------------------------------------------
(* RedirectFree::freeMany (TLAB flush): unlocked owner read, lock, recheck *)

FmRead(t) ==
  /\ pc[t] = "fm_read"
  /\ ov' = [ov EXCEPT ![t] = owner[sbv[t]]]
  /\ Goto(t, "fm_lock")
  /\ UNCHANGED <<owner, hlock, slock, dq, dcnt, crit, sbv, rv, cread, drained, ret, moves>>
FmLock(t) ==
  /\ pc[t] = "fm_lock"
  /\ Acquire(t, ov[t])
  /\ Goto(t, "fm_check")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
FmCheck(t) ==
  /\ pc[t] = "fm_check"
  /\ IF owner[sbv[t]] = ov[t]
       THEN /\ EnterCrit(t, sbv[t])          \* owner->freeMany(run)
            /\ Goto(t, "fm_crit")
            /\ UNCHANGED <<hlock, dcnt>>
       ELSE /\ Release(t, ov[t])             \* hand to the free() protocol
            /\ Goto(t, "slow_lock_sb")
            /\ UNCHANGED <<crit, drained, dq, dcnt>>
  /\ UNCHANGED <<owner, slock, sbv, ov, rv, cread, ret, moves>>
FmCrit(t) ==
  /\ pc[t] = "fm_crit"
  /\ ExitCrit(t, sbv[t])
  /\ \/ /\ ov[t] \in PHeaps
        /\ ret' = [ret EXCEPT ![t] = "fm_unlock"]
        /\ Goto(t, "rel_choose")
     \/ /\ Goto(t, "fm_unlock")
        /\ UNCHANGED ret
  /\ UNCHANGED <<owner, hlock, slock, dq, sbv, ov, rv, cread, moves>>
FmUnlock(t) ==
  /\ pc[t] = "fm_unlock"
  /\ Release(t, ov[t])
  /\ Goto(t, "idle")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>

-----------------------------------------------------------------------------
(* HoardManager::slowPathFree -> ShardedGlobalHeap::put, entered holding    *)
(* lock(ov[t]); returns to ret[t].                                          *)

RelChoose(t) ==
  /\ pc[t] = "rel_choose"
  /\ IF moves < MaxMoves /\ \E s \in SB : owner[s] = ov[t]
       THEN \E s \in SB :
              /\ owner[s] = ov[t]
              /\ rv' = [rv EXCEPT ![t] = s]
              /\ EnterCrit(t, s)              \* sb->clear() / purgeData()
              /\ moves' = moves + 1           \* reserve the move now
              /\ Goto(t, "rel_prepped")
       ELSE /\ Goto(t, ret[t])
            /\ UNCHANGED <<rv, crit, drained, dq, moves>>
  /\ UNCHANGED <<owner, hlock, slock, dcnt, sbv, ov, cread, ret>>
RelPrepped(t) ==
  /\ pc[t] = "rel_prepped"
  /\ ExitCrit(t, rv[t])
  /\ Goto(t, "rel_lockg")
  /\ UNCHANGED <<owner, hlock, slock, dq, sbv, ov, rv, cread, ret, moves>>
RelLockG(t) ==
  /\ pc[t] = "rel_lockg"
  /\ Acquire(t, G)
  /\ Goto(t, "rel_move")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
RelMove(t) ==                                \* G's unlocked_put: setOwner, drain
  /\ pc[t] = "rel_move"
  /\ owner' = [owner EXCEPT ![rv[t]] = G]
  /\ EnterCrit(t, rv[t])
  /\ Goto(t, "rel_moved")
  /\ UNCHANGED <<hlock, slock, dcnt, sbv, ov, rv, cread, ret, moves>>
RelMoved(t) ==
  /\ pc[t] = "rel_moved"
  /\ ExitCrit(t, rv[t])
  /\ Release(t, G)
  /\ Goto(t, ret[t])
  /\ UNCHANGED <<owner, slock, dq, sbv, ov, rv, cread, ret, moves>>

-----------------------------------------------------------------------------
(* LockMallocHeap::malloc / mallocMany on the thread's home heap *)

MLockH(t) ==
  /\ pc[t] = "m_lockh"
  /\ Acquire(t, Home[t])
  /\ Goto(t, "m_body")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
MBody(t) ==
  /\ pc[t] = "m_body"
  /\ \/ \E s \in SB :                         \* getObject: drain + allocate
          /\ owner[s] = Home[t]
          /\ sbv' = [sbv EXCEPT ![t] = s]
          /\ EnterCrit(t, s)
          /\ Goto(t, "m_crit")
     \/ /\ Goto(t, "m_lockg")                 \* getAnotherSuperblock
        /\ UNCHANGED <<sbv, crit, drained, dq>>
  /\ UNCHANGED <<owner, hlock, slock, dcnt, ov, rv, cread, ret, moves>>
MCrit(t) ==
  /\ pc[t] = "m_crit"
  /\ ExitCrit(t, sbv[t])
  \* The implementation no longer runs the emptiness test after this
  \* (owner refill) drain; keeping the release branch makes the model a
  \* superset of the code's behaviours, so its safety results still apply.
  /\ \/ /\ ov' = [ov EXCEPT ![t] = Home[t]]
        /\ ret' = [ret EXCEPT ![t] = "m_unlockh"]
        /\ Goto(t, "rel_choose")
     \/ /\ Goto(t, "m_unlockh")
        /\ UNCHANGED <<ov, ret>>
  /\ UNCHANGED <<owner, hlock, slock, dq, sbv, rv, cread, moves>>
MLockG(t) ==
  /\ pc[t] = "m_lockg"
  /\ Acquire(t, G)
  /\ Goto(t, "m_take")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
MTake(t) ==                                   \* G's get(): drain, setOwner(dest)
  /\ pc[t] = "m_take"
  /\ IF moves < MaxMoves /\ \E s \in SB : owner[s] = G
       THEN \E s \in SB :
              /\ owner[s] = G
              /\ sbv' = [sbv EXCEPT ![t] = s]
              /\ owner' = [owner EXCEPT ![s] = Home[t]]
              /\ moves' = moves + 1
              /\ EnterCrit(t, s)
              /\ Goto(t, "m_taken")
       ELSE /\ Goto(t, "m_unlockg")           \* would mmap a fresh superblock
            /\ UNCHANGED <<sbv, owner, moves, crit, drained, dq>>
  /\ UNCHANGED <<hlock, slock, dcnt, ov, rv, cread, ret>>
MTaken(t) ==
  /\ pc[t] = "m_taken"
  /\ ExitCrit(t, sbv[t])
  /\ Goto(t, "m_unlockg")
  /\ UNCHANGED <<owner, hlock, slock, dq, sbv, ov, rv, cread, ret, moves>>
MUnlockG(t) ==
  /\ pc[t] = "m_unlockg"
  /\ Release(t, G)
  /\ Goto(t, "m_unlockh")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>
MUnlockH(t) ==
  /\ pc[t] = "m_unlockh"
  /\ Release(t, Home[t])
  /\ Goto(t, "idle")
  /\ UNCHANGED <<owner, slock, dq, dcnt, crit, sbv, ov, rv, cread, drained, ret, moves>>

-----------------------------------------------------------------------------

Step(t) ==
  \/ PushRead(t) \/ PushInc(t) \/ PushFaa(t) \/ PushUndo(t) \/ PushCas(t)
  \/ SlowLockSb(t) \/ SlowRead(t) \/ SlowLockO(t) \/ SlowCheck(t)
  \/ SlowCrit(t) \/ SlowUnlockO(t) \/ SlowUnlockSb(t)
  \/ FmRead(t) \/ FmLock(t) \/ FmCheck(t) \/ FmCrit(t) \/ FmUnlock(t)
  \/ RelChoose(t) \/ RelPrepped(t) \/ RelLockG(t) \/ RelMove(t) \/ RelMoved(t)
  \/ MLockH(t) \/ MBody(t) \/ MCrit(t) \/ MLockG(t) \/ MTake(t) \/ MTaken(t)
  \/ MUnlockG(t) \/ MUnlockH(t)

Start(t) == StartFree(t) \/ StartFreeMany(t) \/ StartMalloc(t)

\* Starting new operations is bounded by the move budget only through the
\* operations themselves, so the state space is finite (dq is bounded by
\* MaxDelayed + |Threads| in either push variant).
Next == \E t \in Threads : Start(t) \/ Step(t)

Spec == Init /\ [][Next]_vars /\ \A t \in Threads : SF_vars(Step(t))

-----------------------------------------------------------------------------
(* Properties *)

TypeOK ==
  /\ owner \in [SB -> Heaps]
  /\ hlock \in [Heaps -> Threads \cup {NoT}]
  /\ slock \in [SB -> Threads \cup {NoT}]
  /\ \A s \in SB : dq[s] \in Nat /\ dcnt[s] \in Int
  /\ moves \in 0..MaxMoves

\* Race freedom for every freelist / objectsFree / emptiness-list mutation.
RaceFree ==
  \A s \in SB :
    /\ Cardinality(crit[s]) <= 1
    /\ \A t \in crit[s] : hlock[owner[s]] = t

\* The delayed counter never undercounts the queue (so the cap is sound),
\* and the queue never exceeds the cap.
CounterSound == \A s \in SB : dcnt[s] >= dq[s]
DelayedBound == \A s \in SB : dq[s] <= MaxDelayed

\* Lock order: a thread holding G never waits for anything; a thread
\* holding a per-thread heap lock waits only for G; nobody holds two
\* per-thread heap locks; superblock locks are taken first.
Held(t) == {h \in Heaps : hlock[h] = t}
Waiting(t) ==
  CASE pc[t] = "slow_lock_sb" -> "sb"
    [] pc[t] \in {"slow_lock_o", "fm_lock"} -> ov[t]
    [] pc[t] = "m_lockh" -> Home[t]
    [] pc[t] \in {"m_lockg", "rel_lockg"} -> G
    [] OTHER -> NoH
LockOrder ==
  \A t \in Threads :
    /\ Cardinality(Held(t) \cap PHeaps) <= 1
    /\ G \in Held(t) => Waiting(t) = NoH
    /\ Held(t) # {} => Waiting(t) \in {G, NoH}
    /\ (\E s \in SB : slock[s] = t) => Waiting(t) # "sb"

\* Action property: ownership changes only under both owners' locks.
OwnerChangeSafe ==
  [][\A s \in SB : owner'[s] # owner[s] =>
        \E t \in Threads : hlock[owner[s]] = t /\ hlock[owner'[s]] = t]_vars

\* Liveness: every operation finishes.
Termination == \A t \in Threads : (pc[t] # "idle") ~> (pc[t] = "idle")

=============================================================================
