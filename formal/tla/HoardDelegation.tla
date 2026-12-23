--------------------------- MODULE HoardDelegation ---------------------------
(***************************************************************************)
(* The lock-free remote-free protocol of HOARD_LOCKFREE_REMOTE, as         *)
(* implemented in RedirectFree::free, HoardManager::unlock/processNotify   *)
(* and HoardSuperblockHeader::pushRemoteFree.                               *)
(*                                                                         *)
(* Today's default build takes the superblock lock and then the owner      *)
(* heap's lock for a remote free that overflows the bounded delayed queue. *)
(* An earlier unbounded lock-free queue was reverted (d738f62) because     *)
(* frees parked behind an IDLE owner were never reclaimed. This protocol   *)
(* is lock-free for remote frees AND prompt:                               *)
(*                                                                         *)
(*  free(x in s):                                                          *)
(*    1. push x on s's lock-free list (pend[s]++)                          *)
(*    2. if pend[s] < T: return (batching; see Prompt)                     *)
(*    3. if CAS(flag[s]: FALSE -> TRUE) fails: return (already queued)     *)
(*    4. o := owner(s); push s on o's lock-free notify list                *)
(*    5. HELP(o): try_lock(token[o]); on success process + release. Never  *)
(*       waits.                                                            *)
(*                                                                         *)
(*  process (holder of token[h]): pop each s on notify[h]:                 *)
(*    owner(s) = h: clear flag[s], then drain s                            *)
(*    otherwise:    push s on notify[owner(s)] (flag stays set), and       *)
(*                  remember to HELP that heap after releasing h           *)
(*  release(h): process; token[h] := none; HELP the forwarded heaps;       *)
(*    re-check: if notify[h] # {} and try_lock(token[h]): repeat           *)
(*                                                                         *)
(* EVERY heap -- per-thread or a global-heap shard -- has a token and a    *)
(* notify list, and every release of any token runs the release          *)
(* procedure. Owner operations wait for their own heap's token; moving a   *)
(* superblock to or from the global heap additionally waits for the       *)
(* global token while holding the home token (lock order: per-thread <    *)
(* global), and releasing the global token runs its release procedure --   *)
(* which may HELP (try_lock) other heaps while the home token is still     *)
(* held. Token holding therefore nests; frames are kept on a per-thread   *)
(* stack.                                                                  *)
(*                                                                         *)
(* Properties                                                              *)
(*   RaceFree   freelist mutation of s only by the holder of owner(s)'s    *)
(*              token, one thread at a time                                *)
(*   OneList    a superblock is pushed on a notify list only while it is   *)
(*              on none (the link is intrusive: a double push corrupts)    *)
(*   WaitOrder  a thread waits only for its home token holding nothing,    *)
(*              or for the global token not holding it; and a holder of    *)
(*              the global token never waits: no wait cycle, no deadlock   *)
(*   Prompt     when every thread is idle, every superblock has fewer      *)
(*              than T unprocessed remote frees -- whatever the owners do  *)
(*              afterwards. With T = 1, none at all.                       *)
(*   Termination  every operation completes (no starvation)                *)
(***************************************************************************)
EXTENDS Integers, FiniteSets, Sequences

CONSTANTS Threads, PHeaps, G, SB, Home, InitOwner, T, MaxFrees, MaxMoves,
          Slots,  \* deferred helps per thread (HOARD_EXP_DEFER_HELP); 0 = help at once
          WaiterSkip  \* HOARD_EXP_WAITER_SKIP: the re-check leaves the list to a waiter

Heaps == PHeaps \cup {G}
None == "none"

VARIABLES
  owner,    \* [SB -> Heaps]
  token,    \* [Heaps -> Threads \cup {None}]
  pend,     \* [SB -> Nat]   objects on s's remote-free list
  flag,     \* [SB -> BOOLEAN] s is queued (on, or being pushed to, a list)
  notify,   \* [Heaps -> SUBSET SB]
  crit,     \* [SB -> SUBSET Threads]  threads mutating s's freelist
  pc,       \* [Threads -> label]
  stk,      \* [Threads -> Seq(frame)]  frame = [h, ret, fwd]
  sv, hv, frees, moves,
  dup,      \* ghost: a superblock was pushed while already on a list
  def       \* [Threads -> SUBSET [h, s, moved]] deferred helps; moved: a
            \* release of token[h] happened since (the unlock epoch moved)

vars == <<owner, token, pend, flag, notify, crit, pc, stk, sv, hv, frees, moves, dup, def>>

Frame(h, ret) == [h |-> h, ret |-> ret, fwd |-> {}]
Top(t) == Head(stk[t])
TopH(t) == Head(stk[t]).h
Listed(s) == \E h \in Heaps : s \in notify[h]

\* Push s on notify[h], recording a double push.
PushNotify(s, h) ==
  /\ dup' = (dup \/ Listed(s))
  /\ notify' = [notify EXCEPT ![h] = @ \cup {s}]

Init ==
  /\ owner = InitOwner
  /\ token = [h \in Heaps |-> None]
  /\ pend = [s \in SB |-> 0]
  /\ flag = [s \in SB |-> FALSE]
  /\ notify = [h \in Heaps |-> {}]
  /\ crit = [s \in SB |-> {}]
  /\ pc = [t \in Threads |-> "idle"]
  /\ stk = [t \in Threads |-> << >>]
  /\ sv = [t \in Threads |-> CHOOSE s \in SB : TRUE]
  /\ hv = [t \in Threads |-> CHOOSE h \in Heaps : TRUE]
  /\ frees = 0
  /\ moves = 0
  /\ dup = FALSE
  /\ def = [t \in Threads |-> {}]

Goto(t, l) == pc' = [pc EXCEPT ![t] = l]
Call(t, h, ret) == stk' = [stk EXCEPT ![t] = <<Frame(h, ret)>> \o @]

-----------------------------------------------------------------------------
(* Remote free (RedirectFree::free) *)

FreeStart(t) ==
  /\ pc[t] = "idle" /\ frees < MaxFrees
  /\ \E s \in SB :
       /\ sv' = [sv EXCEPT ![t] = s]
       /\ pend' = [pend EXCEPT ![s] = @ + 1]                 \* 1. push
       /\ Goto(t, IF pend[s] + 1 < T THEN "idle" ELSE "f_flag") \* 2. batch
  /\ frees' = frees + 1
  /\ UNCHANGED <<owner, token, flag, notify, crit, stk, hv, moves, dup, def>>

FreeFlag(t) ==                                                \* 3. CAS
  /\ pc[t] = "f_flag"
  /\ IF flag[sv[t]]
       THEN Goto(t, "idle") /\ UNCHANGED flag
       ELSE flag' = [flag EXCEPT ![sv[t]] = TRUE] /\ Goto(t, "f_owner")
  /\ UNCHANGED <<owner, token, pend, notify, crit, stk, sv, hv, frees, moves, dup, def>>

FreeOwner(t) ==                                               \* 4a. read owner
  /\ pc[t] = "f_owner"
  /\ hv' = [hv EXCEPT ![t] = owner[sv[t]]]
  /\ Goto(t, "f_push")
  /\ UNCHANGED <<owner, token, pend, flag, notify, crit, stk, sv, frees, moves, dup, def>>

FreePush(t) ==                                                \* 4b. push
  /\ pc[t] = "f_push"
  /\ PushNotify(sv[t], hv[t])
  /\ Goto(t, "f_help")
  /\ UNCHANGED <<owner, token, pend, flag, crit, stk, sv, hv, frees, moves, def>>

\* Help a heap: try_lock its token; on success run its release procedure.
TryHelp(t, h, ret) ==
  IF token[h] = None
    THEN /\ token' = [token EXCEPT ![h] = t]
         /\ Call(t, h, ret)
         /\ Goto(t, "proc")
    ELSE /\ Goto(t, ret) /\ UNCHANGED <<token, stk>>

\* Resolve a deferred help: help only if no release of token[d.h] has
\* happened since the push (RedirectFree::DeferredHelps::resolve).
Resolve(t, d, ret) ==
  IF d.moved THEN Goto(t, ret) /\ UNCHANGED <<token, stk>>
             ELSE TryHelp(t, d.h, ret)

FreeHelp(t) ==                                                \* 5. help
  /\ pc[t] = "f_help"
  /\ IF Slots = 0
       THEN TryHelp(t, hv[t], "idle") /\ UNCHANGED def
       ELSE LET new == [h |-> hv[t], s |-> sv[t], moved |-> FALSE] IN
            IF Cardinality(def[t]) < Slots
              THEN /\ def' = [def EXCEPT ![t] = @ \cup {new}]
                   /\ Goto(t, "idle") /\ UNCHANGED <<token, stk>>
              ELSE \E d \in def[t] :        \* the slot being reused
                     /\ def' = [def EXCEPT ![t] = (@ \ {d}) \cup {new}]
                     /\ Resolve(t, d, "idle")
  /\ UNCHANGED <<owner, pend, flag, notify, crit, sv, hv, frees, moves, dup>>

\* An idle thread resolves a deferred help: a later notify reusing the slot,
\* or thread exit (the DeferredHelps destructor) -- never required.
Flush(t) ==
  /\ pc[t] = "idle"
  /\ \E d \in def[t] :
       /\ def' = [def EXCEPT ![t] = @ \ {d}]
       /\ Resolve(t, d, "idle")
  /\ UNCHANGED <<owner, pend, flag, notify, crit, sv, hv, frees, moves, dup>>

-----------------------------------------------------------------------------
(* The release procedure of the heap on top of t's stack (HoardManager::unlock) *)

Proc(t) ==
  /\ pc[t] = "proc"
  /\ LET h == TopH(t) IN
     IF notify[h] = {}
       THEN /\ Goto(t, "rel")
            /\ UNCHANGED <<notify, flag, sv, stk, dup, def>>
       ELSE \E s \in notify[h] :
              IF owner[s] = h
                THEN /\ notify' = [notify EXCEPT ![h] = @ \ {s}]
                     /\ flag' = [flag EXCEPT ![s] = FALSE]     \* clear FIRST
                     /\ sv' = [sv EXCEPT ![t] = s]
                     /\ Goto(t, "drain")
                     /\ UNCHANGED <<stk, dup, def>>
                ELSE \* forward; the flag stays set
                     /\ LET o == owner[s] IN
                        /\ dup' = (dup \/ \E x \in Heaps \ {h} : s \in notify[x])
                        /\ notify' = [notify EXCEPT ![h] = @ \ {s},
                                                    ![o] = @ \cup {s}]
                        /\ stk' = [stk EXCEPT ![t][1].fwd = @ \cup {o}]
                     /\ Goto(t, "proc")
                     /\ UNCHANGED <<flag, sv, def>>
  /\ UNCHANGED <<owner, token, pend, crit, hv, frees, moves, def>>

Drain(t) ==                                                   \* popAll
  /\ pc[t] = "drain"
  /\ crit' = [crit EXCEPT ![sv[t]] = @ \cup {t}]
  /\ pend' = [pend EXCEPT ![sv[t]] = 0]
  /\ Goto(t, "drained")
  /\ UNCHANGED <<owner, token, flag, notify, stk, sv, hv, frees, moves, dup, def>>

Drained(t) ==
  /\ pc[t] = "drained"
  /\ crit' = [crit EXCEPT ![sv[t]] = @ \ {t}]
  \* A drain lowers u and can cross the emptiness threshold
  \* (slowPathFree): a per-thread heap may then release a superblock.
  /\ \/ /\ Goto(t, "proc")
        /\ UNCHANGED <<sv, hv, def>>
     \/ /\ TopH(t) \in PHeaps /\ moves < MaxMoves
        /\ \E s \in SB : owner[s] = TopH(t) /\ sv' = [sv EXCEPT ![t] = s]
        /\ hv' = [hv EXCEPT ![t] = "release"]
        /\ Goto(t, "o_glock")
  /\ UNCHANGED <<owner, token, pend, flag, notify, stk, frees, moves, dup, def>>

\* The release bumps the heap's unlock epoch (in the C++, earlier in the
\* same critical section): every deferral on this heap sees it move.
Rel(t) ==
  /\ pc[t] = "rel"
  /\ token' = [token EXCEPT ![TopH(t)] = None]
  /\ def' = [x \in Threads |->
              {IF d.h = TopH(t) THEN [d EXCEPT !.moved = TRUE] ELSE d : d \in def[x]}]
  /\ Goto(t, "helpfwd")
  /\ UNCHANGED <<owner, pend, flag, notify, crit, stk, sv, hv, frees, moves, dup>>

\* Help the heaps entries were forwarded to (try_lock each; never wait).
HelpFwd(t) ==
  /\ pc[t] = "helpfwd"
  /\ IF Top(t).fwd = {}
       THEN Goto(t, "recheck") /\ UNCHANGED <<token, stk, def>>
       ELSE \E x \in Top(t).fwd :
              IF token[x] = None
                THEN /\ token' = [token EXCEPT ![x] = t]
                     /\ stk' = [stk EXCEPT ![t] =
                                  <<Frame(x, "helpfwd")>> \o
                                  [@ EXCEPT ![1].fwd = @ \ {x}]]
                     /\ Goto(t, "proc")
                ELSE /\ stk' = [stk EXCEPT ![t][1].fwd = @ \ {x}]
                     /\ Goto(t, "helpfwd") /\ UNCHANGED token
  /\ UNCHANGED <<owner, pend, flag, notify, crit, sv, hv, frees, moves, dup, def>>

\* Threads that will acquire token[h] (HOARD_EXP_WAITER_SKIP: lock()
\* registers a waiter after a failed try_lock; the model counts every thread
\* about to wait, a superset).
Waiting(h) == \E u \in Threads : (pc[u] = "o_lock" /\ Home[u] = h)
                                \/ (pc[u] = "o_glock" /\ h = G)

Recheck(t) ==
  /\ pc[t] = "recheck"
  /\ LET h == TopH(t) IN
     IF notify[h] # {} /\ token[h] = None
         /\ ~(WaiterSkip /\ Waiting(h))
       THEN /\ token' = [token EXCEPT ![h] = t]
            /\ Goto(t, "proc") /\ UNCHANGED stk
       ELSE /\ Goto(t, Top(t).ret)
            /\ stk' = [stk EXCEPT ![t] = Tail(@)]
            /\ UNCHANGED token
  /\ UNCHANGED <<owner, pend, flag, notify, crit, sv, hv, frees, moves, dup, def>>

-----------------------------------------------------------------------------
(* Owner operations on the home heap. These WAIT for tokens. *)

OwnStart(t) ==
  /\ pc[t] = "idle"
  /\ Goto(t, "o_lock")
  /\ UNCHANGED <<owner, token, pend, flag, notify, crit, stk, sv, hv, frees, moves, dup, def>>

OwnLock(t) ==
  /\ pc[t] = "o_lock"
  /\ token[Home[t]] = None
  /\ token' = [token EXCEPT ![Home[t]] = t]
  /\ Call(t, Home[t], "idle")
  /\ Goto(t, "o_body")
  /\ UNCHANGED <<owner, pend, flag, notify, crit, sv, hv, frees, moves, dup, def>>

OwnBody(t) ==
  /\ pc[t] = "o_body"
  /\ \/ \* malloc / free on an owned superblock
        \E s \in SB :
          /\ owner[s] = Home[t]
          /\ sv' = [sv EXCEPT ![t] = s]
          /\ crit' = [crit EXCEPT ![s] = @ \cup {t}]
          /\ Goto(t, "o_crit")
          /\ UNCHANGED hv
     \/ \* release a superblock to, or take one from, the global heap
        \E s \in SB :
          /\ moves < MaxMoves
          /\ owner[s] \in {Home[t], G}
          /\ sv' = [sv EXCEPT ![t] = s]
          /\ hv' = [hv EXCEPT ![t] = IF owner[s] = G THEN "take" ELSE "release"]
          /\ Goto(t, "o_glock")
          /\ UNCHANGED crit
     \/ /\ Goto(t, "proc") /\ UNCHANGED <<sv, hv, crit, def>>
  /\ UNCHANGED <<owner, token, pend, flag, notify, stk, frees, moves, dup, def>>

OwnCrit(t) ==
  /\ pc[t] = "o_crit"
  /\ crit' = [crit EXCEPT ![sv[t]] = @ \ {t}]
  /\ Goto(t, "proc")
  /\ UNCHANGED <<owner, token, pend, flag, notify, stk, sv, hv, frees, moves, dup, def>>

\* Holding the home token, wait for the global token and move the superblock.
\* Both sides drain on transfer (HoardManager::get / unlocked_put). Then
\* release the global token through its release procedure (a nested frame),
\* returning to the home heap's.
OwnGlobal(t) ==
  /\ pc[t] = "o_glock"
  /\ token[G] = None
  /\ token' = [token EXCEPT ![G] = t]
  /\ LET s == sv[t] IN
     \/ /\ hv[t] = "release" /\ owner[s] = TopH(t)
        /\ owner' = [owner EXCEPT ![s] = G]
        /\ UNCHANGED pend
     \/ /\ hv[t] = "take" /\ owner[s] = G
        /\ owner' = [owner EXCEPT ![s] = TopH(t)]
        /\ pend' = [pend EXCEPT ![s] = 0]
     \/ \* it moved meanwhile (or nothing to do): just take and release G
        /\ ~ (hv[t] = "release" /\ owner[s] = TopH(t))
        /\ ~ (hv[t] = "take" /\ owner[s] = G)
        /\ UNCHANGED <<owner, pend, def>>
  /\ moves' = moves + 1
  /\ Call(t, G, "proc")
  /\ Goto(t, "proc")
  /\ UNCHANGED <<flag, notify, crit, sv, hv, frees, dup, def>>

-----------------------------------------------------------------------------

Step(t) ==
  \/ FreeFlag(t) \/ FreeOwner(t) \/ FreePush(t) \/ FreeHelp(t)
  \/ Proc(t) \/ Drain(t) \/ Drained(t) \/ Rel(t) \/ HelpFwd(t) \/ Recheck(t)
  \/ OwnLock(t) \/ OwnBody(t) \/ OwnCrit(t) \/ OwnGlobal(t)

Next == \E t \in Threads : FreeStart(t) \/ OwnStart(t) \/ Flush(t) \/ Step(t)

Spec == Init /\ [][Next]_vars /\ \A t \in Threads : SF_vars(Step(t))

-----------------------------------------------------------------------------

Held(t) == {h \in Heaps : token[h] = t}

TypeOK ==
  /\ owner \in [SB -> Heaps]
  /\ token \in [Heaps -> Threads \cup {None}]
  /\ flag \in [SB -> BOOLEAN]
  /\ \A h \in Heaps : notify[h] \subseteq SB
  /\ \A t \in Threads : Len(stk[t]) <= Cardinality(Heaps)

RaceFree ==
  \A s \in SB :
    /\ Cardinality(crit[s]) <= 1
    /\ \A t \in crit[s] : token[owner[s]] = t

OneList ==
  /\ ~dup
  /\ \A s \in SB : Listed(s) => flag[s]

WaitOrder ==
  \A t \in Threads :
    /\ pc[t] = "o_lock"  => Held(t) = {}
    /\ pc[t] = "o_glock" => G \notin Held(t)

\* Tokens held match the frames on the stack (no token leaks).
TokensMatchFrames ==
  \A t \in Threads :
    \A h \in Heaps : (token[h] = t) =>
      \E i \in 1..Len(stk[t]) : stk[t][i].h = h

AllIdle == \A t \in Threads : pc[t] = "idle"

\* With deferral, "idle" alone is not quiescent: a thread may still hold
\* deferred helps (resolved at its next notify or at exit).
Flushed == \A t \in Threads : def[t] = {}

Prompt == (AllIdle /\ Flushed) => \A s \in SB : pend[s] < T

\* Before the flush, every superblock still holding T or more remote frees
\* is the one recorded by an outstanding deferral that no release has
\* covered, so at most Slots superblocks per thread are held back.
PromptD == AllIdle => \A s \in SB : pend[s] >= T =>
             \E t \in Threads : \E d \in def[t] : d.s = s /\ ~d.moved

Termination == \A t \in Threads : (pc[t] # "idle") ~> (pc[t] = "idle")
=============================================================================
