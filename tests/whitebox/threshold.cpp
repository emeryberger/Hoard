// The emptiness threshold must be evaluated without 32-bit overflow
// (formal/lean/HoardFormal/Threshold.lean, shipped_overflow), and must keep
// its historical behaviour of releasing on the 7/8 test alone when the heap
// holds less than K = 2S/sz objects (shipped_eq_spec).
#include <cstdio>
#include "common.h"

using Hoard::hoardThresholdFunctionClass;

static int fails = 0;
static void expect (bool got, bool want, const char * what) {
  if (got != want) { printf ("FAIL: %s: got %d, want %d\n", what, got, want); fails++; }
}

int main() {
  const unsigned U = 1u << 29, A = (1u << 29) + (1u << 25);   // 15/16 full
  expect (hoardThresholdFunctionClass::function (U, A, 64), false,
          "nearly-full 8GB heap is not below threshold");
  expect (hoardThresholdFunctionClass::function (4091, 8184, 64), true,
          "a < K: releases on the 7/8 test alone (historical behaviour)");
  expect (hoardThresholdFunctionClass::function (8184, 8184, 64), false,
          "full heap is never below threshold");
  expect (hoardThresholdFunctionClass::function (0, 0, 64), false,
          "empty heap is never below threshold");
  expect (hoardThresholdFunctionClass::function (20000, 40920, 64), true,
          "half-full heap with more than K slack releases");
  expect (hoardThresholdFunctionClass::function (36000, 40920, 64), false,
          "> 7/8 full heap keeps its superblocks");
  if (!fails) printf ("PASS\n");
  return fails ? 1 : 0;
}
