/-
  The emptiness-threshold predicate (hoardThresholdFunctionClass::function,
  hoardheap.h).

  Paper (Berger et al., ASPLOS 2000): a per-thread heap releases a superblock
  to the global heap iff  u < a - K·S  and  u < (1 - f)·a,  with f = 1/8.
  In objects:  u + K < a  ∧  8u < 7a.

  We model the C++ bit-exactly and prove:

  * `shipped_eq_spec`: when nothing overflows, the shipped predicate is
    `8u < 7a ∧ (a < K ∨ u + K < a)` -- NOT the paper's predicate. The
    `a - K` term is computed in unsigned 64-bit arithmetic, so for a < K it
    wraps to ~2^64 and the slack test is vacuously true: a heap holding fewer
    than K objects' worth of superblocks releases on the 7/8 test alone.
    (Long-standing, deliberate or not; both variants satisfy the blowup bound
    below, the shipped one with less retained memory.) The fixed C++ keeps
    this behaviour but writes it out explicitly.

  * `shipped_overflow`: `8 * u` and `7 * a` are computed in 32 bits, so a heap
    with ≥ 2^29 objects of one class (8 GiB of 16-byte objects) evaluates the
    7/8 test on wrapped values and can release superblocks while nearly full.
    Concrete witness given. Fixed by computing in 64 bits.

  * `not_crossed_bound`: whenever the (fixed) predicate is false,
        7a ≤ 8u + 7K,   i.e.   a ≤ (8/7)·u + K.
    This is the per-heap half of Hoard's blowup theorem (HeapBound.lean).
-/
namespace Hoard

def W32 : Nat := 2 ^ 32
def W64 : Nat := 2 ^ 64

/-- The shipped predicate, bit-exact. `u`, `a` are `unsigned int`; the macro
    constants are `int`, so `8 * u` and `7 * a` are `unsigned int` products
    (mod 2^32). `2 * SUPERBLOCK_SIZE` is `unsigned long`, so `a - k` is a
    64-bit subtraction (mod 2^64). -/
def shippedCrossed (u a k : Nat) : Bool :=
  decide ((8 * u) % W32 < (7 * a) % W32) && decide (u < (a + W64 - k) % W64)

/-- The predicate the fixed C++ computes (64-bit arithmetic, the wrap made
    explicit). -/
def crossed (u a k : Nat) : Prop := 8 * u < 7 * a ∧ (a < k ∨ u + k < a)

instance (u a k : Nat) : Decidable (crossed u a k) := by
  unfold crossed; infer_instance

/-- The paper's predicate. -/
def paperCrossed (u a k : Nat) : Prop := 8 * u < 7 * a ∧ u + k < a

instance (u a k : Nat) : Decidable (paperCrossed u a k) := by
  unfold paperCrossed; infer_instance

/-- Without 32-bit overflow, the shipped predicate is exactly `crossed`. -/
theorem shipped_eq_spec (u a k : Nat) (hu : u < 2 ^ 29) (ha : a < 2 ^ 29)
    (hk : 0 < k) (hk' : k < 2 ^ 32) :
    shippedCrossed u a k = true ↔ crossed u a k := by
  unfold shippedCrossed crossed W32 W64
  have h8 : (8 * u) % 2 ^ 32 = 8 * u := Nat.mod_eq_of_lt (by omega)
  have h7 : (7 * a) % 2 ^ 32 = 7 * a := Nat.mod_eq_of_lt (by omega)
  rw [h8, h7]
  by_cases hak : k ≤ a
  · have : (a + 2 ^ 64 - k) % 2 ^ 64 = a - k := by
      rw [show a + 2 ^ 64 - k = (a - k) + 2 ^ 64 by omega, Nat.add_mod_right,
          Nat.mod_eq_of_lt (by omega)]
    rw [this]; simp only [Bool.and_eq_true, decide_eq_true_eq]; omega
  · have : (a + 2 ^ 64 - k) % 2 ^ 64 = a + 2 ^ 64 - k :=
      Nat.mod_eq_of_lt (by omega)
    rw [this]; simp only [Bool.and_eq_true, decide_eq_true_eq]; omega

/-- The shipped and paper predicates differ: a heap of two half-full 64-byte
    superblocks (a = 8184 < K = 8192) releases on the next free. -/
theorem shipped_ne_paper :
    shippedCrossed 4091 8184 8192 = true ∧ ¬ paperCrossed 4091 8184 8192 := by
  decide

/-- 32-bit overflow: a 64-byte heap that is 15/16 full (u = 2^29 objects,
    a = 2^29 + 2^25) is "below the emptiness threshold" in the shipped code. -/
theorem shipped_overflow :
    shippedCrossed (2 ^ 29) (2 ^ 29 + 2 ^ 25) 8192 = true ∧
    ¬ crossed (2 ^ 29) (2 ^ 29 + 2 ^ 25) 8192 := by
  decide

/-- An empty heap is never below the threshold, so the release loop
    (`while crossed: give away a superblock`) always has a superblock to
    give away when its guard holds. -/
theorem crossed_pos {u a k : Nat} (h : crossed u a k) : 0 < a := by
  unfold crossed at h; omega

/-- Per-heap bound: not below the threshold ⇒ a ≤ (8/7)·u + K. -/
theorem not_crossed_bound {u a k : Nat} (h : ¬ crossed u a k) :
    7 * a ≤ 8 * u + 7 * k := by
  unfold crossed at h; omega

/-- The paper predicate gives the same bound. -/
theorem not_paperCrossed_bound {u a k : Nat} (h : ¬ paperCrossed u a k) :
    7 * a ≤ 8 * u + 7 * k := by
  unfold paperCrossed at h; omega

/-- The shipped predicate releases at least as eagerly as the paper's. -/
theorem paper_imp_crossed {u a k : Nat} (h : paperCrossed u a k) :
    crossed u a k := by
  unfold paperCrossed crossed at *; omega

end Hoard
