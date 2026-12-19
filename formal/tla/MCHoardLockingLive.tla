---------------------------- MODULE MCHoardLockingLive ----------------------------
\* Smaller instance for the liveness (Termination) check: two threads with
\* different home heaps, so the cross-heap free / release / refill races
\* and the ownership-retry loop are all still exercised.
EXTENDS HoardLocking
CONSTANTS t1, t2, h1, h2, s1, s2
MCHome == [t \in {t1, t2} |-> IF t = t2 THEN h2 ELSE h1]
MCInitOwner == [s \in {s1, s2} |-> IF s = s1 THEN h1 ELSE G]
=============================================================================
