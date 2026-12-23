/-
  The bound on a superblock's lock-free delayed-free queue
  (HoardSuperblockHeader::tryPushDelayedFree / drainDelayedFrees).

  The cap `maxDelayedFrees()` is what keeps cross-thread frees inside the
  blowup bound (HeapBound.program_bound charges ≤ maxDelayed objects per
  superblock). It must therefore hold for ANY number of concurrent pushers.

  Shipped push:   if (count.load() >= max) fail;  count.fetch_add(1); push
    The check and the increment are separate steps, so every thread that
    loads before any of them increments passes: N pushers overshoot to
    max + N - 1. (`shipped_overshoots`; TLC finds the same trace in
    formal/tla/HoardLocking.tla with FixedPush = FALSE.)

  Fixed push:     if (count.fetch_add(1) >= max) { count.fetch_sub(1); fail; }
                  push
  Drain:          list := popAll();  ...;  count.fetch_sub(drained)

  Threads are interchangeable, so the state records how many are in each
  phase; the proof therefore covers every number of threads and every
  interleaving.
-/
namespace Hoard

structure DQ where
  cnt : Nat   -- _delayedFreeCount
  q : Nat     -- objects actually linked into the queue
  linking : Nat  -- pushers past a successful fetch_add, not yet linked
  undoing : Nat  -- pushers past a failed fetch_add, not yet undone
  popped : Nat   -- drained by popAll, not yet subtracted
deriving Repr

inductive DQStep (max : Nat) : DQ → DQ → Prop
  | faaOk {s : DQ} : s.cnt < max →
      DQStep max s {s with cnt := s.cnt + 1, linking := s.linking + 1}
  | faaFail {s : DQ} : max ≤ s.cnt →
      DQStep max s {s with cnt := s.cnt + 1, undoing := s.undoing + 1}
  | undo {s : DQ} : 0 < s.undoing →
      DQStep max s {s with cnt := s.cnt - 1, undoing := s.undoing - 1}
  | link {s : DQ} : 0 < s.linking →
      DQStep max s {s with q := s.q + 1, linking := s.linking - 1}
  | popAll {s : DQ} :
      DQStep max s {s with q := 0, popped := s.popped + s.q}
  | sub {s : DQ} {d : Nat} : d ≤ s.popped →
      DQStep max s {s with cnt := s.cnt - d, popped := s.popped - d}

def DQ.Inv (max : Nat) (s : DQ) : Prop :=
  s.cnt = s.q + s.linking + s.undoing + s.popped ∧ s.q + s.linking ≤ max

theorem dq_preserves {max : Nat} {s s' : DQ} (h : DQStep max s s') (hi : s.Inv max) :
    s'.Inv max := by
  unfold DQ.Inv at *; cases h <;> simp only <;> omega

