---- MODULE MCHoardDelegation ----
EXTENDS HoardDelegation, TLC
CONSTANTS t1, t2, t3, h1, h2, s1, s2
MCHome == (t1 :> h1) @@ (t2 :> h2) @@ (t3 :> h1)
MCInitOwner == (s1 :> h1) @@ (s2 :> h2)
====
