# One byte per entry in place of a leaf's five bit masks

## Goal

Of the three leaf encodings tested on Zen+, only this one promised a net gain. A leaf holds four work masks and one free mask over 64 entries. One byte per entry gives each entry its own address, so the owner can publish and release with plain stores instead of read-modify-writes. Zen+ arithmetic put a mask round trip at 25.7ns and this encoding at 18.1ns (about 4.5ns saved per node after the cascade rule). The earlier note marked M1 as unmeasured and likely neutral or slower. We have now measured both M1 Max and Zen+.

## Implementation

Branch `byte-per-entry` (kept in git) implements two encodings in sequence. The first stores priority as a **value** (`0xff` for free, `0xfe` for owned). The second stores **one bit per state** (bit 7 for free, bits 0 to 3 for priority), which transposes the five masks. `joblet_leaf_state.h` implements the scan with NEON movemask plus SSE2 and exact-SWAR fallbacks, and returns one bit per entry so `scan_bit_from` and the bias lanes stay unchanged. Both parent writes become unconditional because a plain store returns no previous value. All tests pass in both build configurations for both encodings, including both oversubscription stress tests.

## Both premises hold on M1 Max

On M1 Max, both premises hold. A byte reservation costs **2.20ns** against **6.93ns** for a 64-bit `fetch_and`. A NEON scan of 64 bytes plus `scan_bit_from` costs **1.02ns** against **2.20ns** for a mask acquire load plus `scan_bit_from`. This reverses the Zen+ expectation, where [the byte search cost](pack_leaf_entry_bitfields.md) was the main overhead.

**This work also revealed the bimodal cost of atomics on M1 Max**, now documented in [what an atomic costs](../benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough): **6.89ns to the same word again, and 2.20ns to any different address**, where earlier docs listed a single amortized 1.8ns. The leaf level pays the low price while repeated writes to one subtree word pay the high price, which shifts the cost model from the original estimate.

## Where it loses, in order

**A store-release instruction hides everything else if written directly.** Both plain stores follow this thread's own read-modify-write on the same line. A `stlr` store-release in that position costs **7.1ns against 0.4ns for a release fence plus a relaxed store**, which give the same order guarantee. That single fix moved `bm_add` from 92% behind to 21% behind. Any future attempt must use the fence form before any measurement.

**The add path executes too many instructions.** Against `main`, the byte add executes **+44.6 instructions in +8.1 cycles, with IPC up from 2.90 to 3.50** and both L1D miss counts flat. The path is instruction-bound: a 64-byte compare and reduce takes more instructions than one load and a `ctz`. The removal recovers because the descent bias advances past the taken entry, so the next removal probes one byte first. The allocation hint does not advance on `add`, so every `add` runs the full 64-byte scan.

**Steal workloads fail by a wide margin.** At two to seven consumers, the byte build slows down by **116% to 435%**, and no round comes close to `main`. Counters show a data-supply bottleneck: **1.49x to 1.81x the cycles on 1.16x the instructions**, IPC down from 0.31 to 0.22, **load misses up 2.6x to 5.0x**, store misses up 2.2x to 4.3x, and `L1D_CACHE_WRITEBACK` up 1.8x. A thief scans a leaf with four 16-byte loads instead of one 64-bit load, which exposes it to cache invalidation four times per scan.

**Batch add loses its main advantage.** With bit masks, a run of free bits reserves in one `fetch_and` regardless of length. With bytes, each entry needs its own reservation, so only publish batches. Batch add slows down by 83% to 121%. A word-wide compare-and-exchange over eight bytes reintroduces the retry rate that `[Single Bit Reservation]` avoids and mixes atomic sizes over byte stores.

## Why the unconditional atomic stalls

The bit-per-state encoding exists to make reservation an unconditional `fetch_and` again, because a priority-value byte requires a compare-and-exchange that can fail. It emits `fetch_and` as intended, and runs **slower**.

On M1 Max, an atomic read-modify-write followed closely by a **wide** read of the same cache line adds a 3.2ns stall:

| read after the atomic | time |
| --- | ---: |
| nothing | 2.68ns |
| one byte of the same line | 2.59ns |
| 64 bytes of a different line | 2.54ns |
| **64 bytes of the same line** | **5.74ns** |
| 64 bytes of the same line, after a compare-and-exchange | 2.82ns |

This stall is not specific to byte atomics: a 64-bit `fetch_and` before a wide read stalls the same way. Counters confirm a pure stall: a swap of only that instruction makes `bm_add` run **121.2 instructions in 49.8 cycles against 122.3 in 35.7** -- one instruction fewer for 40% more cycles, with IPC down from 3.43 to 2.44 and all miss and writeback columns flat.

