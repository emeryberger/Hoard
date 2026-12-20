/-
  Hoard's memory-consumption (blowup) bound, for one size class.

  Model. A per-thread heap holds `n` superblocks of capacity `c` objects,
  so `a = c·n`; `u` is its recorded in-use count (HoardManager::_stats);
  `f` (ghost) is the number of free slots in its current superblock
  (ManageOneSuperblock::_current). Its operations, as implemented:

    alloc    (getObject hit)           u < a, f > 0     u ↦ u+1, f ↦ f-1
    drainCur (getObject: delayed frees on the current superblock)
                                       f + d ≤ c        u ↦ u-d, f ↦ f+d
    switch   (slowMallocPath installs a superblock from the heap's lists,
              draining its d delayed frees)
                                       f = 0, d ≤ f' ≤ c
                                                        u ↦ u-d, f ↦ f'
    grow     (getAnotherSuperblock)    u = a, f = 0     n ↦ n+1, u ↦ u+w+1,
                                                        f ↦ c-w-1; w < c live
                                                        objects it already had
    free / freeMany / locked remote free / transfer drain
                                       u ↦ u-d, THEN the release loop
    release loop (slowPathFree)        while crossed(u, a, K):
                                         give away a superblock with w in use

  The two refill drains (drainCur, switch) lower `u` WITHOUT the threshold
  test: the drained objects are free slots of the superblock the heap is
  about to allocate from, and testing there made the heap give that very
  superblock away and fetch it straight back (superblock ping-pong through
  the global heap). Every other decrement is followed by the release loop,
  which runs until the heap is back above the threshold (the shipped code
  tested `freeMany` once and released once).

  The price is one superblock per class. `u + f` never drops on an untested
  drain, so the invariant is `7a ≤ 8(u + f) + 7(K + c)`, and `f ≤ c` gives
  the bound actually stated below. The exact `7(K + c)` bound is not
  inductive under the untested drain (`untested_drain_exceeds_exact_bound`).

  Results.
  * `step_preserves` / `reachable_inv` / `inv_bound`: every reachable heap
    state satisfies
        7a ≤ 8u + 7K + 15c                                   (per-heap bound)
  * `program_bound`: objects parked in delayed queues (≤ maxDelayed per
    superblock) and TLAB-cached objects count in `u` but are free for the
    program. With uProg live objects and L objects in the TLAB,
        4a ≤ 8(uProg + L) + 7K + 15c       for every Hoard size class,
    i.e. allocated ≤ 2 × (live + TLAB) + (7K + 15c)/4: bounded blowup.
  * `system_bound`: for P heaps sharing a global heap, the number M of
    superblocks ever mapped satisfies 7c·M ≤ 8·Umax + P(7K + 15c), where
    Umax is the high-water mark of total recorded use: Hoard's theorem
    A(t) = O(U(t) + P).
-/
import HoardFormal.Threshold
import HoardFormal.SizeClasses

namespace Hoard

structure Heap where
  n : Nat   -- superblocks owned
  u : Nat   -- recorded in-use objects
  f : Nat   -- ghost: free slots in the current superblock
deriving DecidableEq, Repr

section
variable (c k : Nat)

/-- The release loop of `slowPathFree`. Each iteration gives away a
    superblock with `w` objects in use. `w ≤ c` and `u ≤ w + c·(n-1)` hold
    because the in-use counts of the `n` superblocks sum to `u` and each is at
    most `c`. (`f` is carried along unchanged; the step that runs the loop
    may set it to anything ≤ c, which covers giving away the current
    superblock.) -/
