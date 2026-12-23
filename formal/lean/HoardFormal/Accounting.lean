/-
  HoardManager's emptiness statistics must agree with its superblocks.

  The blowup bound (HeapBound.lean) is stated over the heap's RECORDED in-use
  count `_stats(c).getInUse()`. It only says something about real memory if
      recorded u = Σ over owned superblocks of (total - objectsFree)        (★)
  where objects parked in a superblock's delayed (cross-thread) free queue
  still count as in use until they are drained.

  Every entry point that changes a superblock's `objectsFree` must adjust
  `u` by the same amount. In the shipped code
  `HoardSuperblockHeader::malloc()` drained the delayed queue itself and
  discarded the count; it runs whenever ManageOneSuperblock's slow path
  installs a superblock with no virgin (bump) space left. The recorded count
  then over-states use by the number of drained objects, permanently, so the
  emptiness threshold fires late or never.  `shipped_drain_breaks` gives the
  violating step; tests/whitebox/statsdrift.cpp reproduces it against the
  real headers (drift of exactly the 100 drained objects).

  The fix moves the drain into ManageOneSuperblock (which owns the
  "current" superblock) and reports its count up to HoardManager::getObject,
  which subtracts it, i.e. the step is `drain` below.
-/
namespace Hoard

structure Sb where
  total : Nat
  free : Nat      -- objectsFree: on the freelist or never allocated
  delayed : Nat   -- in the delayed queue: freed remotely, not yet reclaimed
deriving DecidableEq, Repr

def Sb.WF (s : Sb) : Prop := s.free + s.delayed ≤ s.total

def inUse : List Sb → Nat
  | [] => 0
  | s :: l => (s.total - s.free) + inUse l

structure Acct where
  sbs : List Sb
  u : Nat
deriving Repr

def Acct.Inv (h : Acct) : Prop := (∀ s ∈ h.sbs, s.WF) ∧ h.u = inUse h.sbs

theorem inUse_set : ∀ (l : List Sb) (i : Nat) (x : Sb) (hi : i < l.length),
    inUse (l.set i x) + (l[i].total - l[i].free) = inUse l + (x.total - x.free)
  | [], _, _, hi => absurd hi (Nat.not_lt_zero _)
  | s :: l, 0, x, _ => by simp [inUse]; omega
  | s :: l, i + 1, x, hi => by
    have := inUse_set l i x (by simp at hi; omega)
    simp [inUse]; omega

theorem inUse_append (l : List Sb) (s : Sb) :
    inUse (l ++ [s]) = inUse l + (s.total - s.free) := by
  induction l with
  | nil => simp [inUse]
  | cons t l ih => simp [inUse, ih]; omega

theorem inUse_erase : ∀ (l : List Sb) (i : Nat) (hi : i < l.length),
    inUse (l.eraseIdx i) + (l[i].total - l[i].free) = inUse l
  | [], _, hi => absurd hi (Nat.not_lt_zero _)
  | s :: l, 0, _ => by simp [inUse]; omega
  | s :: l, i + 1, hi => by
    have := inUse_erase l i (by simp at hi; omega)
    simp [inUse]; omega

/-- The operations of a per-thread heap on its superblocks, each with the
    statistics update HoardManager performs (fixed version). -/
inductive AStep : Acct → Acct → Prop
  /-- getObject / mallocMany: one object from superblock i. -/
  | malloc {h : Acct} {i : Nat} (hi : i < h.sbs.length) (hf : 0 < h.sbs[i].free) :
      AStep h ⟨h.sbs.set i {h.sbs[i] with free := h.sbs[i].free - 1}, h.u + 1⟩
  /-- free / freeMany (owner lock held): one object back to superblock i. -/
  | free {h : Acct} {i : Nat} (hi : i < h.sbs.length)
      (hl : h.sbs[i].free + h.sbs[i].delayed < h.sbs[i].total) :
      AStep h ⟨h.sbs.set i {h.sbs[i] with free := h.sbs[i].free + 1}, h.u - 1⟩
  /-- RedirectFree::free fast path: lock-free push; statistics untouched. -/
  | push {h : Acct} {i : Nat} (hi : i < h.sbs.length)
      (hl : h.sbs[i].free + h.sbs[i].delayed < h.sbs[i].total) :
      AStep h ⟨h.sbs.set i {h.sbs[i] with delayed := h.sbs[i].delayed + 1}, h.u⟩
  /-- Any drain (getObject, ManageOneSuperblock slow path, get, unlocked_put)
      with its count subtracted from the statistics. -/
  | drain {h : Acct} {i : Nat} (hi : i < h.sbs.length) :
      AStep h ⟨h.sbs.set i {h.sbs[i] with free := h.sbs[i].free + h.sbs[i].delayed,
                                          delayed := 0},
               h.u - h.sbs[i].delayed⟩
  /-- unlocked_put / getAnotherSuperblock: addStatsSuperblock. -/
  | transferIn {h : Acct} {s : Sb} (hs : s.WF) :
      AStep h ⟨h.sbs ++ [s], h.u + (s.total - s.free)⟩
  /-- slowPathFree / get: decStatsSuperblock. -/
  | transferOut {h : Acct} {i : Nat} (hi : i < h.sbs.length) :
      AStep h ⟨h.sbs.eraseIdx i, h.u - (h.sbs[i].total - h.sbs[i].free)⟩