inductive DQReach (max : Nat) : DQ → Prop
  | init : DQReach max ⟨0, 0, 0, 0, 0⟩
  | step {s s' : DQ} : DQReach max s → DQStep max s s' → DQReach max s'

/-- The queue never holds more than `maxDelayedFrees()` objects, however
    many threads push concurrently. -/
theorem dq_bound {max : Nat} {s : DQ} (h : DQReach max s) : s.q ≤ max := by
  have : s.Inv max := by
    induction h with
    | init => unfold DQ.Inv; simp
    | step _ hs ih => exact dq_preserves hs ih
  exact Nat.le_trans (Nat.le_add_right _ _) this.2

/-! The shipped push, for contrast. -/

structure DQs where
  cnt : Nat
  q : Nat
  checked : Nat    -- passed the load-check, not yet incremented
  linking : Nat
deriving Repr

inductive DQsStep (max : Nat) : DQs → DQs → Prop
  | check {s : DQs} : s.cnt < max → DQsStep max s {s with checked := s.checked + 1}
  | inc {s : DQs} : 0 < s.checked →
      DQsStep max s {s with cnt := s.cnt + 1, checked := s.checked - 1,
                            linking := s.linking + 1}
  | link {s : DQs} : 0 < s.linking →
      DQsStep max s {s with q := s.q + 1, linking := s.linking - 1}

inductive DQsReach (max : Nat) : DQs → Prop
  | init : DQsReach max ⟨0, 0, 0, 0⟩
  | step {s s' : DQs} : DQsReach max s → DQsStep max s s' → DQsReach max s'

/-- Two pushers both pass the check of an empty queue with cap 1. -/
theorem shipped_overshoots : ∃ s, DQsReach 1 s ∧ s.q = 2 := by
  refine ⟨⟨2, 2, 0, 0⟩, ?_, rfl⟩
  have r0 : DQsReach 1 ⟨0, 0, 0, 0⟩ := .init
  have r1 : DQsReach 1 ⟨0, 0, 1, 0⟩ := .step r0 (.check (s := ⟨0, 0, 0, 0⟩) (by decide))
  have r2 : DQsReach 1 ⟨0, 0, 2, 0⟩ := .step r1 (.check (s := ⟨0, 0, 1, 0⟩) (by decide))
  have r3 : DQsReach 1 ⟨1, 0, 1, 1⟩ := .step r2 (.inc (s := ⟨0, 0, 2, 0⟩) (by decide))
  have r4 : DQsReach 1 ⟨2, 0, 0, 2⟩ := .step r3 (.inc (s := ⟨1, 0, 1, 1⟩) (by decide))
  have r5 : DQsReach 1 ⟨2, 1, 0, 1⟩ := .step r4 (.link (s := ⟨2, 0, 0, 2⟩) (by decide))
  exact .step r5 (.link (s := ⟨2, 1, 0, 1⟩) (by decide))

/-- ...and in general N pushers reach max + N - 1. -/
theorem shipped_overshoot_n (max N : Nat) (hm : 0 < max) :
    ∃ s, DQsReach max s ∧ s.q = max - 1 + N := by
  -- fill to max - 1 one push at a time, then N pushers check together
  have fill : ∀ j, j ≤ max - 1 → DQsReach max ⟨j, j, 0, 0⟩ := by
    intro j hj
    induction j with
    | zero => exact .init
    | succ j ih =>
      have r := ih (by omega)
      have r1 := DQsReach.step r (.check (s := ⟨j, j, 0, 0⟩) (by simp only; omega))
      have r2 := DQsReach.step r1 (.inc (s := ⟨j, j, 0 + 1, 0⟩) (by simp))
      have r3 := DQsReach.step r2 (.link (s := ⟨j + 1, j, 0, 0 + 1⟩) (by simp))
      simpa using r3
  have base := fill (max - 1) (Nat.le_refl _)
  have checks : ∀ i, i ≤ N → DQsReach max ⟨max - 1, max - 1, i, 0⟩ := by
    intro i hi
    induction i with
    | zero => exact base
    | succ i ih => exact .step (ih (by omega)) (.check (s := ⟨max - 1, max - 1, i, 0⟩) (by simp only; omega))
  have incs : ∀ i, i ≤ N → DQsReach max ⟨max - 1 + i, max - 1, N - i, i⟩ := by
    intro i hi
    induction i with
    | zero => simpa using checks N (Nat.le_refl _)
    | succ i ih =>
      have r := DQsReach.step (ih (by omega))
        (.inc (s := ⟨max - 1 + i, max - 1, N - i, i⟩) (by simp only; omega))
      have e : ({ cnt := max - 1 + i, q := max - 1, checked := N - i, linking := i } : DQs)
          = ⟨max - 1 + i, max - 1, N - i, i⟩ := rfl
      simp only at r
      rw [show max - 1 + i + 1 = max - 1 + (i + 1) by omega,
          show N - i - 1 = N - (i + 1) by omega] at r
      exact r
  have links : ∀ i, i ≤ N → DQsReach max ⟨max - 1 + N, max - 1 + i, 0, N - i⟩ := by
    intro i hi
    induction i with
    | zero => simpa using incs N (Nat.le_refl _)
    | succ i ih =>
      have r := DQsReach.step (ih (by omega))
        (.link (s := ⟨max - 1 + N, max - 1 + i, 0, N - i⟩) (by simp only; omega))
      simp only at r
      rw [show max - 1 + i + 1 = max - 1 + (i + 1) by omega,
          show N - i - 1 = N - (i + 1) by omega] at r
      exact r
  exact ⟨_, links N (Nat.le_refl _), rfl⟩

end Hoard
