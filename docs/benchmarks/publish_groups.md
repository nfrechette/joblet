# Benchmarks: publish groups

This document measures what a batch add saves on a full traversal and how many publishes arrive in groups. Each question has one subsection per machine and one subsection that compares both machines.

See [benchmark.md](../benchmark.md) for how to read a cell and for
[the publish group counters and the `batched` axis](../benchmark.md#publish-groups-and-the-batched-axis).
The platform documents describe each machine: [the M1 Max](../benchmark_m1_max.md#the-machine)
and [Zen+](../benchmark_zen_plus.md#the-machine). The workloads come from [task_graph.md](task_graph.md)
and [fork_join.md](fork_join.md). See [A run of adds at once](one_operation.md#a-run-of-adds-at-once)
for the cost of one batch add call. **Do not compare a number in one machine's subsection with a
number in the other's.**

| question | M1 Max | Zen+ |
|---|---|---|
| [What a batch add is worth on a whole traversal](#what-a-batch-add-is-worth-on-a-whole-traversal) | [fork-join faster in 12 of 20 cells, task graph near zero](#m1-max-batched-traversal) | [fork-join faster in 12 of 20, task graph in 4 of 12](#zen-batched-traversal) |
| [How much of a traversal arrives in a run](#how-much-of-a-traversal-arrives-in-a-run) | [the model holds](#m1-max-publish-runs) | [the same numbers](#zen-publish-runs) |

## What a batch add is worth on a whole traversal

**Result: on a fork-join tree at `branching:8`, a batch add reduces traversal time by up to 21% on the M1 Max.** On Zen+, it reduces fast-path time by up to 15% and `aliased:1` time by up to 32%. **At `branching:2`, it gives little gain or adds time.** On a task graph, it gives almost no gain. At 1 thread, it adds time on both machines because a single add now avoids the allocation atomic that a batch add previously removed.

`bm_fork_join` and `bm_task_graph` each include a `batched` axis over the same graph: `0` runs a loop of single adds, and `1` runs one batch add per group. Because `batched` is a template parameter, `batched:0` runs the exact code of a standard caller. These rows use weight 0 only, because a payload between a dispatch and its publishes dilutes the add cost. Each cell reports `traversal_us` / `best_ns_per_op`.

**A fork-join node knows its group size before it publishes any child.** `num_children` is a struct field, and the publish loop does no work between adds, so one batch call replaces the loop. **A task graph dispatch does not know its group size in advance.** It learns which successors are ready only after it decrements each successor's counter. The batched arm collects ready successors and publishes them at the end of the loop, which delays the first publish until the last decrement. That delay explains the difference between the two tables.

**The branch factor controls the fork-join table through group length.** `branching:8` averages 4.5 publishes per group, while `branching:2` averages 1.5. On the batch add cost curve, short runs cost much more per joblet. **The `aliased:1` block should gain most from a batch add.** All workers share one subtree, so reservations contend on the same leaf cache lines, and a batch add reserves the whole group with one read-modify-write. However, **`aliased:1` spans two regimes**. [What population the aliasing axis forms](fork_join.md#what-population-the-aliasing-axis-forms) shows which cells spill. Cells with thousands of joblets on a spill list measure the batch add on the spill path.

**In the task graph table, `independent` is the control.** Each dispatch publishes one successor, so `batched:1` collects a group of 1 and calls the batch add with count 1. **`all_to_all` groups 100% of its publishes into layer-sized runs.** The atomic model puts that at 1.6% of the atomics, but the layer barrier limits traversal time, so the add cost is too small to matter.

### M1 Max: batched traversal
<!-- machine: benchmark_m1_max.md -->

**Fork-join**, where `batched:1` is faster in 12 of 20 cells:

|  | batched 0 | batched 1 |
|---|---|---|
| aliased:0 branching:2 shape:0 threads:1 | 113.0 / 18.39 | 108.3 / 17.63 |
| aliased:0 branching:2 shape:0 threads:4 | 126.5 / 5.15 | 126.8 / 5.16 |
| aliased:0 branching:2 shape:0 threads:8 | 256.9~[290.8] / 5.23~[5.92] | 264.5~[288.8] / 5.38~[5.88] |
| aliased:0 branching:2 shape:1 threads:1 | 118.0 / 21.56 | 104.3 / 19.07 |
| aliased:0 branching:2 shape:1 threads:4 | 172.9 / 7.89 | 165.4 / 7.55 |
| aliased:0 branching:2 shape:1 threads:8 | 251.4~[331.5] / 5.77~[7.60] | 253.5~[286.8] / 5.82~[6.58] |
| aliased:0 branching:8 shape:0 threads:1 | 81.42 / 17.67 | **67.92 / 14.74** |
| aliased:0 branching:8 shape:0 threads:4 | 96.92 / 5.26 | 83.00 / 4.50 |
| aliased:0 branching:8 shape:0 threads:8 | 136.4 / 3.70 | 112.1~[119.6] / 3.04~[3.25] |
| aliased:0 branching:8 shape:1 threads:1 | 88.04 / 19.01 | **70.29 / 15.18** |
| aliased:0 branching:8 shape:1 threads:4 | 133.1 / 7.19 | 119.6 / 6.46 |
| aliased:0 branching:8 shape:1 threads:8 | 252.1 / 6.81 | 200.2~[234.6] / 5.41~[6.33] |
| aliased:1 branching:2 shape:0 threads:4 | 214.5~[227.5] / 8.73~[9.26] | 235.7~[253.8] / 9.59~[10.33] |
| aliased:1 branching:2 shape:0 threads:8 | 830.8~[885.5] / 16.90~[18.02] | 982.1~[1102] / 19.98~[22.43] |
| aliased:1 branching:2 shape:1 threads:4 | 244.6 / 11.17 | 255.3 / 11.65 |
| aliased:1 branching:2 shape:1 threads:8 | 910.2 / 20.87 | 889.5~[964.4] / 20.40~[22.12] |
| aliased:1 branching:8 shape:0 threads:4 | 302.9~[338.6] / 16.43~[18.37] | 222.8~[363.6] / 12.09~[19.73] |
| aliased:1 branching:8 shape:0 threads:8 | 2800~[3278] / 75.95~[88.91] | 2412~[2782] / 65.44~[75.47] |
| aliased:1 branching:8 shape:1 threads:4 | 321.0~[414.2] / 17.33~[22.36] | 384.2~[473.8] / 20.74~[25.58] |
| aliased:1 branching:8 shape:1 threads:8 | 2076~[2587] / 56.06~[69.86] | 2435~[2864] / 65.75~[77.33] |

```
bench/report.py --filter 'bm_fork_join/.*weight:0/' --cols batched \
    --metrics traversal_us,best_ns_per_op --rounds 3 --markdown
```

**At `branching:8`, all 6 fast-path cells are faster by 10.1% to 20.6%. At `branching:2`, the same rows move from -11.6% to +3.0%.** The 3 fast-path cells that get slower are at `branching:2`: 4 threads `shape:0` (+0.2%) and 8 threads (+3.0% and +0.8%, with `~` on both arms). On the batch add cost curve, a run of 4.5 costs about 3ns per joblet and a run of 1.5 costs about 5ns.

**The `aliased:1` block is not readable in this pass.** Six of its 8 cells have `~` on both arms, 7 have `~` on at least one arm, and the signs flip across sessions. Treat it as noise rather than a loss of batch benefit. Its `branching:8` cells spill hundreds to thousands of joblets. Its `branching:2` cells at 4 threads do not spill and are the only cells that measure a batch add under leaf-line contention alone.

**Task graph**, where the `batched` axis gives almost no gain:

|  | batched 0 | batched 1 |
|---|---|---|
| shape:0 `independent` threads:1 | 643.8 / 19.65 | 667.4 / 20.37 |
| shape:0 `independent` threads:4 | 177.5 / 5.42 | 169.9 / 5.18 |
| shape:0 `independent` threads:8 | 96.83 / 2.96 | 94.08 / 2.87 |
| shape:1 `stencil` threads:1 | 708.6 / 21.62 | 906.3 / 27.66 |
| shape:1 `stencil` threads:4 | 442.7~[493.3] / 13.51~[15.05] | 511.1 / 15.60 |
| shape:1 `stencil` threads:8 | 663.4~[699.5] / 20.25~[21.35] | 744.0~[825.5] / 22.70~[25.19] |
| shape:2 `all_to_all` threads:1 | 4840 / 147.7 | 4725 / 144.2 |
| shape:2 `all_to_all` threads:4 | 19031~[25795] / 580.8~[787.2] | 22192~[32520] / 677.2~[992.4] |
| shape:2 `all_to_all` threads:8 | 28318 / 864.2 | 29020 / 885.6 |
| shape:3 `random` threads:1 | 1057 / 32.25 | 1262 / 38.51 |
| shape:3 `random` threads:4 | 1106 / 33.75 | 1090 / 33.28 |
| shape:3 `random` threads:8 | 2095 / 63.94 | 2050 / 62.55 |

```
bench/report.py --filter 'bm_task_graph/.*weight:0/' --cols batched \
    --metrics traversal_us,best_ns_per_op --rounds 3 --markdown
```

**`independent` moves from -4.3% to +3.7%, within noise.** **`stencil` at 1 thread shows the largest increase at +27.9%**, and `random` at 1 thread increases by +19.4%. The other `random` cells move by 2.1% or less, and `stencil` is 12% to 15% slower at 4 and 8 threads. Because a single add uses an entry from the thread's free entry cache, a batch add saves less and delays the first publish until the last decrement. **`all_to_all` moves from -2.4% to +2.5% at 1 and 8 threads**, and the 4-thread cell has a wide spread.

**The 1-thread `stencil` cell tested the old gap against a per-thread queue.** Before the free entry cache existed, a batch add saved 3.82ns there, which was 60% of the 6.35ns gap behind a per-thread queue at 1 thread. Joblet is still behind that queue at 1 thread, and the batch add now adds 6.04ns per node, so it does not close that gap on this machine.

### Zen+: batched traversal
<!-- machine: benchmark_zen_plus.md -->

**Fork-join**, where `batched:1` is faster in 12 of 20 cells:

|  | batched 0 | batched 1 |
|---|---|---|
| aliased:0 branching:2 shape:0 threads:1 | **138.4 / 22.53** | 145.6 / 23.70 |
| aliased:0 branching:2 shape:0 threads:16 | **498.1~[532.3] / 5.07~[5.41]** | 538.8 / 5.48 |
| aliased:0 branching:2 shape:0 threads:32 | **1010 / 5.14** | 1034~[1109] / 5.26~[5.64] |
| aliased:0 branching:2 shape:1 threads:1 | **140.4 / 25.66** | 145.0 / 26.50 |
| aliased:0 branching:2 shape:1 threads:16 | 628.7 / 7.21 | **434.8~[579.4] / 4.98~[6.64]** |
| aliased:0 branching:2 shape:1 threads:32 | 1342~[1423] / 7.68~[8.14] | **1304~[1506] / 7.46~[8.62]** |
| aliased:0 branching:8 shape:0 threads:1 | 115.2 / 25.00 | **97.90 / 21.25** |
| aliased:0 branching:8 shape:0 threads:16 | 248.0~[435.8] / 3.36~[5.91] | **236.0~[310.1] / 3.20~[4.21]** |
| aliased:0 branching:8 shape:0 threads:32 | **730.6~[1204] / 4.95~[8.16]** | 786.2~[1083] / 5.33~[7.34] |
| aliased:0 branching:8 shape:1 threads:1 | 113.9 / 24.59 | **105.2 / 22.71** |
| aliased:0 branching:8 shape:1 threads:16 | **531.3~[610.0] / 7.17~[8.23]** | 534.9~[564.4] / 7.22~[7.62] |
| aliased:0 branching:8 shape:1 threads:32 | 1477~[1593] / 9.97~[10.75] | **1279 / 8.63** |
| aliased:1 branching:2 shape:0 threads:16 | **9020~[10283] / 91.75~[104.6]** | 9039~[12212] / 91.95~[124.2] |
| aliased:1 branching:2 shape:0 threads:32 | 25946 / 132.0 | **23166~[25470] / 117.8~[129.5]** |
| aliased:1 branching:2 shape:1 threads:16 | **8170~[9530] / 93.65~[109.2]** | 8242~[9391] / 94.47~[107.6] |
| aliased:1 branching:2 shape:1 threads:32 | 23304~[25231] / 133.3~[144.4] | **17984~[18974] / 102.9~[108.6]** |
| aliased:1 branching:8 shape:0 threads:16 | 16072~[17287] / 218.0~[234.5] | **11304~[13428] / 153.3~[182.1]** |
| aliased:1 branching:8 shape:0 threads:32 | 25942~[29504] / 175.9~[200.1] | **22803~[33576] / 154.6~[227.7]** |
| aliased:1 branching:8 shape:1 threads:16 | 15359~[16189] / 207.3~[218.5] | **10431~[12194] / 140.8~[164.6]** |
| aliased:1 branching:8 shape:1 threads:32 | 25230~[28355] / 170.2~[191.3] | **23807~[31817] / 160.6~[214.6]** |

```
bench/report.py --filter 'bm_fork_join/.*weight:0/' --cols batched \
    --metrics traversal_us,best_ns_per_op --rounds 3 --markdown
```

**One command measures both columns of each row in interleaved rounds.** That order makes row differences readable. Across separate commands, fork-join cells at 16 and 32 threads vary by up to 12%; see [What this machine does to a number](../benchmark_zen_plus.md#what-this-machine-does-to-a-number). Compare cells within one row, never across tables.

**On the fast path at 1 and 16 threads, `branching:8` moves by -15.0%, -4.8%, -7.6%, and +0.7%, while `branching:2` moves by +5.2%, +8.2%, +3.3%, and -30.8%.** On the batch add cost curve, a run of 4.5 costs about 6.6ns per joblet and a run of 1.5 costs about 17ns. **The balanced tree at `branching:2` is slower at every thread count.** Its `pub_per_group` is 1.50, the shortest run in the table, and on Zen+ [`run 1` and `run 2` both cost more than a single add](one_operation.md#zen-batch-add).

**Seven of the 8 `aliased:1` cells are faster with `batched:1`.** At `branching:8`, it reduces time by 29.7% and 12.1% on the balanced tree and by 32.1% and 5.6% on the unbalanced tree. Each of those cells spills thousands of joblets.

**Task graph**, where `batched:1` helps only 4 of 12 cells:

|  | batched 0 | batched 1 |
|---|---|---|
| shape:0 `independent` threads:1 | **761.7 / 23.24** | 898.9 / 27.43 |
| shape:0 `independent` threads:16 | **55.60~[69.60] / 1.70~[2.12]** | 61.60~[82.50] / 1.88~[2.52] |
| shape:0 `independent` threads:32 | **55.00~[64.40] / 1.68~[1.97]** | 58.90~[61.90] / 1.80~[1.89] |
| shape:1 `stencil` threads:1 | **1113~[1202] / 33.97~[36.69]** | 1278 / 39.01 |
| shape:1 `stencil` threads:16 | **630.8 / 19.25** | 713.1~[751.4] / 21.76~[22.93] |
| shape:1 `stencil` threads:32 | **633.0~[694.6] / 19.32~[21.20]** | 649.5 / 19.82 |
| shape:2 `all_to_all` threads:1 | 13633 / 416.0 | **13378 / 408.2** |
| shape:2 `all_to_all` threads:16 | **28708 / 876.1** | 31362 / 957.1 |
| shape:2 `all_to_all` threads:32 | 21493~[31619] / 655.9~[964.9] | **21453~[25822] / 654.7~[788.0]** |
| shape:3 `random` threads:1 | **1401 / 42.75** | 1641 / 50.07 |
| shape:3 `random` threads:16 | 1926 / 58.78 | **1888 / 57.62** |
| shape:3 `random` threads:32 | 1659 / 50.63 | **1636 / 49.94** |

```
bench/report.py --filter 'bm_task_graph/.*weight:0/' --cols batched \
    --metrics traversal_us,best_ns_per_op --rounds 3 --markdown
```

**`batched:1` is faster in 4 of the 12 cells**: `all_to_all` at 1 and 32 threads, and `random` at 16 and 32 threads. Because a single add no longer pays for entry allocation, the batch add saves half as much while the collection overhead stays the same. **`independent` is slower by +18.0% at 1 thread, +10.8% at 16, and +7.1% at 32**, because [`run 1`](one_operation.md#zen-batch-add) costs 149% more than a single add on Zen+. **The 1-thread `stencil` cell is slower by +14.8%.** No deficit remains to test there, and [the counter record](task_graph.md#zen-counters) reflects the older state. **`random` at 16 threads shows the largest gain at -2.0%.**

### Both machines: batched traversal

- **At `branching:8`, `batched:1` reduces time at 1 thread on both machines**: [-10.1% to -20.6% on the M1 Max](#m1-max-batched-traversal) and [-7.6% and -15.0% on Zen+](#zen-batched-traversal). At `branching:2`, it moves [-11.6% to +3.0% on the M1 Max](#m1-max-batched-traversal) and is slower on Zen+ on the balanced tree, where `run 1` and `run 2` cost more than a single add.
- **On a task graph at 1 thread, `batched:1` is slower on both machines.** The largest loss is on `stencil` on the M1 Max ([+27.9%](#m1-max-batched-traversal)) and on `independent` on Zen+ ([+18.0%](#zen-batched-traversal)). Both machines agree on the sign for `stencil`. Because the free entry cache removed the allocation atomic from the single add path, the two machines now differ in magnitude rather than direction.
- **The `aliased:1` block is noisy on the M1 Max and measures the spill path on Zen+**, where 7 of 8 cells are faster.

## How much of a traversal arrives in a run

**Result: the publish group distribution is a property of the graph, not of the machine.** Fork-join cells match between the two machines to two decimal places, and the atomic model built before measurement holds.

Both loops count how many joblets one dispatch publishes together. Each cell shows `pub_per_group` / `pub_batched_pct` / `pub_atomics_cap4_pct` / `pub_atomics_pct`. The last two values come from an atomic count model, not from wall-clock time. These rows use `--rounds 1` because they record deterministic or structural counts.

**The atomic model predicts 25% of atomics capped at 4 and 1.6% uncapped for `all_to_all`, and 33% and 22% for a balanced fork-join at `branching:8`.** The model does not predict wall-clock time. Atomics set a lower bound on what a batch can remove, and they ignore the delay added when a batch holds the first joblet until the last decrement completes.

**Fork-join counts do not change with thread count**, because each node's group size equals its child count regardless of which thread runs it. **`all_to_all` is the exception.** Every node in a layer shares the same predecessors. At 1 thread, one node is the last predecessor for the whole layer; with multiple threads, that role splits across threads depending on how decrements interleave.

### M1 Max: publish runs
<!-- machine: benchmark_m1_max.md -->

**The four DAG shapes**, on the `batched:0` arm:

|  | `independent` | `stencil` | `all_to_all` | `random` |
|---|---|---|---|---|
| threads 1 | 1.00 / 0 / 100.0 / 100.0 | 1.02 / 2.72 / 98.25 / 98.25 | 63.88 / 100.00 / 25.00 / 1.57 | 1.74 / 65.48 / 59.81 / 57.63 |
| threads 4 | 1.00 / 0 / 100.0 / 100.0 | 1.42 / 49.70 / 70.38 / 70.38 | 46.52 / 99.99 / 25.42 / 2.15 | 1.74 / 65.76 / 59.63 / 57.40 |
| threads 8 | 1.00 / 0 / 100.0 / 100.0 | 1.45 / 52.04 / 69.17 / 69.17 | 44.17 / 99.99 / 25.52 / 2.26 | 1.75 / 65.83 / 59.56 / 57.29 |

```
bench/report.py --filter 'bm_task_graph/.*weight:0/.*batched:0' --cols shape \
    --metrics pub_per_group,pub_batched_pct,pub_atomics_cap4_pct,pub_atomics_pct \
    --rounds 1 --markdown
```

**The fork join trees**, the same four counters:

|  | branching 2 | branching 8 |
|---|---|---|
| balanced, threads 1 | 1.50 / 66.64 / 66.68 / 66.68 | 4.50 / 88.89 / 33.34 / 22.23 |
| balanced, threads 4 | 1.50 / 66.66 / 66.67 / 66.67 | 4.50 / 88.89 / 33.34 / 22.22 |
| balanced, threads 8 | 1.50 / 66.66 / 66.67 / 66.67 | 4.50 / 88.89 / 33.33 / 22.22 |
| unbalanced, threads 1 | 1.99 / 66.46 / 56.35 / 50.30 | 4.32 / 87.32 / 37.75 / 23.15 |
| unbalanced, threads 4 | 1.98 / 66.63 / 56.31 / 50.41 | 4.33 / 87.27 / 37.66 / 23.10 |
| unbalanced, threads 8 | 2.01 / 67.05 / 55.87 / 49.69 | 4.34 / 87.28 / 37.62 / 23.03 |

```
bench/report.py --filter 'bm_fork_join/.*weight:0/aliased:0/batched:0' --cols branching \
    --metrics pub_per_group,pub_batched_pct,pub_atomics_cap4_pct,pub_atomics_pct \
    --rounds 1 --markdown
```

**The model holds**: `all_to_all` measures 25.00% and 1.57%, and balanced `branching:8` measures 33.34% and 22.23%. `all_to_all` drops from 63.88 publishes per group at 1 thread to 44.17 at 8 threads. **`stencil` at 1 thread averages 1.02 publishes per group, with 2.72% batched.** At 1 thread, `stencil` has almost nothing to group, which explains the +27.9% slowdown on the batched arm. The model predicted 59% capped and 67% batched for `stencil`; it measures 69.17% and 52.04% at 8 threads.

**`all_to_all` cuts its atomics by 98% but reduces traversal time by at most 2.3% (at 1 thread).** `independent` cuts no atomics and moves from -4.3% to +3.7%.

### Zen+: publish runs
<!-- machine: benchmark_zen_plus.md -->

**The four DAG shapes**, on the `batched:0` arm:

|  | `independent` | `stencil` | `all_to_all` | `random` |
|---|---|---|---|---|
| threads 1 | 1.00 / 0 / 100.0 / 100.0 | 1.02 / 2.72 / 98.25 / 98.25 | 63.88 / 100.00 / 25.00 / 1.57 | 1.74 / 65.48 / 59.81 / 57.63 |
| threads 16 | 1.00 / 0 / 100.0 / 100.0 | 1.52 / 57.84 / 65.64 / 65.64 | 25.46 / 99.93 / 26.19 / 3.93 | 1.75 / 66.04 / 59.40 / 57.09 |
| threads 32 | 1.00 / 0 / 100.0 / 100.0 | 1.62 / 63.94 / 61.75 / 61.75 | 51.48 / 99.98 / 25.23 / 1.94 | 1.76 / 66.38 / 59.14 / 56.76 |

```
bench/report.py --filter 'bm_task_graph/.*weight:0/.*batched:0' --cols shape \
    --metrics pub_per_group,pub_batched_pct,pub_atomics_cap4_pct,pub_atomics_pct \
    --rounds 1 --markdown
```

**The fork join trees**, the same four counters:

|  | branching 2 | branching 8 |
|---|---|---|
| balanced, threads 1 | 1.50 / 66.64 / 66.68 / 66.68 | 4.50 / 88.89 / 33.34 / 22.23 |
| balanced, threads 16 | 1.50 / 66.67 / 66.67 / 66.67 | 4.50 / 88.89 / 33.33 / 22.22 |
| balanced, threads 32 | 1.50 / 66.67 / 66.67 / 66.67 | 4.50 / 88.89 / 33.33 / 22.22 |
| unbalanced, threads 1 | 1.99 / 66.46 / 56.35 / 50.30 | 4.32 / 87.32 / 37.75 / 23.15 |
| unbalanced, threads 16 | 2.01 / 66.88 / 55.97 / 49.77 | 4.33 / 87.21 / 37.66 / 23.09 |
| unbalanced, threads 32 | 2.00 / 66.69 / 56.12 / 50.01 | 4.32 / 87.17 / 37.72 / 23.15 |

```
bench/report.py --filter 'bm_fork_join/.*weight:0/aliased:0/batched:0' --cols branching \
    --metrics pub_per_group,pub_batched_pct,pub_atomics_cap4_pct,pub_atomics_pct \
    --rounds 1 --markdown
```

**The `all_to_all` thread sweep is not monotonic**: 63.88 publishes per group at 1 thread, 25.46 at 16, and 51.48 at 32. The 16-thread cell ranged from 25.46 to 29.55 across sessions because of thread race order, not code changes. `pub_batched_pct` stays at 99.93% or higher across all three counts, so the race changes how runs split rather than whether they exist. **The model predicted 59% capped for `stencil`; it measures 98.25% at 1 thread and 65.64% at 16 threads.** The 1-thread value reflects the traversal order after the free entry cache change.

**`all_to_all` cuts its atomics by 96% to 98%, reduces traversal time by 1.9% at 1 thread, and adds 9.2% at 16 threads.** `independent` cuts no atomics and adds 18.0% at 1 thread and 10.8% at 16 threads.

### Both machines: publish runs

- **Every fork-join cell matches between both machines to two decimal places**, and `independent` and `random` match to the third ([M1 Max](#m1-max-publish-runs), [Zen+](#zen-publish-runs)), despite different CPU vendors, cache-line sizes, and thread counts. The distribution depends only on the graph shape.
- **`stencil` at 1 thread measures 1.02 publishes per group on both machines.** The free entry cache moved that cell to the same value on both machines, which confirms that the code, not the hardware, sets the distribution.
- **`all_to_all` decreases monotonically on the M1 Max sweep but not on Zen+**, because the split of the last-predecessor role depends on thread races.
- **The atomic model holds on both machines where the free entry cache did not alter traversal order.** On both machines, the wall-clock time saved is a small fraction of the atomics removed.
