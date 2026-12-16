# Replace the priority loop with a bit scan

## Purpose

A descent tests one mask per priority, in priority order, until it finds work. This idea replaces the loop with a summary bitmask: bit N set means priority N holds work, and `tzcnt` selects the highest active priority in one instruction. We expected fewer instructions and fewer branch mispredicts across the four priority tests. A second TODO item also depended on this: the tree holds 4 priorities so the loop stays short, and a bit scan would let a caller use 32 or 64 priorities.

## Candidate designs

* **A summary word on its own cache line.** Every add and every clear at every priority writes this word, which adds one shared line on the hot path per node.
* **A summary word on the same line as the masks.** This is free at the subtree, where the four masks and the summary fit in one cache line that the descent already loads. It does not work at the root, where each priority mask has its own cache line.
* **Fold the priority into the work mask itself.** Bit `priority * N + index` lets one scan of one word select the priority and the index together. This adds no state and makes the priority choice atomic with the reservation CAS. However, it reduces fanout: 16 subtrees per root word, or 16 joblets per leaf with a third level to reach 4096 per subtree.

## Why it does not help

The loop costs 2.95ns at rest and nothing under load. `bm_remove_hit` runs one thread that drains one resident priority, so `low` tests three empty priorities first and `realtime` tests none. `bm_scaling_local` runs the same sweep with busy threads:

| ns per removal | realtime | high | normal | low |
| --- | ---: | ---: | ---: | ---: |
| `bm_remove_hit`, 1 thread | 9.50 | 9.11 | 9.16 | 12.06 |
| `bm_scaling_local`, 8 threads | 3.93 | 3.92 | 3.89 | 3.92 |

The busy row stays within 0.6% at every thread count, and its order reverses: `normal` is faster than `realtime`. The mask loads do not depend on nearby operations, so they overlap with the dependent atomics. That 0.6% is the whole possible gain, while the costs are large:

* **One hot site keeps its loop anyway.** Eight loops walk the priorities, and only `try_remove_from_subtree` and `try_remove_from_root` sit on a hot path. The others are the spill pop, eviction scan, constructor, destructor, and `get_stats`. `try_remove_from_subtree` tests the subtree mask and cross-checks the root mask to decide whether to enter the root scan and at which priority. A subtree summary removes only the subtree test, so the loop stays.
* **Subtree loads are already free.** Four masks take 32 bytes of one cache line, so the loop touches one line regardless of priority count.
* **A root summary is too expensive.** Every add and clear at every priority writes that shared line. When we put each root mask on its own cache line, every mixed and spread cell of `bm_priority_mix` sped up by 16% to 31%. A root summary spends a known 16% to 31% to recover a measured 0.6%.
* **A summary is derived state and needs the full protocol.** "A set bit may lie, a cleared bit may not" applies to it. It adds an RMW on add, plus clear, re-check, and restore on drain. It acts as a fifth tree level, four bits wide, that `add` does not touch today.
* **It creates a serial dependency chain.** Because `k_num_priorities` is `constexpr`, the loop unrolls into loads at fixed offsets that issue in parallel. A summary serializes them: load, `tzcnt`, scale, load.
* **Branch prediction already handles the loop.** `JOBLET_FORCE_UNROLL` gives each priority its own branch target. When one priority such as `normal` dominates, the predictor predicts those branches almost perfectly. A bit scan replaces nearly free branches with an index calculation that pays its latency every time.
* **On the workload with mispredicts, the loop is not the bottleneck.** `bm_priority_mix` anti-scales 2.2x from one to eight threads, and oneTBB's per-priority queue (which has no mask tree and no descent) anti-scales 3.5x. Both pay for strict priority order across a shared structure.
* **High priority counts add large costs of their own.** 64 priorities take 512 bytes of masks per leaf aliased, or 4096 bytes per leaf padded. A runtime priority count turns the root masks into a heap allocation, which puts a dependent load before every root scan on the miss path. Windows exposes 7 priorities and Unreal uses 5, so 8 priorities cover real callers, and 8 subtree masks still fit in one cache line.

## What would revive this idea

The trade depends on cache line count rather than priority count. It shifts when a node's masks no longer fit in one cache line, past about 16 priorities on a 128-byte line. The root hits this limit first, and the folded work mask is the right choice there because it adds no state. Before any implementation, run `bm_counters` over the `bm_remove_hit` priority sweep. If retired instructions rise from `realtime` to `low` while cycles stay flat, that confirms the loop overlaps with the atomics and settles the question.
