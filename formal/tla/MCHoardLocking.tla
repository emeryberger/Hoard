---------------------------- MODULE MCHoardLocking ----------------------------
EXTENDS HoardLocking, TLC
CONSTANTS t1, t2, t3, h1, h2, s1, s2
MCHome == [t \in {t1, t2, t3} |-> IF t = t2 THEN h2 ELSE h1]
MCInitOwner == [s \in {s1, s2} |-> IF s = s1 THEN h1 ELSE G]
\* t1 and t3 share home heap h1, so they are interchangeable.
MCSymmetry == Permutations({t1, t3})
=============================================================================
