/-
  How much memory a thread-local allocation buffer can hold (tlab.h).

  The TLAB keeps one LIFO bin per small size class and a running byte count
  `_localHeapBytes`, with an adaptive capacity `T = _adaptiveThreshold`
  (64KB initially, doubling up to LocalHeapThreshold = 16MB).

  tlab.h claims "_localHeapBytes ≤ _adaptiveThreshold ≤ LocalHeapThreshold
  always". That is false: free() checks the threshold, but refill() does
  not. A refill of an empty bin adds up to T/8 bytes (batch ≤ T / (8·cs),
  capped at 64 objects) regardless of what the other bins already hold, so
  each of the N small-object bins can carry a refill's leftovers on top
  of a TLAB that free() has already filled to T. (`refill_exceeds`.)

  What does hold, for every interleaving of the TLAB's operations, is
      Σ bins  ≤  T + Σ_c min(bin_c, T/8)  ≤  T · (1 + N/8)
  (`tlab_bound`): at most 6 × T = 96MB per thread at the 16MB cap with all
  N = 40 classes cached (3.5 × T = 56MB with the 20 classes up to 1KB), not
  16MB. The bound is still a per-thread constant, so Hoard's O(P) blowup
  term is unaffected (HeapBound.program_bound charges L ≤ this). The C++
  comments are corrected to state it.
-/
namespace Hoard

def lsum : List Nat → Nat
  | [] => 0
  | x :: l => x + lsum l

theorem lsum_set : ∀ (l : List Nat) (i x : Nat) (hi : i < l.length),
    lsum (l.set i x) + l[i] = lsum l + x
  | [], _, _, hi => absurd hi (Nat.not_lt_zero _)
  | y :: l, 0, x, _ => by simp [lsum]; omega
  | y :: l, i + 1, x, hi => by
    have := lsum_set l i x (by simp at hi; omega)
    simp [lsum]; omega

theorem getElem_le_lsum : ∀ (l : List Nat) (i : Nat) (hi : i < l.length), l[i] ≤ lsum l
  | [], _, hi => absurd hi (Nat.not_lt_zero _)
  | y :: l, 0, _ => by simp [lsum]
  | y :: l, i + 1, hi => by
    have := getElem_le_lsum l i (by simp at hi; omega)
    simp [lsum]; omega

theorem lsum_le_length_mul (l : List Nat) (m : Nat) (h : ∀ x ∈ l, x ≤ m) :
    lsum l ≤ l.length * m := by
  induction l with
  | nil => simp [lsum]
  | cons x l ih =>
    simp only [lsum, List.length_cons, Nat.succ_mul]
    have := h x (by simp); have := ih (fun y hy => h y (by simp [hy])); omega

theorem lsum_map_min_le (l : List Nat) (m : Nat) :
    lsum (l.map (min · m)) ≤ l.length * m :=
  Nat.le_trans
    (lsum_le_length_mul _ m (fun x hx => by
      simp only [List.mem_map] at hx; obtain ⟨y, _, rfl⟩ := hx; exact Nat.min_le_right _ _))
    (by simp)

structure Tlab where
  bins : List Nat   -- bytes held per size class
  bytes : Nat       -- _localHeapBytes
  t : Nat           -- _adaptiveThreshold
deriving Repr

section
variable (M : Nat)  -- LocalHeapThreshold

inductive TStep : Tlab → Tlab → Prop
  /-- malloc fast path: pop one object of class size cs from bin i. -/
  | mallocHit {s : Tlab} {i cs : Nat} (hi : i < s.bins.length) (h : cs ≤ s.bins[i]) :
      TStep s ⟨s.bins.set i (s.bins[i] - cs), s.bytes - cs, s.t⟩
  /-- refill(c) of an EMPTY bin: `batch ≤ T/(8·cs)` (or 1) objects fetched,
      one returned to the caller, the rest binned. No headroom check. -/
  | refill {s : Tlab} {i cs b : Nat} (hi : i < s.bins.length) (h0 : s.bins[i] = 0)
      (hb : b = 1 ∨ (1 ≤ b ∧ 8 * cs * b ≤ s.t)) :
      TStep s ⟨s.bins.set i ((b - 1) * cs), s.bytes + (b - 1) * cs, s.t⟩
  /-- free fast path (local superblock, room left). -/
  | freeFast {s : Tlab} {i cs : Nat} (hi : i < s.bins.length) (h : s.bytes + cs ≤ s.t) :
      TStep s ⟨s.bins.set i (s.bins[i] + cs), s.bytes + cs, s.t⟩
  /-- freeOverflow: flushBin moved n ≥ 1 objects home, then the freed object
      is binned. -/
  | freeFlush {s : Tlab} {i cs n : Nat} (hi : i < s.bins.length) (hn : 1 ≤ n)
      (h : n * cs ≤ s.bins[i]) :
      TStep s ⟨s.bins.set i (s.bins[i] - n * cs + cs), s.bytes - n * cs + cs, s.t⟩
  /-- maybeGrowThreshold. -/
  | grow {s : Tlab} : TStep s ⟨s.bins, s.bytes, min (2 * s.t) M⟩
  /-- Objects that go straight to the parent heap leave the TLAB unchanged. -/
  | parent {s : Tlab} : TStep s s

