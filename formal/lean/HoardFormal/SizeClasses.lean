/-
  Hoard's small-object size classes and per-superblock capacities, as
  configured on 256KB-superblock builds (sizeclasses.h, hoardheap.h,
  hoardsuperblockheader.h).

  The table is checked against the C++ (tests/whitebox/capacities.cpp
  prints the same list from HL::bins<Header, 262144>).
-/
namespace Hoard

/-- `SUPERBLOCK_SIZE` (hoardheap.h). -/
def superblockSize : Nat := 262144

/-- `sizeof(HoardSuperblockHeader)`: the header is padded to 256 bytes. -/
def headerSize : Nat := 256

/-- sizeclasses.h: 16-byte steps up to 128, then four classes per power of two
    up to 32768. -/
def sizeClasses : List Nat :=
  [16, 32, 48, 64, 80, 96, 112, 128] ++
  ((List.range 8).flatMap fun i =>
    let p := 128 * 2 ^ i
    [p + p / 4, p + 2 * (p / 4), p + 3 * (p / 4), 2 * p])

/-- Objects per superblock (`_totalObjects = bufferSize / sz`). -/
def capacity (sz : Nat) : Nat := (superblockSize - headerSize) / sz

/-- `maxDelayedFrees()` in hoardsuperblockheader.h. -/
def maxDelayed (c : Nat) : Nat := min 256 (c / 4 + 1)

/-- The emptiness-threshold slack `(2 * SUPERBLOCK_SIZE) / objSize`
    (hoardThresholdFunctionClass in hoardheap.h): K = 2 superblocks. -/
def slack (sz : Nat) : Nat := 2 * superblockSize / sz

theorem sizeClasses_length : sizeClasses.length = 40 := by decide

theorem sizeClasses_eq : sizeClasses =
    [16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512,
     640, 768, 896, 1024, 1280, 1536, 1792, 2048, 2560, 3072, 3584, 4096,
     5120, 6144, 7168, 8192, 10240, 12288, 14336, 16384, 20480, 24576, 28672,
     32768] := by decide

/-- Every class is a multiple of the 16-byte quantum (malloc's fundamental
    alignment): objects packed from a 16-aligned base stay 16-aligned. -/
theorem sizeClasses_aligned : ∀ sz ∈ sizeClasses, sz % 16 = 0 := by decide

/-- Every small class holds at least 7 objects per superblock. -/
theorem capacity_ge_seven : ∀ sz ∈ sizeClasses, 7 ≤ capacity sz := by decide

/-- The delayed (cross-thread) free queue may hold at most 3/8 of a
    superblock in every class. This is the margin the blowup bound in
    HeapBound.lean needs: objects parked in delayed queues are free from the
    program's point of view but still count as in use for the heap. -/
theorem maxDelayed_le_three_eighths (c : Nat) (h : 7 ≤ c) :
    8 * maxDelayed c ≤ 3 * c := by
  unfold maxDelayed; omega

theorem maxDelayed_classes :
    ∀ sz ∈ sizeClasses, 8 * maxDelayed (capacity sz) ≤ 3 * capacity sz := by
  decide

/-- The slack K is always at least two superblocks' worth of objects. -/
theorem slack_ge_two_capacities :
    ∀ sz ∈ sizeClasses, 2 * capacity sz ≤ slack sz := by decide

end Hoard