theorem astep_preserves {h h' : Acct} (hs : AStep h h') (hi : h.Inv) : h'.Inv := by
  obtain ⟨hwf, hu⟩ := hi
  have wf_i : ∀ i (hi : i < h.sbs.length), h.sbs[i].WF :=
    fun i hi => hwf _ (List.getElem_mem hi)
  have set_wf : ∀ i (x : Sb), x.WF → ∀ s ∈ h.sbs.set i x, s.WF := by
    intro i x hx s hs
    rcases List.mem_or_eq_of_mem_set hs with h1 | h1
    · exact hwf s h1
    · exact h1 ▸ hx
  cases hs with
  | @malloc i hi hf =>
    have w := wf_i i hi; unfold Sb.WF at w
    refine ⟨set_wf i _ (by unfold Sb.WF; simp only; omega), ?_⟩
    have := inUse_set h.sbs i {h.sbs[i] with free := h.sbs[i].free - 1} hi
    simp only at this ⊢; omega
  | @free i hi hl =>
    refine ⟨set_wf i _ (by unfold Sb.WF; simp only; omega), ?_⟩
    have := inUse_set h.sbs i {h.sbs[i] with free := h.sbs[i].free + 1} hi
    simp only at this ⊢; omega
  | @push i hi hl =>
    refine ⟨set_wf i _ (by unfold Sb.WF; simp only; omega), ?_⟩
    have := inUse_set h.sbs i {h.sbs[i] with delayed := h.sbs[i].delayed + 1} hi
    simp only at this ⊢; omega
  | @drain i hi =>
    have w := wf_i i hi; unfold Sb.WF at w
    refine ⟨set_wf i _ (by unfold Sb.WF; simp only; omega), ?_⟩
    have := inUse_set h.sbs i
      {h.sbs[i] with free := h.sbs[i].free + h.sbs[i].delayed, delayed := 0} hi
    simp only at this ⊢; omega
  | @transferIn s hs =>
    refine ⟨fun t ht => ?_, by simp only; rw [inUse_append]; omega⟩
    rcases List.mem_append.mp ht with h1 | h1
    · exact hwf t h1
    · simp at h1; exact h1 ▸ hs
  | @transferOut i hi =>
    refine ⟨fun t ht => hwf t (List.mem_of_mem_eraseIdx ht), ?_⟩
    have := inUse_erase h.sbs i hi
    simp only; omega

/-- The shipped drain inside HoardSuperblockHeader::malloc: objects move to
    the freelist but the statistics are not told. -/
def shippedDrain (h : Acct) (i : Nat) (hi : i < h.sbs.length) : Acct :=
  ⟨h.sbs.set i {h.sbs[i] with free := h.sbs[i].free + h.sbs[i].delayed, delayed := 0}, h.u⟩

/-- The statsdrift.cpp scenario in miniature: a superblock with 100 delayed
    frees is drained without accounting, and (★) fails by exactly 100. -/
theorem shipped_drain_breaks :
    let h : Acct := ⟨[⟨4092, 1, 100⟩], 4091⟩
    h.Inv ∧ ¬ (shippedDrain h 0 (by decide)).Inv ∧
      (shippedDrain h 0 (by decide)).u = inUse (shippedDrain h 0 (by decide)).sbs + 100 := by
  refine ⟨⟨by simp [Sb.WF], by decide⟩, fun ⟨_, h2⟩ => absurd h2 (by decide), by decide⟩

end Hoard