def Tlab.Inv (s : Tlab) : Prop :=
  s.bytes = lsum s.bins ∧ s.t ≤ M ∧
  lsum s.bins ≤ s.t + lsum (s.bins.map (min · (s.t / 8)))

end

private theorem lsum_map_set (l : List Nat) (i x m : Nat) (hi : i < l.length) :
    lsum ((l.set i x).map (min · m)) + min l[i] m = lsum (l.map (min · m)) + min x m := by
  rw [List.map_set]
  have := lsum_set (l.map (min · m)) i (min x m) (by simp [hi])
  simp only [List.getElem_map] at this; omega

private theorem lsum_map_mono (l : List Nat) {m m' : Nat} (h : m ≤ m') :
    lsum (l.map (min · m)) ≤ lsum (l.map (min · m')) := by
  induction l with
  | nil => simp [lsum]
  | cons x l ih =>
    simp only [List.map_cons, lsum]
    have : min x m ≤ min x m' := by omega
    omega

private theorem min_sub_le (x y m : Nat) (h : y ≤ x) : min x m ≤ min y m + (x - y) := by
  omega

private theorem min_add_le (x d m : Nat) : min (x + d) m ≤ min x m + d := by omega

theorem tstep_preserves {M : Nat} {s s' : Tlab} (h : TStep M s s') (hi : s.Inv M) :
    s'.Inv M := by
  obtain ⟨hb, ht, hbound⟩ := hi
  cases h with
  | @mallocHit i cs hi' hc =>
    have e1 := lsum_set s.bins i (s.bins[i] - cs) hi'
    have e2 := lsum_map_set s.bins i (s.bins[i] - cs) (s.t / 8) hi'
    have := min_sub_le s.bins[i] (s.bins[i] - cs) (s.t / 8) (Nat.sub_le _ _)
    generalize s.bins[i] = x at *
    generalize min x (s.t / 8) = mx at *
    generalize min (x - cs) (s.t / 8) = my at *
    refine ⟨by simp only; omega, ht, by simp only; omega⟩
  | @refill i cs b hi' h0 hbb =>
    have e1 := lsum_set s.bins i ((b - 1) * cs) hi'
    have e2 := lsum_map_set s.bins i ((b - 1) * cs) (s.t / 8) hi'
    have hle : (b - 1) * cs ≤ s.t / 8 := by
      rcases hbb with rfl | ⟨h1, h2⟩
      · simp
      · have : 8 * ((b - 1) * cs) ≤ s.t := by
          have : (b - 1) * cs ≤ b * cs := Nat.mul_le_mul_right _ (Nat.sub_le _ _)
          rw [Nat.mul_assoc, Nat.mul_comm cs b] at h2; omega
        omega
    have : min ((b - 1) * cs) (s.t / 8) = (b - 1) * cs := Nat.min_eq_left hle
    rw [h0] at e1 e2
    refine ⟨by simp only; omega, ht, by simp only; omega⟩
  | @freeFast i cs hi' hc =>
    have e1 := lsum_set s.bins i (s.bins[i] + cs) hi'
    have e2 := lsum_map_set s.bins i (s.bins[i] + cs) (s.t / 8) hi'
    have := min_add_le s.bins[i] cs (s.t / 8)
    generalize s.bins[i] = x at *
    generalize min x (s.t / 8) = mx at *
    generalize min (x + cs) (s.t / 8) = my at *
    refine ⟨by simp only; omega, ht, by simp only; omega⟩
  | @freeFlush i cs n hi' hn hc =>
    have hcs : cs ≤ n * cs := by
      have := Nat.mul_le_mul_right cs hn; simpa using this
    -- omega atomizes `x - n * cs` whole (nonlinear subtrahend): name it.
    generalize n * cs = ncs at *
    have e1 := lsum_set s.bins i (s.bins[i] - ncs + cs) hi'
    have e2 := lsum_map_set s.bins i (s.bins[i] - ncs + cs) (s.t / 8) hi'
    have hm := min_sub_le s.bins[i] (s.bins[i] - ncs + cs) (s.t / 8) (by omega)
    have hle := getElem_le_lsum s.bins i hi'
    refine ⟨by simp only; omega, ht, by simp only; omega⟩
  | grow =>
    have := lsum_map_mono s.bins (m := s.t / 8) (m' := min (2 * s.t) M / 8)
      (by omega)
    refine ⟨hb, by simp only; omega, by simp only; omega⟩
  | parent => exact ⟨hb, ht, hbound⟩

inductive TReach (M nbins t0 : Nat) : Tlab → Prop
  | init : TReach M nbins t0 ⟨List.replicate nbins 0, 0, t0⟩
  | step {s s' : Tlab} : TReach M nbins t0 s → TStep M s s' → TReach M nbins t0 s'

theorem treach_length {M nbins t0 : Nat} {s : Tlab} (h : TReach M nbins t0 s) :
    s.bins.length = nbins := by
  induction h with
  | init => simp
  | step _ hs ih => cases hs <;> simp [ih]

/-- The TLAB never holds more than T·(1 + N/8) bytes, N = number of bins. -/
theorem tlab_bound {M nbins t0 : Nat} (ht0 : t0 ≤ M) {s : Tlab} (h : TReach M nbins t0 s) :
    8 * s.bytes ≤ 8 * s.t + nbins * s.t ∧ s.t ≤ M := by
  have inv : s.Inv M := by
    induction h with
    | init =>
      refine ⟨?_, ht0, ?_⟩
      · suffices ∀ n, lsum (List.replicate n 0) = 0 by simp [this]
        intro n; induction n with
        | zero => rfl
        | succ n ih => simp [List.replicate_succ, lsum, ih]
      · suffices ∀ n, lsum (List.replicate n 0) = 0 by simp [this]
        intro n; induction n with
        | zero => rfl
        | succ n ih => simp [List.replicate_succ, lsum, ih]
    | step _ hs ih => exact tstep_preserves hs ih
  obtain ⟨hb, ht, hbound⟩ := inv
  have hm := lsum_map_min_le s.bins (s.t / 8)
  rw [treach_length h] at hm
  have : 8 * (nbins * (s.t / 8)) ≤ nbins * s.t := by
    rw [← Nat.mul_assoc, Nat.mul_comm 8 nbins, Nat.mul_assoc]
    exact Nat.mul_le_mul_left _ (Nat.mul_div_le s.t 8)
  exact ⟨by omega, ht⟩

/-- All 40 small-object bins cached (HOARD_TLAB_MAX_OBJECT = 32768, the
    default on Linux and macOS), 16MB cap: at most 96MB per TLAB. -/
theorem tlab_bound_hoard {s : Tlab}
    (h : TReach (16 * 1024 * 1024) 40 65536 s) : s.bytes ≤ 96 * 1024 * 1024 := by
  have := tlab_bound (by decide) h; omega

/-- 20 small-object bins (classes up to 1024 bytes: HOARD_TLAB_MAX_OBJECT =
    1024, the Windows default), 16MB cap: at most 56MB per TLAB. -/
theorem tlab_bound_hoard_1k {s : Tlab}
    (h : TReach (16 * 1024 * 1024) 20 65536 s) : s.bytes ≤ 56 * 1024 * 1024 := by
  have := tlab_bound (by decide) h; omega

/-- The documented invariant `_localHeapBytes ≤ _adaptiveThreshold` fails:
    free() fills bin 0 to T, then a refill of the empty bin 1 adds more.
    (T = 64 bytes keeps the witness small: four 16-byte frees, then a
    refill with cs = 1, b = 8, which satisfies 8·cs·b ≤ T.) -/
theorem refill_exceeds : ∃ s, TReach 64 2 64 s ∧ s.bytes > s.t := by
  have r0 : TReach 64 2 64 ⟨[0, 0], 0, 64⟩ := .init
  have r1 := TReach.step r0 (.freeFast (s := ⟨[0, 0], 0, 64⟩) (i := 0) (cs := 16) (by decide) (by decide))
  have r2 := TReach.step r1 (.freeFast (s := ⟨[16, 0], 16, 64⟩) (i := 0) (cs := 16) (by decide) (by decide))
  have r3 := TReach.step r2 (.freeFast (s := ⟨[32, 0], 32, 64⟩) (i := 0) (cs := 16) (by decide) (by decide))
  have r4 := TReach.step r3 (.freeFast (s := ⟨[48, 0], 48, 64⟩) (i := 0) (cs := 16) (by decide) (by decide))
  have r5 := TReach.step r4
    (.refill (s := ⟨[64, 0], 64, 64⟩) (i := 1) (cs := 1) (b := 8) (by decide) (by decide)
      (Or.inr ⟨by decide, by decide⟩))
  exact ⟨_, r5, by decide⟩

end Hoard
