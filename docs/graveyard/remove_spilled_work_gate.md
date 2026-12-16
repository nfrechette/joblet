# Remove the spilled work gate on the success path

## Purpose

Every successful removal tests `has_spilled_work()`, which loads `m_num_spilled`. That word aligns to `k_false_sharing_size`, so it is a fifth cache line on a path that already touches the subtree, leaf, entry, and context lines. In disassembly, it sits at offset 0x400, one cache line past the four root masks. We expected it to be free because the line stays clean and shared, and we measured it to verify that expectation.

## Prototype

We built two arms on M1 Max. The first arm is the library code. The second arm removes the gate and its guarded call from `try_remove_from_subtree_at_priority`, which leaves both success exits with no load and no branch.

Without the call, the compiler inlines the drain into `drain_local` and `try_remove_from_root`, which breaks the tail-call layout of the descent. We added `JOBLET_FORCE_NOINLINE` to the drain in the variant. A control build with the library code plus that attribute disassembles identically instruction for instruction, so the attribute is free and the two arms differ only in the gate.

Static instruction counts (only the drain changes):

| arm | `try_remove` | `drain_local` | `try_remove_from_root` | drain |
| --- | ---: | ---: | ---: | ---: |
| library | 113 | 27 | 183 | 111 |
| no gate | 113 | 27 | 183 | 92 |

Two of the 19 removed instructions sit on the success path, one per exit. The other 17 belong to the cold call block.

## Counter results

`bm_counters_local`, per operation, best of 3 rounds with the arms alternated round by round:

| counter | arm | threads 1 | threads 4 | threads 8 |
| --- | --- | ---: | ---: | ---: |
| `INST_ALL` | library | 172.50 | 172.50 | 172.50 |
| | no gate | 170.50 | 170.50 | 170.50 |
| `L1D_CACHE_MISS_LD` | library | 0.0013 | 0.0013 | 0.0014 |
| | no gate | 0.0012 | 0.0013 | 0.0013 |
| `L1D_CACHE_MISS_ST` | library | 0.0001 | 0.0001 | 0.0000 |
| | no gate | 0.0000 | 0.0001 | 0.0000 |
| `CORE_ACTIVE_CYCLE` | library | 69.76 | 69.73 | 69.73 |
| | no gate | 69.60 | 69.58 | 69.59 |

`INST_ALL` drops by exactly 2.00 at all three thread counts, which matches the static count and confirms stable averages.

**A full remove-dispatch-add pair costs 0.0013 load misses.** The fifth cache line is free: nothing writes it while the tree has room, so it enters L1 once and stays shared across all cores. Load misses do not change between the arms or between one and eight threads. The store miss count of 0.0001 confirms that nothing writes the line in this row.

**The gate costs 0.15 cycles**, or 0.21% of the 69.7 cycles per operation. Those 69.7 cycles match the 21.84ns that `bm_scaling_local` reports at one thread, so the gate costs about 0.05ns of a 22ns operation.

## Wall-clock results

Five rounds, arms alternated round by round under `caffeinate -dimsu`, best round per cell, ns per operation:

| row | library | no gate | delta |
| --- | ---: | ---: | ---: |
| `bm_remove_hit/priority:realtime` | 9.18 | 9.05 | -1.42% |
| `bm_remove_hit/priority:high` | 8.79 | 8.97 | +2.05% |
| `bm_remove_hit/priority:normal` | 8.91 | 8.65 | -2.92% |
| `bm_remove_hit/priority:low` | 11.31 | 11.29 | -0.18% |
| `bm_remove_steal` | 13.67 | 13.53 | -1.02% |
| `bm_scaling_local/threads:1` | 21.84 | 21.79 | -0.23% |
| `bm_scaling_local/threads:2` | 11.13 | 11.05 | -0.72% |
| `bm_scaling_local/threads:3` | 7.50 | 7.50 | +0.00% |
| `bm_scaling_local/threads:4` | 5.68 | 5.67 | -0.18% |
| `bm_scaling_local/threads:5` | 4.56 | 4.56 | +0.00% |
| `bm_scaling_local/threads:6` | 3.82 | 3.82 | +0.00% |
| `bm_scaling_local/threads:7` | 3.31 | 3.29 | -0.60% |
| `bm_scaling_local/threads:8` | 2.90 | 2.89 | -0.34% |

`bm_remove_hit` moves in both directions by more than the counters allow, which reflects round-to-round noise. The thread sweep stays flat within 0.7%, with three exact ties. Wall-clock time cannot resolve 0.05ns on a 9ns operation, so the CPU counters settle this measurement.

## What would revive this idea

A cheaper test or a smaller word will not help. The load is free because nothing writes the line, so only overflow -- where producers increment a spill count and drains decrement it -- changes its cost. That is the state that the gate detects, which rules out a sampled check every N removals: under overflow, the success path is the primary drain, so a 1-in-N gate delays every spilled joblet by N removals when delay matters most.

**We later measured overflow and found that the line caused the bottleneck, not the gate.** In `bm_priority_boost`, overflow made seven workers on M1 slower in total than one worker, mainly because four count writes per operation hit this line. The gate stayed, and the counts moved out of the line: each subtree now counts its own lists, and the gate reads a subtree mask that a full tree does not write. See [spill_list.md](../details/spill_list.md#per-subtree-spill-counts-and-masks).

This measurement also proves that alignment on `m_num_spilled` works. If that word shared a cache line with the hot root masks, every removal would pay a coherence miss. Any change that packs tree counters together must measure this row again.