inductive Release : Heap → Heap → Prop
  | done {h : Heap} : ¬ crossed h.u (c * h.n) k → Release h h
  | give {n u f w : Nat} {h' : Heap} :
      crossed u (c * (n + 1)) k → w ≤ c → w ≤ u → u ≤ w + c * n →
      Release ⟨n, u - w, f⟩ h' → Release ⟨n + 1, u, f⟩ h'

inductive Step : Heap → Heap → Prop
  | alloc {h : Heap} : h.u < c * h.n → 0 < h.f → Step h ⟨h.n, h.u + 1, h.f - 1⟩
  | drainCur {h : Heap} {d : Nat} : d ≤ h.u → h.f + d ≤ c →
      Step h ⟨h.n, h.u - d, h.f + d⟩
  | switch {h : Heap} {d f' : Nat} : h.f = 0 → d ≤ h.u → d ≤ f' → f' ≤ c →
      Step h ⟨h.n, h.u - d, f'⟩
  | grow {h : Heap} {w : Nat} : h.u = c * h.n → h.f = 0 → w < c →
      Step h ⟨h.n + 1, h.u + w + 1, c - w - 1⟩
  | dec {h h' : Heap} {d f' : Nat} : d ≤ h.u → f' ≤ c →
      Release c k ⟨h.n, h.u - d, f'⟩ h' → Step h h'

def WF (h : Heap) : Prop := h.u ≤ c * h.n

def Inv (h : Heap) : Prop :=
  WF c h ∧ h.f ≤ c ∧ 7 * (c * h.n) ≤ 8 * (h.u + h.f) + 7 * (k + c)

/-- The bound of the shipped code before the refill drain skipped its test:
    exact, with no allowance for the current superblock. -/
def ExactInv (h : Heap) : Prop := WF c h ∧ 7 * (c * h.n) ≤ 8 * h.u + 7 * (k + c)

end

theorem inv_bound {c k : Nat} {h : Heap} (hi : Inv c k h) :
    7 * (c * h.n) ≤ 8 * h.u + 7 * k + 15 * c := by
  obtain ⟨_, hf, hb⟩ := hi; omega

theorem release_post {c k : Nat} {h h' : Heap} (hr : Release c k h h') (hw : WF c h) :
    WF c h' ∧ ¬ crossed h'.u (c * h'.n) k ∧ h'.n ≤ h.n ∧ h'.f = h.f := by
  induction hr with
  | done hc => exact ⟨hw, hc, Nat.le_refl _, rfl⟩
  | @give n u f w h' hc hwc hwu hun _ ih =>
    have : WF c ⟨n, u - w, f⟩ := by unfold WF; simp only; omega
    have ⟨a, b, d, e⟩ := ih this
    exact ⟨a, b, by simp only at d ⊢; omega, by simp only at e ⊢; exact e⟩

/-- The release loop always terminates: from any well-formed state there is
    a (unique-up-to-choice) final state. -/
theorem release_total (c k : Nat) : ∀ (h : Heap), WF c h → ∃ h', Release c k h h'
  | ⟨0, u, f⟩, hw => by
    refine ⟨⟨0, u, f⟩, Release.done ?_⟩
    unfold crossed; simp only [Nat.mul_zero]; omega
  | ⟨n + 1, u, f⟩, hw => by
    by_cases hc : crossed u (c * (n + 1)) k
    · -- give away a superblock holding w = max 0 (u - c·n) objects
      unfold WF at hw; simp only [Nat.mul_succ] at hw
      have ⟨h', hr⟩ := release_total c k ⟨n, u - (u - c * n), f⟩
        (by unfold WF; simp only; omega)
      exact ⟨h', Release.give hc (by omega) (by omega) (by omega) hr⟩
    · exact ⟨_, Release.done hc⟩

theorem step_preserves {c k : Nat} {h h' : Heap} (hs : Step c k h h') (hi : Inv c k h) :
    Inv c k h' := by
  obtain ⟨hw, hf, hb⟩ := hi
  unfold WF at hw
  cases hs with
  | alloc hu hf0 =>
    exact ⟨by unfold WF; simp only; omega, by simp only; omega, by simp only; omega⟩
  | drainCur hd hfd =>
    exact ⟨by unfold WF; simp only; omega, by simp only; omega, by simp only; omega⟩
  | switch hf0 hd hdf hfc =>
    exact ⟨by unfold WF; simp only; omega, hfc, by simp only; omega⟩
  | @grow w hu hf0 hwc =>
    refine ⟨by unfold WF; simp only [Nat.mul_succ]; omega, by simp only; omega, ?_⟩
    simp only [Nat.mul_succ]; omega
  | @dec h' d f' hd hfc hr =>
    have ⟨w', hc, _, hf'⟩ := release_post hr (by unfold WF; simp only; omega)
    have := not_crossed_bound hc
    exact ⟨w', by simp only at hf'; omega, by omega⟩

inductive Reachable (c k : Nat) : Heap → Prop
  | init : Reachable c k ⟨0, 0, 0⟩
  | step {h h' : Heap} : Reachable c k h → Step c k h h' → Reachable c k h'

theorem reachable_inv {c k : Nat} {h : Heap} (hr : Reachable c k h) : Inv c k h := by
  induction hr with
  | init => exact ⟨by unfold WF; simp, by simp, by simp⟩
  | step _ hs ih => exact step_preserves hs ih

/-- Why the bound carries the extra superblock: the exact bound is not
    inductive under the untested refill drain. A 64-byte heap (c = 4092,
    K = 8192) of 100 superblocks sitting at the exact bound drains one
    superblock's worth of delayed frees (maxDelayed = 256) into its current
    superblock and is left past it, with nothing given back. (`Inv`, which
    counts those free slots, still holds.) -/
theorem untested_drain_exceeds_exact_bound :
    ExactInv 4092 8192 ⟨100, 347302, 0⟩ ∧
    Step 4092 8192 ⟨100, 347302, 0⟩ ⟨100, 347046, 256⟩ ∧
    ¬ ExactInv 4092 8192 ⟨100, 347046, 256⟩ ∧
    Inv 4092 8192 ⟨100, 347046, 256⟩ := by
  refine ⟨by unfold ExactInv WF; decide,
          Step.drainCur (h := ⟨100, 347302, 0⟩) (d := 256) (by decide) (by decide),
          by unfold ExactInv WF; decide, by unfold Inv WF; decide⟩

/-- Program-level bound. `uProg` objects are live for the program, `L` sit in
    TLAB bins, and at most `maxDelayed c` per superblock sit in delayed
    queues; all of them count in `u`. -/
theorem program_bound {c k : Nat} {h : Heap} (hi : Inv c k h)
    (uProg L D : Nat) (hu : h.u = uProg + L + D)
    (hD : D ≤ maxDelayed c * h.n) (hc : 7 ≤ c) :
    4 * (c * h.n) ≤ 8 * (uProg + L) + 7 * k + 15 * c := by
  have hb := inv_bound hi
  have h8 : 8 * maxDelayed c ≤ 3 * c := maxDelayed_le_three_eighths c hc
  have hm : 8 * maxDelayed c * h.n ≤ 3 * c * h.n := Nat.mul_le_mul_right _ h8
  rw [Nat.mul_assoc, Nat.mul_assoc] at hm
  omega

/-- The same bound, instantiated for every real size class. -/
theorem program_bound_classes {sz : Nat} (hsz : sz ∈ sizeClasses) {h : Heap}
    (hr : Reachable (capacity sz) (slack sz) h)
    (uProg L D : Nat) (hu : h.u = uProg + L + D)
    (hD : D ≤ maxDelayed (capacity sz) * h.n) :
    4 * (capacity sz * h.n) ≤
      8 * (uProg + L) + 7 * slack sz + 15 * capacity sz :=
  program_bound (reachable_inv hr) uProg L D hu hD (capacity_ge_seven sz hsz)

/-! ### The whole system: P per-thread heaps and the global heap -/

/-- Σ_{i<p} f i. -/
def tot (f : Nat → Nat) : Nat → Nat
  | 0 => 0
  | p + 1 => tot f p + f p

def upd (hs : Nat → Heap) (i : Nat) (h : Heap) : Nat → Heap :=
  fun j => if j = i then h else hs j

theorem tot_upd (f : Heap → Nat) (hs : Nat → Heap) (i : Nat) (h : Heap) :
    ∀ p, i < p → tot (fun j => f (upd hs i h j)) p + f (hs i) =
                 tot (fun j => f (hs j)) p + f h
  | 0, hp => absurd hp (Nat.not_lt_zero _)
  | p + 1, hp => by
    simp only [tot]
    by_cases hip : i = p
    · subst hip
      have : tot (fun j => f (upd hs i h j)) i = tot (fun j => f (hs j)) i := by
        apply tot_congr; intro j hj; simp [upd, Nat.ne_of_lt hj]
      rw [this]; simp only [upd, ↓reduceIte]; omega
    · have ih := tot_upd f hs i h p (by omega)
      simp only [upd, Ne.symm hip, ↓reduceIte] at ih ⊢; omega
where
  tot_congr {f g : Nat → Nat} : ∀ {p}, (∀ j, j < p → f j = g j) → tot f p = tot g p
    | 0, _ => rfl
    | p + 1, hfg => by
      simp only [tot]; rw [tot_congr (fun j hj => hfg j (by omega)), hfg p (by omega)]

theorem tot_bound {c k : Nat} (hs : Nat → Heap) :
    ∀ p, (∀ i, i < p → Inv c k (hs i)) →
      7 * tot (fun i => c * (hs i).n) p ≤
        8 * tot (fun i => (hs i).u) p + p * (7 * k + 15 * c)
  | 0, _ => by simp [tot]
  | p + 1, hi => by
    have ih := tot_bound hs p (fun i hip => hi i (by omega))
    have hb := inv_bound (hi p (by omega))
    simp only [tot, Nat.succ_mul] at ih ⊢
    omega

structure Sys where
  hs : Nat → Heap   -- per-thread heaps 0..P-1
  g : Nat           -- superblocks of this class in the global heap
  m : Nat           -- superblocks ever mapped from the OS
  umax : Nat        -- ghost: high-water mark of Σ u

def Sys.totN (P : Nat) (s : Sys) : Nat := tot (fun i => (s.hs i).n) P
def Sys.totA (c P : Nat) (s : Sys) : Nat := tot (fun i => c * (s.hs i).n) P
def Sys.totU (P : Nat) (s : Sys) : Nat := tot (fun i => (s.hs i).u) P

section
variable (c k P : Nat)

/-- One heap takes a step. Superblocks it releases go to the global heap;
    `grow` takes one from the global heap if it has any, else maps a fresh
    one. -/
inductive SysStep : Sys → Sys → Prop
  | local {s : Sys} {i : Nat} {h' : Heap} :
      i < P → Step c k (s.hs i) h' →
      -- not a grow
      h'.n ≤ (s.hs i).n →
      SysStep s ⟨upd s.hs i h', s.g + ((s.hs i).n - h'.n), s.m,
                 max s.umax (Sys.totU P ⟨upd s.hs i h', 0, 0, 0⟩)⟩
  | growGlobal {s : Sys} {i w : Nat} :
      i < P → 0 < s.g → Step c k (s.hs i) ⟨(s.hs i).n + 1, (s.hs i).u + w + 1, c - w - 1⟩ →
      SysStep s ⟨upd s.hs i ⟨(s.hs i).n + 1, (s.hs i).u + w + 1, c - w - 1⟩, s.g - 1, s.m,
                 max s.umax (Sys.totU P ⟨upd s.hs i ⟨(s.hs i).n + 1, (s.hs i).u + w + 1, c - w - 1⟩, 0, 0, 0⟩)⟩
  | growMmap {s : Sys} {i : Nat} :
      i < P → s.g = 0 → Step c k (s.hs i) ⟨(s.hs i).n + 1, (s.hs i).u + 1, c - 1⟩ →
      SysStep s ⟨upd s.hs i ⟨(s.hs i).n + 1, (s.hs i).u + 1, c - 1⟩, 0, s.m + 1,
                 max s.umax (Sys.totU P ⟨upd s.hs i ⟨(s.hs i).n + 1, (s.hs i).u + 1, c - 1⟩, 0, 0, 0⟩)⟩

def SysInv (s : Sys) : Prop :=
  (∀ i, i < P → Inv c k (s.hs i)) ∧
  s.m = Sys.totN P s + s.g ∧
  Sys.totU P s ≤ s.umax ∧
  7 * (c * s.m) ≤ 8 * s.umax + P * (7 * k + 15 * c)

inductive SysReachable : Sys → Prop
  | init : SysReachable ⟨fun _ => ⟨0, 0, 0⟩, 0, 0, 0⟩
  | step {s s' : Sys} : SysReachable s → SysStep c k P s s' → SysReachable s'
end

private theorem tot_zero : ∀ p, tot (fun _ => 0) p = 0
  | 0 => rfl
  | p + 1 => by simp [tot, tot_zero p]

private theorem inv_upd {c k : Nat} {hs : Nat → Heap} {i P : Nat} {h : Heap}
    (hall : ∀ j, j < P → Inv c k (hs j)) (hh : Inv c k h) :
    ∀ j, j < P → Inv c k (upd hs i h j) := by
  intro j hj; unfold upd; split
  · exact hh
  · exact hall j hj

theorem sysStep_preserves {c k P : Nat} {s s' : Sys} (hs : SysStep c k P s s')
    (hi : SysInv c k P s) : SysInv c k P s' := by
  obtain ⟨hall, hm, hu, hb⟩ := hi
  cases hs with
  | @«local» i h' hip hstep hle =>
    have hh := step_preserves hstep (hall i hip)
    have en := tot_upd Heap.n s.hs i h' P hip
    refine ⟨inv_upd hall hh, ?_, ?_, ?_⟩
    · simp only [Sys.totN] at hm ⊢; omega
    · simp only [Sys.totU]; exact Nat.le_max_right _ _
    · simp only; have := Nat.le_max_left s.umax
        (Sys.totU P ⟨upd s.hs i h', 0, 0, 0⟩); omega
  | @growGlobal i w hip hg hstep =>
    have hh := step_preserves hstep (hall i hip)
    have en := tot_upd Heap.n s.hs i ⟨(s.hs i).n + 1, (s.hs i).u + w + 1, c - w - 1⟩ P hip
    refine ⟨inv_upd hall hh, ?_, ?_, ?_⟩
    · simp only [Sys.totN] at hm en ⊢; omega
    · simp only [Sys.totU]; exact Nat.le_max_right _ _
    · simp only; have := Nat.le_max_left s.umax
        (Sys.totU P ⟨upd s.hs i ⟨(s.hs i).n + 1, (s.hs i).u + w + 1, c - w - 1⟩, 0, 0, 0⟩); omega
  | @growMmap i hip hg hstep =>
    have hh := step_preserves hstep (hall i hip)
    have hall' := inv_upd (i := i) hall hh
    generalize hH : (⟨(s.hs i).n + 1, (s.hs i).u + 1, c - 1⟩ : Heap) = h' at hh hall' ⊢
    have hn' : h'.n = (s.hs i).n + 1 := by rw [← hH]
    have en := tot_upd Heap.n s.hs i h' P hip
    -- After a fresh map the global heap is empty, so every mapped superblock
    -- belongs to some per-thread heap, and each heap obeys its own bound.
    have tb := tot_bound (upd s.hs i h') P hall'
    have hm1 : s.m + 1 = tot (fun j => (upd s.hs i h' j).n) P := by
      simp only [Sys.totN] at hm; omega
    have ma : c * (s.m + 1) = tot (fun j => c * (upd s.hs i h' j).n) P := by
      rw [hm1]; exact (tot_mul c _ P).symm
    refine ⟨hall', ?_, ?_, ?_⟩
    · simp only [Sys.totN]; omega
    · simp only [Sys.totU]; exact Nat.le_max_right _ _
    · simp only
      have := Nat.le_max_right s.umax (Sys.totU P ⟨upd s.hs i h', 0, 0, 0⟩)
      have e1 : Sys.totU P ⟨upd s.hs i h', 0, 0, 0⟩ =
          tot (fun j => (upd s.hs i h' j).u) P := rfl
      rw [ma]; omega
where
  tot_mul (c : Nat) (f : Nat → Nat) : ∀ p, tot (fun j => c * f j) p = c * tot f p
    | 0 => by simp [tot]
    | p + 1 => by simp only [tot]; rw [tot_mul c f p, Nat.mul_add]

/-- Hoard's blowup theorem for one size class: the memory ever mapped is at
    most 8/7 of the peak recorded use plus (7K + 15c)/7 objects per heap. -/
theorem system_bound {c k P : Nat} {s : Sys} (hr : SysReachable c k P s) :
    7 * (c * s.m) ≤ 8 * s.umax + P * (7 * k + 15 * c) := by
  suffices SysInv c k P s from this.2.2.2
  induction hr with
  | init =>
    refine ⟨fun _ _ => ⟨by unfold WF; simp, by simp, by simp⟩, ?_, ?_, by simp⟩
    · simp [Sys.totN, tot_zero]
    · simp [Sys.totU, tot_zero]
  | step _ hs ih => exact sysStep_preserves hs ih

end Hoard