As a result, the two hot sites prefer different instructions, and a mixed build beats either pure form by 3ns to 4ns per operation. Removal runs its scan before its reservation inside one call, so `fetch_and` avoids the stall and drops removal time from 16.11ns to **8.50ns** (below `main`'s 8.87ns). Allocation spans separate calls (scan, reserve, publish, then the next add scans again), so no in-call reorder avoids it. The two builds differ by **14.1 cycles on `bm_add`** (where the hint stays fixed and every add scans) and by **2.0 cycles on the local round trip** (where the hint moves and the lane probe skips the scan). That contrast confirms the leaf scan as the trigger.

## Per-node weight reverses the result

Task graph medians against `main`, clean cells only:

| | value encoding | bit encoding |
| --- | ---: | ---: |
| weight 0 | +9.2% | +11.8% |
| weight 64 | +6.1% | **+0.7%** |

At weight 64, two shapes beat `main`: `independent` improves by **-17.3% and -14.4%** at one thread and **-14.9% and -12.7%** at four threads, and `stencil` improves by **-6.1% and -9.9%** at one thread, against cell spreads of 0.2% to 4.2%. Weight 0 runs tree operations back to back so every leaf scan hits the prior atomic's stall; weight 64 separates them with node work, removes the stall, and reveals the cheaper reservation. **Weight 0 rows are the least representative rows for this encoding**, even though most early evaluation relied on them.

`stencil` at eight threads -- the original target -- shows no real change: +1.8% to +5.5% against an 18% cell spread.

## Failed sub-ideas

* **The unconditional parent write costs nothing here.** A test build that restored conditional subtree publish (unsound, used only to isolate single-thread cost) measured identical. Removal of the free side's unconditional parent write also measured flat: 8.38ns to 8.61ns against 8.504ns.
* **An `exchange` for entry release** instead of a release fence plus plain store costs **+4.0ns** because it is a read-modify-write and triggers the wide-read stall from the release side.
* **A free-mask read during the removal scan** so release can detect a full-to-not-full transition violates `[Unconditional Parent Writes]`. Between the scan and the release, an allocator can fill the leaf and a clearer can clear the parent bit, which leaves a leaf with free space invisible.
* **A leaf re-scan after a lost reservation** (to mimic the fresh mask returned by `fetch_and`) did not improve the steal rows.
* **An allocation hint that alternates between two leaves** moved 0.3ns, but the test was flawed: the fallback scan started at the hint's lane and always picked the first free leaf, so entries still landed in the same leaf. A second hint that actually shifts the target leaf remains untested.

## Zen+ results

On 2026-10-15, branch tip `25cee74` (the bit encoding) ran on Zen+ against its base `b5a4974`, both built with `vs2026-clang` at baseline x86-64 (with the SSE2 search path). All 56 unit tests pass on both builds. Five alternated rounds, best round, delta of the byte build:

| row | change |
| --- | ---: |
| `bm_add` at `normal` | +28.0% |
| `bm_remove_hit`, four priorities | +21.0% to +29.0% |
| `bm_remove_steal` | +19.2% |
| `bm_add_remove_pair` at 0 and 63 resident | **-13.0% and -9.7%** |
| `bm_add_batch` at runs of 1, 8 and 64 | +12.7%, +134% and +295% |
| `bm_scaling_steal` at 1, 2, 4, 7, 15 and 31 consumers | +21% to +302% |
| `bm_task_graph` at 1 thread, weight 64, four shapes | -0.3% to +1.7% |
| `bm_task_graph` at 16 and 32 threads, 16 cells | -7.1% to +23.6%: ten losses and one gain without overlap |

The two builds do not overlap on any single-operation row except `bm_remove_miss`, which reads no entry and stays flat. Among multi-threaded task graph cells, five overlap, and the lone win is `stencil` at 32 threads and weight 0. **Only the local round trip wins across platforms, which is the exact gain the original arithmetic predicted.** Zen+ loses every other row that M1 lost, and removal does not recover on Zen+. The weight 64 task graph stays flat at one thread instead of a repeat of M1's gain. Because these builds predate the reset that seeds each node on its column's thread, their `independent` cells at 16 and 32 threads can shift with code layout; see [benchmark_zen_plus.md](../benchmark_zen_plus.md#what-this-machine-does-to-a-number).

**On Zen+, instruction count causes most of the loss.** AMD uProf on `bm_remove_hit` at `normal` (two processes per build, including the untimed fill, so counts cover one add plus one removal) reports 327.5 to 343.9 instructions against 403.5 to 406.4, and 139.4 to 166.4 cycles against 205.2 to 205.6. IPC drops from 2.07-2.35 to 1.97-1.98, while load misses, store misses, and branch mispredicts stay flat. Because the untimed add has no separate timer, read the cycle counts as a ratio between builds.

## What would revive it

This encoding needs a machine where an atomic costs much more than 44 instructions, and both measured machines show the opposite. On M1, per-address atomics are too cheap to offset 44 extra instructions, and both store-release and wide-read-after-atomic stalls penalize the layout. Zen+ prices an atomic at [about 6.3ns](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document) and has native `movemask`, yet still loses on the same rows.

Three other conditions could revive it:

* A workload with real node work (like the weight 64 results above), where the encoding matches or beats `main` once tree overhead stops dominance.
* An `add` that updates its allocation hint so it avoids the full scan, just as removal does. That requires `add` to take a non-const context reference (an API change) and breaks low-to-high slot order on a fresh tree.
* A new need for per-entry state. The bit encoding uses 5 of 8 bits, so a tag or steal marker fits for free, which is the same revival condition as [packed bit fields](pack_leaf_entry_bitfields.md).
