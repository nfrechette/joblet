# Compiler-Driven Entry-Point Inlining

`add`, `try_remove`, and `boost_n` carry no `JOBLET_FORCE_NOINLINE`, so the caller's compiler decides whether to inline each call site.

## Measurements

**M1 Max (2026-11-05, 27 cells, six rotated rounds):**

* Clang inlines single `add` (25 instructions) at all 66 benchmark call sites, `try_remove` at 9 of 41 sites, and batch `add` / `boost_n` nowhere.
* Unmarking all four speeds up `bm_priority_mix` mix 0 by **2.6% to 3.1%** at 1, 4, and 8 threads (where `add` and `try_remove` inline together) and keeps all other cells within 1.3%.
* Force-inlining `try_remove` speeds up `bm_remove_miss` by 4.5% (5.84ns -> 5.58ns) and `bm_add_remove_pair/resident:63` by 2.1%, but bloats every caller and turns tail jumps into calls when a caller holds a frame. Therefore, `try_remove` is not force-inlined.
* Out-of-line copies in `joblet_codegen` stay at 131 (`add` batch), 97 (`try_remove`), and 174 (`boost_n`) instructions and preserve all [tail call contracts](descent_and_tail_calls.md#tail-call-contract).

**Zen+ / Win64 (2026-11-10, `clang-cl` 22.1, `x86-64-v3`, 29 cells, six rotated rounds):**

* `clang-cl` never inlines `try_remove` (0 of 30 call sites), inlines single `add` into 49 functions (vs 2 when marked), and keeps identical out-of-line speed-compiled copies.
* No cell regresses outside noise: `bm_priority_mix` mix 0 is flat (-0.1% to -1.3%), `bm_add_remove_pair/resident:63` is 1.8% faster in 5 of 6 rounds, and all other cells stay within 1.1%.
