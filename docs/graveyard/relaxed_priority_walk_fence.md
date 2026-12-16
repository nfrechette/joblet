# Relaxed priority walk with one acquire fence

## Goal

`try_remove` starts with a walk over the four priorities. At each priority, it loads this thread's subtree mask and, if empty, loads that priority's root mask. A removal at `low` loads seven words, while `realtime` loads one. Each load uses `ldapr`, which the CPU orders against later acquire loads, so [`low` pays 13.8% for the release path where the other three pay 0.9% to 4.0%](../details/descent_and_tail_calls.md#m1-max-drain-split-behavior).

This idea keeps the acquire pairing and moves it. A mask that reads zero orders nothing, so only the load that finds work needs to synchronize with the add that published under it. Both masks load relaxed, and one `std::atomic_thread_fence(std::memory_order_acquire)` runs when the walk finds work.

## Implementation

Both loads in `try_remove_from_subtree` became relaxed, with the acquire fence placed after the miss test so a miss pays nothing. `try_remove` drops from **113 instructions to 111** with no stack frame: the fence merges four per-priority `b drain_local` tail calls into one shared exit (-3 + 1 instructions). The hand-over to `try_remove_from_root` returns before the fence, so **a steal pays no fence**. All 71 unit tests pass, with both strand stress tests and all three switch variants.

## Memory order proof

Every mask that the walk reads picks an index, and each path has a downstream acquire load:

* The root mask picks candidate subtrees. `try_remove_from_root` loads each candidate's subtree mask with acquire before it enters the drain, and `clear_root_work_mask` loads the root mask again with acquire before any clear. No root value reaches the tree without a downstream acquire load.
* The subtree mask picks a leaf, and the drain scans the already-loaded value without a second load. That path takes the acquire fence.

**The fence provides progress, not safety.** Without it, the drain could read a stale leaf mask that misses the new bit, see an empty leaf, and clear the subtree bit. `clear_work_masks` then re-checks over its read-modify-write, finds the work, and restores the bit. Nothing strands because `[Joblet Publishing]` rests on the clear paths' read-modify-writes, not on the walk's loads. Without the fence, the cost is wasted atomics that repair a false empty read.

## Gains

Five interleaved rounds against `main`, best of five:

| row | main | relaxed | delta |
| --- | ---: | ---: | ---: |
| `bm_remove_miss` | 5.64 | 2.65 | **-53.1%** |
| `bm_remove_hit/priority:3` | 10.23 | 9.07 | **-11.3%** |
| `bm_scaling_burst/burst:8/threads:1` | 62.5 | 31.25 | **-50.0%** |
| `bm_scaling_burst/burst:64/threads:1` | 15.62 | 12.36 | **-20.9%** |
| `bm_scaling_burst/burst:512/threads:1` | 10.09 | 9.77 | -3.2% |
| `bm_scaling_burst/burst:2048/threads:1` | 9.44 | 9.46 | +0.2% |

Removal spread at rest flattens from `9.20, 8.93, 8.89, 10.23` to `9.05, 8.99, 9.05, 9.07`. `bm_priority_mix`'s all-normal control improves by -1.0% to -1.5% at every thread count, `bm_scaling_latency` improves by -0.8% to -3.5%, `bm_scaling_local` stays flat over 56 cells, and `bm_add` and `bm_add_remove_pair` read 0.0% to -0.4%.

## Costs that reject it

* `bm_priority_mix` at `mix:1` and `mix:2` slows down by **+1.1% to +4.5% at five to eight threads** on cells with 0.1% to 1.5% spread. `bm_priority_latency`'s `background_ops` at seven loaders agrees at +2.5% to +5.0%.
* `bm_task_graph` at `weight:0` and eight threads slows down by +2% to +4% on `independent`, `all_to_all`, and `random`. **All 24 `weight:64` cells stay flat**, and `stencil` has 6% to 20% spreads where arms flip sign on the same cells.
* `bm_remove_hit` at `normal` reads +1.8%. `bm_remove_steal` reads +1.0% to +1.8% across three sessions, inside its 2% to 3.6% spread.

**Latency does not change.** `bm_priority_latency`'s `p50` at seven loaders reads -5.8% for `realtime` and `high`, while `p99` and `p999` shift by one to two ticks of the 41.67ns clock inside 8% to 23% spreads.

## Counter analysis: issue rate versus coherence

**The win comes from issue rate.** `bm_counters_drain` stays in L1 (both miss counters read ~1e-5 per operation), which isolates issue rate. For `main` across priorities:

| priority | empty loads | cycles | instructions | IPC |
| --- | ---: | ---: | ---: | ---: |
| realtime | 0 | 29.35 | 104 | 3.55 |
| high | 2 | 28.70 | 115 | 4.01 |
| normal | 4 | 27.76 | 124 | 4.47 |
| low | 6 | **32.82** | 133 | **4.05** |

Instructions rise by about +9.7 per level while cycles fall and IPC rises to absorb them. **Extra walk tests are free up to four empty loads.** At six empty loads, IPC drops and cycles jump by 5.1. The relaxed walk restores `low` to IPC 4.40, and **all four priorities cost 29.3 cycles within 0.1 cycles**: 29.29, 29.30, 29.21, 29.31. At 3.228GHz, -3.51 cycles equals 1.09ns, which matches the 1.16ns wall-clock drop. The fence's own cost appears where no chain hides it: +0.60 cycles at `high` and +1.44 cycles at `normal`.

This extends [the ballast result](shorter_removal_tail.md#why-the-path-is-load-bound) with a third case: independent ALU instructions are free up to a knee; independent loads cost ~39ps each from the first; **an ordered chain of loads is free until it exceeds core overlap, then costs all at once.**

**The loss comes from coherence.** On `bm_counters_priority_mix` (three alternated rounds under `sudo`, ten clean mixed cells at four to eight threads), `L1D_CACHE_MISS_LD` rises **+9.4% to +48.4%** and `L1D_CACHE_MISS_ST` rises **+10.5% to +53.5%** in every cell, while `INST_ALL` stays between -1.2% and +3.3%. That workload is already miss-bound (13.5 load misses and 4.1 store misses per operation at eight threads, against 0.0007 for `mix:0`), so extra misses drive the entire slowdown. On the uncontended `mix:0` control, `CORE_ACTIVE_CYCLE` stays flat at 49.18 from one to eight threads (-1.4% to -1.5% cycles against -0.6% instructions).

**The change trades about one instruction per operation for coherence traffic, so contention decides the winner.** Store misses rise with load misses because of cache-line ping-pong. `ldapr` likely keeps at most one contended mask line in flight, while relaxed loads pull multiple lines earlier, where other cores invalidate them before use.

## Five variants tested

* **Relaxed with fence:** the arm measured above.
* **Relaxed with no fence:** matches the fenced arm within noise on mixed rows (+5.7 vs +6.7, +6.6 vs +6.8, +2.7 vs +3.0, +2.4 vs +2.4), reads -0.7%, -0.7%, +0.2%, and -12.5% on `bm_remove_hit`, and -53.4% on `bm_remove_miss`. **The fence costs about 0.12ns at rest and nothing under load, so relaxation causes the loss, not the barrier.**
* **Subtree loads relaxed only:** wins `bm_remove_miss` by 40.8% (vs 53.1%) and drops `low` to 8.789ns.
* **Root loads relaxed only:** wins `bm_remove_miss` by 41.5% and also drops `low` to 8.789ns.
* Both partial arms still pay most of the mixed-workload loss. **Any break in the chain wins `low`, and a shorter chain still pays the coherence cost.**

The no-fence arm is faster on every removal row but is invalid in standard C++: it relies on address dependency from subtree mask to leaf address, which is the deprecated `memory_order_consume`.

## Why a faster miss does not reduce chain latency

A faster miss looks like a latency win, but `bm_task_graph_chain` refutes that. Its frontier is always one node, so every other thread misses continuously, yet it reads **+0.0% to +0.6% on the three tight-spread thread counts** and identical `p50` on all but one thread count. One hop costs 125ns at two threads and 375ns at five to eight threads (cross-core coherence transfer of the successor node), so 3ns off a poll turn is under 2%.

**The real win is faster proof of an empty tree**, which is a fixed cost per burst. In `bm_scaling_burst`, absolute gains at one thread are 250ns over 8 items, 209ns over 64, 166ns over 512, and 0ns over 2048. Division of the same fixed gain by larger bursts produces -50.0%, -20.9%, -3.2%, and 0.0%.

## Effect on x86-64

On x86-64, both arms compile `try_remove` to the exact same 118 instructions with no fence. An acquire load is a plain `mov` and an acquire fence is a compiler barrier, so [Zen+](../benchmark_zen_plus.md) is completely unaffected.

## What would revive it

* **A single-priority tree.** That matches the `mix:0` control, which wins at every thread count plus 20% to 50% on bursts, with no mixed-priority contention. No caller has asked for a third tuning switch.
* **Unshared root masks.** A hierarchy above the root or per-socket roots remove the root-line coherence cost while they keep the issue-rate gain.
* **A core without RCpc (now shipped).** Where acquire loads compile to `ldar` instead of `ldapr`, each priority cost 16.9ns on A10X and the relaxed walk won every measured row. `k_relaxed_priority_walk` now defaults to true on AArch64 without RCpc, while M1 keeps it false after a new measurement confirmed this entry's costs. See [descent_and_tail_calls.md](../details/descent_and_tail_calls.md#relaxed-priority-walk-without-rcpc).
* **A core with a narrower reorder window.** If the ordered-load knee arrives before six loads, `realtime` and `high` could also gain. Measure `bm_counters_drain` across priorities first to locate the knee.
