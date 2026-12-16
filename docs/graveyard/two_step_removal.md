# Two-Step Removal to Keep an Entry Across Reschedule

## Purpose

A Work Contract can reschedule itself while it runs, and the Work Contracts benchmark models that pattern. We considered a fixed-size `static_joblet_tree_t` (no spill) with four calls: allocate entry, deallocate entry, add, and remove. That design lets a joblet that reschedules itself keep its entry across removal and re-add without leaf state teardown. `bm_add_remove_pair` measures this case: one thread removes and re-adds a joblet with 63 other joblets resident or with none.

## What Is Left to Save

**Under load, nothing.** With other work resident, the pair already hits the minimum cost of removal plus publish: one reservation `cmpxchg` on the leaf and one publish `lock xadd`. The free-entry cache hands the entry directly from removal to add with no free-mask atomic, so the tree already keeps the entry.

**On an idle worker, only one locked write.** AMD uProf on Zen+ (worker core, three processes per arm, per pair):

| metric | 63 resident | empty |
| --- | ---: | ---: |
| ns a pair, mean | 16.27 to 16.30 | 21.98 to 24.73 |
| cycles | 68.0 to 69.3 | 92.6 to 98.1 |
| instructions | 187.0 to 187.9 | 222.7 to 227.7 |
| locked `or` and `xadd` (`PMCx029` mask 04) | 1.003 to 1.004 | 1.003 to 1.009 |
| L1D load miss | 0.001 | 0.002 to 0.005 |

The empty pair costs 27.5 cycles and 35.7 instructions more (3-process means). Deferred leaf clear leaves the subtree bit set, so removal writes nothing above the leaf. Then `add` moves the leaf from empty to non-empty and writes the subtree mask with one `lock cmpxchg` loop. **The `lock or`/`xadd` counter stays at 1.003 per pair, which proves the tree never writes the root** (root publish uses `lock or`, while subtree publish uses `cmpxchg`). At ~22 cycles per locked op, the full gap is that single locked write plus its adjacent instructions.

When first proposed, this gap was four read-modify-writes (25.2ns on Zen+, 8.9ns on M1). The free-entry cache and deferred leaf clear removed all of them except this one write. [The M1 gap is now 5.86ns](../benchmarks/one_operation.md#m1-max-caller-pays).

## Why Two-Step Removal Cannot Remove the Last Write

Even a two-step removal must clear the joblet's work bit to reserve it against other threads. Once the leaf becomes empty, a thief can observe it and clear the subtree bit, so the reschedule must write the subtree bit again. `[Unconditional Parent Writes]` in `joblet_tree.impl.h` forbids a skip of that write based on a separate load. If the tree left the work bit set while the joblet runs, every reservation under load would pay a second check.

A second 4-call tree structure therefore saves at most one locked write, and only on an idle worker that has spare time.

## Conditions to Reconsider

Reconsider this design for a workload where a joblet reschedules itself on an idle worker often enough that ~7ns per reschedule affects frame time. Also reconsider it if a leaf format lets publish confirm the subtree bit without a read-modify-write (the cascade question in [byte_per_entry_leaf.md](byte_per_entry_leaf.md)).

## Measurement Recipe

Run one point per process. Pass `--v=2` to log Google Benchmark's iteration search; total operations equal their sum times 2048:

```sh
AMDuProfPcm -r
AMDuProfPcm -i <set>.conf -a --per-core -C -d 12 -O <dir>   # start this first, workload beside it
./build/bin/joblet_bench '--benchmark_filter=bm_add_remove_pair/resident:0/manual_time$' \
    --benchmark_min_time=3 --v=2
```

Counter set: `PMCx076` cycles, `PMCx0C0` retired instructions, `PMCx029` mask 04, `PMCx041` masks 01 and 02, and `PMCx0AF` mask 40 (user mode only). Read logical processor 0 alone (where the worker is pinned), because a sum across all cores includes the main thread and profiler.
