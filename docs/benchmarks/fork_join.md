# Benchmarks: fork join

This document measures fork-join trees that expand from one root and fold back into it, where each dispatch adds its own children. It also measures the live population under one shared subtree, the effect of steal masks, and the cost of per-node memory arrays. Each question has one subsection per machine and one subsection that compares both machines.

[benchmark.md](../benchmark.md) explains how to read a cell, and [its task graph section](../benchmark.md#the-task-graph-shapes) illustrates the two tree shapes. The platform documents describe [the M1 Max](../benchmark_m1_max.md#the-machine) (swept at 1, 4, and 8 threads) and [Zen+](../benchmark_zen_plus.md#the-machine) (swept at 1, 16, and 32 threads). **Do not compare a number in one machine's subsection with a number in the other's.** See [publish_groups.md](publish_groups.md) for batch-add results on these trees.

| question | M1 Max | Zen+ |
|---|---|---|
| [Fork join, where a dispatch adds its own children](#fork-join-where-a-dispatch-adds-its-own-children) | [joblet takes all eight 8-thread cells](#m1-max-fork-join) | [the TBB task arm takes seven of eight 32-thread cells](#zen-fork-join) |
| [What population the aliasing axis forms](#what-population-the-aliasing-axis-forms) | [three regimes; some cells spill](#m1-max-population) | [every aliased cell spills](#zen-population) |

## Fork join, where a dispatch adds its own children

**Result: a lopsided tree does not create thread imbalance on either machine.** Against a `topology_cv` of 3.87, workers finish nearly even on joblet and on four of the five rival arms. At one thread, joblet leads the TBB task arm by 1.8x to 3.8x on both machines. At full width, joblet takes all eight cells on `best_ns_per_op` on the M1, while the TBB task arm takes seven of eight cells at 32 threads on Zen+.

`bm_fork_join` runs **one shared tree, not one tree per worker**. The tree holds `4096 * num_threads` nodes (`k_fork_nodes_per_thread = 4096`), and worker 0 seeds the single root. When the tree grows with thread count, work per thread stays constant and asymmetry still forces steals. Balanced and unbalanced trees have the same node count, so any difference reflects tree shape.

**The unbalanced tree has one deep branch and fifteen small ones.** The root always draws 16 children (`k_fork_root_branching`) so the tree never collapses to one node on the first draw. Lower nodes may draw zero children down to depth 32 (`k_max_fork_depth`). At 4096 nodes and branching 2, this produces depth 32, 2720 leaves, 459 single-child nodes, and a `topology_cv` of 3.86 across the 16 root branches (against 0 for balanced). Workers on thin branches run dry and steal from deeper branches via `try_remove_from_root`.

**`bm_tbb_fork_join` runs the same two shapes recursively on `tbb::task_group`.** TBB counts one dispatch per node, while joblet dispatches each internal node twice (fork and join), for `num_nodes + num_internal_nodes` ops (about 1.33x TBB's count). **Compare `traversal_us` across arms and `best_ns_per_op` only within one arm.** Inside `task_group::wait`, TBB executes tasks on a blocked call frame per internal node, whereas joblet schedules the parent back through the tree. **Joins separate the two models**: joblet pays a full round trip through the tree on each join, while TBB resumes a parent already in `wait`. Deeper trees have more joins.

Each cell reports `traversal_us` / `best_ns_per_op` / `topology_cv` / `thread_cv`, with weight 0 above and weight 64 below. **The filter pins `aliased:0` on joblet** so it selects only the fast path; `aliased` is a two-state flag rather than a subtree count for this reason. The queue arms have no aliasing axis.

**Read `topology_cv` and `thread_cv` together** to see input skew against execution skew. Because `add` allocates in the caller's own subtree, a stolen node's children stay in the thief's subtree.

### M1 Max: fork join
<!-- machine: benchmark_m1_max.md -->

**`balanced`, branching 2**, the deepest tree here:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | 113.0 / 18.39 / 0.0002 / 0 | **128.4 / 5.22 / 0.0001 / 0.0378~[0.0493]** | 275.8 / 5.61 / 0.0000 / 0.0618~[0.0822] |
| tbb queue, shared, weight 0 | **104.6 / 17.02 / 0.0002 / 0** | 1973 / 80.27 / 0.0001 / 0.0037~[0.0047] | 13500 / 274.7 / 0.0000 / 0.0048~[0.0058] |
| tbb queue, per_thread, weight 0 | 105.5 / 17.16 / 0.0002 / 0 | 144.6 / 5.88 / 0.0001 / 0.0218~[0.0257] | **209.8 / 4.27 / 0.0000 / 0.0164~[0.0350]** |
| tbb queue, per_priority, weight 0 | 110.3 / 17.95 / 0.0002 / 0 | 195.5 / 7.95 / 0.0001 / 0.0320~[0.0340] | 337.3~[354.6] / 6.86~[7.21] / 0.0000 / 0.0189~[0.0261] |
| tbb queue, masked, weight 0 | 140.9 / 22.94 / 0.0002 / 0 | 181.1 / 7.37 / 0.0001 / 0.0200~[0.0351] | 246.4 / 5.01 / 0.0000 / 0.0232~[0.0301] |
| tbb, weight 0 | 320.5 / 78.25 / - / 0 | 345.8 / 21.11 / - / 0.0027~[0.0163] | 366.3 / 11.18 / - / 0.0087~[0.0183] |
| joblet, weight 64 | 470.2 / 76.54 / 0.0002 / 0 | 529.4 / 21.54 / 0.0001 / 0.0594~[0.0650] | 627.4~[683.0] / 12.76~[13.90] / 0.0000 / 0.0533~[0.0880] |
| tbb queue, shared, weight 64 | **452.6 / 73.67 / 0.0002 / 0** | 1886 / 76.73 / 0.0001 / 0.0039~[0.0077] | 13548 / 275.6 / 0.0000 / 0.0039~[0.0062] |
| tbb queue, per_thread, weight 64 | 473.7 / 77.09 / 0.0002 / 0 | **514.2 / 20.92 / 0.0001 / 0.0072~[0.0118]** | **554.4 / 11.28 / 0.0000 / 0.0173~[0.0199]** |
| tbb queue, per_priority, weight 64 | 573.1 / 93.28 / 0.0002 / 0 | 573.3 / 23.33 / 0.0001 / 0.0067~[0.0115] | 684.1 / 13.92 / 0.0000 / 0.0253~[0.0363] |
| tbb queue, masked, weight 64 | 585.5 / 95.30 / 0.0002 / 0 | 648.0 / 26.37 / 0.0001 / 0.0103~[0.0167] | 699.0 / 14.22 / 0.0000 / 0.0124~[0.0253] |
| tbb, weight 64 | 652.6 / 159.3 / - / 0 | 687.7 / 41.97 / - / 0.0037~[0.0070] | 716.9 / 21.88 / - / 0.0049~[0.0081] |

```
bench/report.py --filter 'bm_(fork_join/.*shape:0/branching:2/.*aliased:0/batched:0|tbb_fork_join/.*shape:0/branching:2|tbb_q_fork_join/.*shape:0/branching:2)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**`balanced`, branching 8**, the shallowest tree here:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | **81.42 / 17.67 / 0.3274 / 0** | **98.79 / 5.36 / 0.9259 / 0.0512~[0.0652]** | **129.8~[143.8] / 3.52~[3.90] / 0.3273 / 0.0603~[0.0703]** |
| tbb queue, shared, weight 0 | 84.79 / 18.40 / 0.3274 / 0 | 2021 / 109.6 / 0.9259 / 0.0057~[0.0101] | 11335 / 307.5 / 0.3273 / 0.0082~[0.0162] |
| tbb queue, per_thread, weight 0 | 85.71 / 18.60 / 0.3274 / 0 | 145.7~[158.5] / 7.90~[8.60] / 0.9259 / 0.0238~[0.0565] | 253.9~[304.1] / 6.89~[8.25] / 0.3273 / 0.0650~[0.0704] |
| tbb queue, per_priority, weight 0 | 96.67 / 20.98 / 0.3274 / 0 | 186.7 / 10.13 / 0.9259 / 0.0367~[0.0434] | 297.2 / 8.06 / 0.3273 / 0.0356~[0.0546] |
| tbb queue, masked, weight 0 | 115.3 / 25.02 / 0.3274 / 0 | 183.6~[196.0] / 9.96~[10.64] / 0.9259 / 0.0694~[0.0764] | 308.1~[377.1] / 8.36~[10.23] / 0.3273 / 0.1210~[0.1947] |
| tbb, weight 0 | 164.2 / 40.08 / - / 0 | 178.0 / 10.86 / - / 0.0085~[0.0147] | 190.2 / 5.80 / - / 0.0158~[0.0232] |
| joblet, weight 64 | 449.1 / 97.47 / 0.3274 / 0 | **510.3 / 27.69 / 0.9259 / 0.0267~[0.0289]** | 582.3 / 15.80 / 0.3273 / 0.0409~[0.0492] |
| tbb queue, shared, weight 64 | **437.5 / 94.94 / 0.3274 / 0** | 1842 / 99.96 / 0.9259 / 0.0049~[0.0066] | 10745~[11718] / 291.5~[317.9] / 0.3273 / 0.0100~[0.0108] |
| tbb queue, per_thread, weight 64 | 454.5 / 98.63 / 0.3274 / 0 | 534.3 / 28.99 / 0.9259 / 0.0301~[0.0441] | 599.8 / 16.27 / 0.3273 / 0.0151~[0.0386] |
| tbb queue, per_priority, weight 64 | 549.0 / 119.1 / 0.3274 / 0 | 598.8 / 32.48 / 0.9259 / 0.0177~[0.0340] | 663.8 / 18.01 / 0.3273 / 0.0250~[0.0426] |
| tbb queue, masked, weight 64 | 570.9 / 123.9 / 0.3274 / 0 | 661.2 / 35.87 / 0.9259 / 0.0116~[0.0191] | 745.4 / 20.22 / 0.3273 / 0.0846~[0.0998] |
| tbb, weight 64 | 519.4 / 126.8 / - / 0 | 550.0 / 33.57 / - / 0.0059~[0.0068] | **578.7 / 17.66 / - / 0.0056~[0.0109]** |

```
bench/report.py --filter 'bm_(fork_join/.*shape:0/branching:8/.*aliased:0/batched:0|tbb_fork_join/.*shape:0/branching:8|tbb_q_fork_join/.*shape:0/branching:8)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**`unbalanced`, branching 2**, the UTS shape at the deep branching factor:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | 119.4 / 21.82 / 3.86 / 0 | **172.2~[182.1] / 7.86~[8.31] / 3.87 / 0.0088~[0.0113]** | **266.1~[285.5] / 6.10~[6.55] / 3.87 / 0.0145~[0.0247]** |
| tbb queue, shared, weight 0 | **119.0 / 21.75 / 3.86 / 0** | 1907 / 87.06 / 3.87 / 0.0053~[0.0090] | 12133 / 278.3 / 3.87 / 0.0044~[0.0059] |
| tbb queue, per_thread, weight 0 | 135.7 / 24.79 / 3.86 / 0 | 434.0~[458.5] / 19.81~[20.93] / 3.87 / 0.0121~[0.0209] | 745.8~[785.6] / 17.10~[18.02] / 3.87 / 0.0213~[0.0354] |
| tbb queue, per_priority, weight 0 | 148.7 / 27.17 / 3.86 / 0 | 409.0~[512.2] / 18.67~[23.38] / 3.87 / 0.0112~[0.0211] | 772.4~[974.1] / 17.71~[22.34] / 3.87 / 0.0226~[0.0281] |
| tbb queue, masked, weight 0 | 164.7 / 30.10 / 3.86 / 0 | 323.2~[372.0] / 14.76~[16.98] / 3.87 / 0.0114~[0.0255] | 932.1~[1034] / 21.38~[23.72] / 3.87 / 0.0281~[0.0502] |
| tbb, weight 0 | 211.8 / 51.70 / - / 0 | 257.0 / 15.69 / - / 0.0569~[0.0727] | 306.8 / 9.36 / - / 0.0734~[0.0843] |
| joblet, weight 64 | 451.3 / 82.48 / 3.86 / 0 | **538.2 / 24.57 / 3.87 / 0.0018~[0.0078]** | **676.4~[710.7] / 15.51~[16.30] / 3.87 / 0.0092~[0.0129]** |
| tbb queue, shared, weight 64 | **446.5 / 81.60 / 3.86 / 0** | 1828 / 83.47 / 3.87 / 0.0070~[0.0080] | 11980 / 274.8 / 3.87 / 0.0048~[0.0082] |
| tbb queue, per_thread, weight 64 | 469.3 / 85.76 / 3.86 / 0 | 595.3~[642.7] / 27.18~[29.34] / 3.87 / 0.0068~[0.0186] | 1011~[1127] / 23.19~[25.86] / 3.87 / 0.0149~[0.0210] |
| tbb queue, per_priority, weight 64 | 529.6 / 96.79 / 3.86 / 0 | 640.0~[672.5] / 29.22~[30.70] / 3.87 / 0.0101~[0.0194] | 970.0~[1161] / 22.25~[26.64] / 3.87 / 0.0179~[0.0233] |
| tbb queue, masked, weight 64 | 554.8 / 101.4 / 3.86 / 0 | 758.9 / 34.65 / 3.87 / 0.0130~[0.0242] | 1365 / 31.30 / 3.87 / 0.0202~[0.0329] |
| tbb, weight 64 | 547.6 / 133.7 / - / 0 | 637.6 / 38.92 / - / 0.0231~[0.0283] | 686.0 / 20.93 / - / 0.0311~[0.0359] |

```
bench/report.py --filter 'bm_(fork_join/.*shape:1/branching:2/.*aliased:0/batched:0|tbb_fork_join/.*shape:1/branching:2|tbb_q_fork_join/.*shape:1/branching:2)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**`unbalanced`, branching 8**, the UTS shape at the wide one:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | **88.08 / 19.02 / 3.86 / 0** | **128.6~[138.2] / 6.94~[7.46] / 3.87 / 0.0088~[0.0235]** | **234.3~[272.9] / 6.33~[7.37] / 3.87 / 0.0131~[0.0231]** |
| tbb queue, shared, weight 0 | 92.79 / 20.03 / 3.86 / 0 | 2004 / 108.2 / 3.87 / 0.0056~[0.0099] | 11733 / 316.8 / 3.87 / 0.0086~[0.0116] |
| tbb queue, per_thread, weight 0 | 97.33 / 21.01 / 3.86 / 0 | 212.9~[235.3] / 11.49~[12.70] / 3.87 / 0.0320 | 533.5~[691.8] / 14.41~[18.68] / 3.87 / 0.0424~[0.0635] |
| tbb queue, per_priority, weight 0 | 102.5 / 22.13 / 3.86 / 0 | 267.6~[294.1] / 14.45~[15.88] / 3.87 / 0.0349~[0.0398] | 658.2~[751.7] / 17.77~[20.30] / 3.87 / 0.0273~[0.0470] |
| tbb queue, masked, weight 0 | 120.5 / 26.01 / 3.86 / 0 | 238.6~[251.8] / 12.88~[13.59] / 3.87 / 0.0193~[0.0276] | 515.4~[549.7] / 13.92~[14.84] / 3.87 / 0.0191~[0.0418] |
| tbb, weight 0 | 162.1 / 39.58 / - / 0 | 247.7 / 15.12 / - / 0.1981~[0.2284] | 314.8 / 9.61 / - / 0.2232 |
| joblet, weight 64 | **431.5 / 93.15 / 3.86 / 0** | **525.4 / 28.37 / 3.87 / 0.0024~[0.0073]** | **670.8 / 18.11 / 3.87 / 0.0041~[0.0171]** |
| tbb queue, shared, weight 64 | 437.5 / 94.45 / 3.86 / 0 | 1830 / 98.79 / 3.87 / 0.0037~[0.0064] | 9779~[12077] / 264.1~[326.1] / 3.87 / 0.0076~[0.0126] |
| tbb queue, per_thread, weight 64 | 454.9 / 98.21 / 3.86 / 0 | 589.7 / 31.83 / 3.87 / 0.0095~[0.0106] | 884.2 / 23.88 / 3.87 / 0.0242~[0.0305] |
| tbb queue, per_priority, weight 64 | 521.6 / 112.6 / 3.86 / 0 | 627.9 / 33.90 / 3.87 / 0.0041~[0.0105] | 950.2~[1022] / 25.66~[27.61] / 3.87 / 0.0160~[0.0334] |
| tbb queue, masked, weight 64 | 567.8 / 122.6 / 3.86 / 0 | 734.7 / 39.66 / 3.87 / 0.0040~[0.0116] | 965.0~[1105] / 26.06~[29.83] / 3.87 / 0.0193~[0.0251] |
| tbb, weight 64 | 519.9 / 126.9 / - / 0 | 632.7 / 38.61 / - / 0.0695 | 699.8 / 21.36 / - / 0.0796~[0.0933] |

```
bench/report.py --filter 'bm_(fork_join/.*shape:1/branching:8/.*aliased:0/batched:0|tbb_fork_join/.*shape:1/branching:8|tbb_q_fork_join/.*shape:1/branching:8)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**The unbalanced `topology_cv` is 3.87 (just under sqrt(15)), so one root branch holds nearly the whole tree.** Joblet keeps `thread_cv` at 0.0145~[0.0247] (branching 2) and 0.0131~[0.0231] (branching 8). **Other queue arms absorb the skew similarly**: `per_thread` reads 0.0213~[0.0354] and 0.0424~[0.0635], `per_priority` reads 0.0226~[0.0281] and 0.0273~[0.0470], and `masked` reads 0.0281~[0.0502] and 0.0191~[0.0418]. Only the TBB task arm shows high skew, at branching 8 (`0.2232` against `0.0734~[0.0843]` at branching 2).

**At one thread, joblet leads the TBB task arm on all four trees by 1.8x to 2.8x**, and that margin reproduces cleanly. **At eight threads, joblet takes all eight cells**, though the eight-thread column drifts between runs: `bm_tbb_fork_join` balanced branching 2 weight 64 has ranged from 717us to 1049us across runs. **Focus on the one-thread column and the overall direction.** See [bulk_steal.md](../details/bulk_steal.md) for the bulk-steal contribution on these trees.

**`masked` recovers the priority-scan cost on half the trees.** At eight threads and weight 0, it beats `per_priority` on balanced branching 2 (5.01ns against 6.86~[7.21]ns, within 18% of `per_thread`) and on unbalanced branching 8 (13.92~[14.84]ns against 17.77~[20.30]ns). It trails on balanced branching 8 (8.36~[10.23]ns against 8.06ns) and on unbalanced branching 2, where the narrow frontier empties queues constantly (21.38~[23.72]ns against 17.71~[22.34]ns). **At one thread, `masked` is the slowest queue on all four trees.**
### Zen+: fork join
<!-- machine: benchmark_zen_plus.md -->

**`topology_cv` varies by thread count on balanced branching 8.** Because total nodes equal `4096 * num_threads`, the last level fills evenly at some thread counts and unevenly at others: 0.3274 at 1 thread, 1.13 at 16, and 0.9258 at 32. Unbalanced trees stay at 3.86 to 3.87 at every thread count.

**`balanced`, branching 2**, the deepest tree here:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **137.2 / 22.33** / 0.0002 / 0 | **526.7 / 5.36** / 0.0000 / 0.2561~[0.2752] | **979.9~[1058] / 4.98~[5.38]** / 0.0000 / 0.0701~[0.0874] |
| tbb queue, shared, weight 0 | 191.4 / 31.15 / 0.0002 / 0 | 39473 / 401.5 / 0.0000 / 0.0836~[0.1279] | 76076~[18289376] / 386.9~[93025] / 0.0000 / 0.0296~[0.4599] |
| tbb queue, per_thread, weight 0 | 187.6 / 30.53 / 0.0002 / 0 | 678.3~[751.8] / 6.90~[7.65] / 0.0000 / 0.0942~[0.1267] | 1865~[27914] / 9.48~[142.0] / 0.0000 / 0.1183~[0.3868] |
| tbb queue, per_priority, weight 0 | 195.7~[238.6] / 31.85~[38.83] / 0.0002 / 0 | 1197~[1306] / 12.17~[13.29] / 0.0000 / 0.0965~[0.1660] | 11037~[29479] / 56.14~[149.9] / 0.0000 / 0.0539~[0.1355] |
| tbb queue, masked, weight 0 | 273.6 / 44.53 / 0.0002 / 0 | 944.1~[1095] / 9.60~[11.14] / 0.0000 / 0.0891~[0.1260] | 2488~[33358] / 12.66~[169.7] / 0.0000 / 0.0682~[0.2164] |
| tbb, weight 0 | 520.8 / 127.1 / - / 0 | 570.1~[659.3] / 8.70~[10.06] / - / 0.0095~[0.1901] | 1005~[1114] / 7.67~[8.50] / - / 0.0057~[0.0657] |
| joblet, weight 64 | **850.1 / 138.4** / 0.0002 / 0 | 1389 / 14.13 / 0.0000 / 0.1587~[0.1832] | 2233~[2385] / 11.36~[12.13] / 0.0000 / 0.0606~[0.0646] |
| tbb queue, shared, weight 64 | 884.1 / 143.9 / 0.0002 / 0 | 31304~[34234] / 318.4~[348.2] / 0.0000 / 0.0552~[0.0799] | 71714~[24082709] / 364.8~[122491] / 0.0000 / 0.0255~[0.4092] |
| tbb queue, per_thread, weight 64 | 878.2 / 142.9 / 0.0002 / 0 | 1352~[1506] / 13.76~[15.32] / 0.0000 / 0.0508~[0.0715] | 2778~[35332] / 14.13~[179.7] / 0.0000 / 0.0733~[0.3103] |
| tbb queue, per_priority, weight 64 | 954.5 / 155.4 / 0.0002 / 0 | 1588~[1959] / 16.16~[19.92] / 0.0000 / 0.0534~[0.0760] | 11649~[32770] / 59.25~[166.7] / 0.0000 / 0.0503~[0.1480] |
| tbb queue, masked, weight 64 | 1058 / 172.2 / 0.0002 / 0 | 1806~[2082] / 18.37~[21.18] / 0.0000 / 0.0601~[0.0911] | 3457~[29068] / 17.58~[147.8] / 0.0000 / 0.0640~[0.1420] |
| tbb, weight 64 | 1295 / 316.2 / - / 0 | **1351~[1484] / 20.62~[22.64]** / - / 0.0033~[0.1455] | **2119 / 16.16** / - / 0.0039~[0.0517] |

```
bench/report.py --filter 'bm_(fork_join/.*shape:0/branching:2/.*aliased:0/batched:0|tbb_fork_join/.*shape:0/branching:2|tbb_q_fork_join/.*shape:0/branching:2)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**`balanced`, branching 8**, the shallowest tree here:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **112.2 / 24.35** / 0.3274 / 0 | **290.0~[346.7] / 3.93~[4.70]** / 1.13 / 0.2161~[0.2810] | 631.6~[1178] / 4.28~[7.99] / 0.9258 / 0.1316~[0.1887] |
| tbb queue, shared, weight 0 | 150.8 / 32.73 / 0.3274 / 0 | 18402 / 249.6 / 1.13 / 0.1447~[0.1815] | 41506~[17394312] / 281.5~[117963] / 0.9258 / 0.0739~[0.3224] |
| tbb queue, per_thread, weight 0 | 137.1 / 29.75 / 0.3274 / 0 | 468.9~[619.9] / 6.36~[8.41] / 1.13 / 0.1455~[0.1664] | 1934~[1453603] / 13.12~[9858] / 0.9258 / 0.1798~[0.6216] |
| tbb queue, per_priority, weight 0 | 159.2~[182.3] / 34.55~[39.56] / 0.3274 / 0 | 662.5~[832.8] / 8.99~[11.30] / 1.13 / 0.1211~[0.1554] | 8187~[32210] / 55.52~[218.4] / 0.9258 / 0.0491~[0.1485] |
| tbb queue, masked, weight 0 | 215.8 / 46.83 / 0.3274 / 0 | 703.2~[816.9] / 9.54~[11.08] / 1.13 / 0.2015~[0.2355] | 1847~[450856] / 12.53~[3058] / 0.9258 / 0.1042~[0.5161] |
| tbb, weight 0 | 325.2 / 79.39 / - / 0 | 361.1~[405.5] / 5.51~[6.19] / - / 0.0178~[0.1866] | **617.0 / 4.71** / - / 0.0085~[0.0606] |
| joblet, weight 64 | **808.2 / 175.4** / 0.3274 / 0 | **987.2~[1160] / 13.39~[15.73]** / 1.13 / 0.2008~[0.2132] | 1910~[2185] / 12.96~[14.82] / 0.9258 / 0.0939~[0.1364] |
| tbb queue, shared, weight 64 | 827.5 / 179.6 / 0.3274 / 0 | 17722 / 240.4 / 1.13 / 0.0610~[0.0758] | 39122~[22872465] / 265.3~[155114] / 0.9258 / 0.0251~[0.2651] |
| tbb queue, per_thread, weight 64 | 840.1 / 182.3 / 0.3274 / 0 | 1128~[1204] / 15.30~[16.32] / 1.13 / 0.1068~[0.1150] | 3597~[1879544] / 24.39~[12746] / 0.9258 / 0.1069~[0.6821] |
| tbb queue, per_priority, weight 64 | 904.1 / 196.2 / 0.3274 / 0 | 1458 / 19.78 / 1.13 / 0.0992~[0.1502] | 9167~[1900499] / 62.17~[12889] / 0.9258 / 0.0440~[0.9157] |
| tbb queue, masked, weight 64 | 976.1 / 211.8 / 0.3274 / 0 | 1259~[1370] / 17.08~[18.59] / 1.13 / 0.1056~[0.1236] | 2518~[1170244] / 17.08~[7936] / 0.9258 / 0.0813~[0.4267] |
| tbb, weight 64 | 1080 / 263.8 / - / 0 | 1125~[1240] / 17.17~[18.92] / - / 0.0046~[0.1673] | **1777 / 13.56** / - / 0.0033~[0.0730] |

```
bench/report.py --filter 'bm_(fork_join/.*shape:0/branching:8/.*aliased:0/batched:0|tbb_fork_join/.*shape:0/branching:8|tbb_q_fork_join/.*shape:0/branching:8)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**`unbalanced`, branching 2**, the UTS shape at the deep branching factor:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **140.6 / 25.69** / 3.86 / 0 | 585.9~[660.1] / 6.72~[7.57] / 3.87 / 0.0551~[0.0839] | 1424~[1510] / 8.15~[8.64] / 3.87 / 0.0568~[0.0642] |
| tbb queue, shared, weight 0 | 175.4 / 32.05 / 3.86 / 0 | 33013 / 378.4 / 3.87 / 0.0605~[0.1843] | 62932~[23769269] / 360.1~[136004] / 3.87 / 0.0303~[0.4908] |
| tbb queue, per_thread, weight 0 | 186.0 / 33.99 / 3.86 / 0 | 1237~[1369] / 14.17~[15.69] / 3.87 / 0.0877~[0.1195] | 3314~[15719] / 18.96~[89.94] / 3.87 / 0.1088~[0.4593] |
| tbb queue, per_priority, weight 0 | 210.2 / 38.41 / 3.86 / 0 | 1616~[1783] / 18.52~[20.44] / 3.87 / 0.0944~[0.1272] | 9807~[13645] / 56.11~[78.07] / 3.87 / 0.0585~[0.2016] |
| tbb queue, masked, weight 0 | 258.4 / 47.22 / 3.86 / 0 | 1873~[2002] / 21.47~[22.95] / 3.87 / 0.0938~[0.1253] | 4228~[7642] / 24.19~[43.73] / 3.87 / 0.0837~[0.2082] |
| tbb, weight 0 | 373.5 / 91.19 / - / 0 | **500.6~[547.1] / 7.64~[8.35]** / - / 0.0083~[0.1906] | **805.9~[853.2] / 6.15~[6.51]** / - / 0.0119~[0.0507] |
| joblet, weight 64 | **846.0 / 154.6** / 3.86 / 0 | 1498~[1580] / 17.17~[18.11] / 3.87 / 0.0404~[0.0581] | 2583~[2816] / 14.78~[16.11] / 3.87 / 0.0410~[0.0542] |
| tbb queue, shared, weight 64 | 872.5 / 159.4 / 3.86 / 0 | 28796 / 330.1 / 3.87 / 0.0538~[0.1374] | 58900~[20072654] / 337.0~[114852] / 3.87 / 0.0265~[0.4692] |
| tbb queue, per_thread, weight 64 | 878.4 / 160.5 / 3.86 / 0 | 1914~[2059] / 21.94~[23.60] / 3.87 / 0.0772~[0.1049] | 3919~[19483] / 22.43~[111.5] / 3.87 / 0.0633~[0.2468] |
| tbb queue, per_priority, weight 64 | 947.2 / 173.1 / 3.86 / 0 | 2309~[2543] / 26.47~[29.15] / 3.87 / 0.0532~[0.0950] | 10983~[1196171] / 62.84~[6844] / 3.87 / 0.0569~[0.2957] |
| tbb queue, masked, weight 64 | 1041 / 190.2 / 3.86 / 0 | 2791~[2965] / 31.99~[33.99] / 3.87 / 0.0546~[0.0718] | 6752~[21464] / 38.63~[122.8] / 3.87 / 0.0754~[0.1595] |
| tbb, weight 64 | 1124 / 274.4 / - / 0 | **1273~[1376] / 19.43~[21.00]** / - / 0.0043~[0.1520] | **1900~[2016] / 14.49~[15.38]** / - / 0.0031~[0.0598] |

```
bench/report.py --filter 'bm_(fork_join/.*shape:1/branching:2/.*aliased:0/batched:0|tbb_fork_join/.*shape:1/branching:2|tbb_q_fork_join/.*shape:1/branching:2)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**`unbalanced`, branching 8**, the UTS shape at the wide one:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **114.9 / 24.81** / 3.86 / 0 | 590.8~[653.0] / 7.97~[8.81] / 3.87 / 0.0662~[0.0930] | 1388 / 9.36 / 3.87 / 0.0583~[0.0688] |
| tbb queue, shared, weight 0 | 152.1 / 32.84 / 3.86 / 0 | 19021 / 256.7 / 3.87 / 0.1147~[0.1925] | 41644~[28103148] / 280.9~[189590] / 3.87 / 0.0321~[0.3275] |
| tbb queue, per_thread, weight 0 | 143.7 / 31.02 / 3.86 / 0 | 1181~[1420] / 15.94~[19.17] / 3.87 / 0.1166~[0.1247] | 3513~[116978] / 23.70~[789.2] / 3.87 / 0.1070~[0.6545] |
| tbb queue, per_priority, weight 0 | 164.2 / 35.45 / 3.86 / 0 | 1277~[1627] / 17.23~[21.96] / 3.87 / 0.0872~[0.1222] | 8876~[65939] / 59.88~[444.8] / 3.87 / 0.0479~[0.5552] |
| tbb queue, masked, weight 0 | 218.1 / 47.09 / 3.86 / 0 | 1424~[2001] / 19.23~[27.01] / 3.87 / 0.1259~[0.1362] | 4868~[2684735] / 32.84~[18112] / 3.87 / 0.0898~[0.5531] |
| tbb, weight 0 | 322.7 / 78.78 / - / 0 | **562.2~[594.6] / 8.58~[9.07]** / - / 0.0068~[0.1885] | **857.6 / 6.54** / - / 0.0141~[0.0582] |
| joblet, weight 64 | **810.2 / 174.9** / 3.86 / 0 | 1376~[1479] / 18.57~[19.96] / 3.87 / 0.0272~[0.0665] | 2468~[2789] / 16.65~[18.82] / 3.87 / 0.0305~[0.0617] |
| tbb queue, shared, weight 64 | 830.7 / 179.3 / 3.86 / 0 | 17955 / 242.3 / 3.87 / 0.0426~[0.1029] | 39809~[24664767] / 268.6~[166394] / 3.87 / 0.0279~[0.2738] |
| tbb queue, per_thread, weight 64 | 843.0 / 182.0 / 3.86 / 0 | 1665~[2062] / 22.47~[27.82] / 3.87 / 0.0669~[0.0809] | 4861~[59702] / 32.79~[402.8] / 3.87 / 0.0699~[0.3269] |
| tbb queue, per_priority, weight 64 | 907.1 / 195.8 / 3.86 / 0 | 2340~[2495] / 31.58~[33.67] / 3.87 / 0.0588~[0.0848] | 9228~[35541] / 62.26~[239.8] / 3.87 / 0.0396~[0.4178] |
| tbb queue, masked, weight 64 | 993.7 / 214.5 / 3.86 / 0 | 2158~[2433] / 29.13~[32.83] / 3.87 / 0.0595~[0.0837] | 6591~[2677872] / 44.46~[18066] / 3.87 / 0.0637~[0.7203] |
| tbb, weight 64 | 1078 / 263.3 / - / 0 | **1305~[1416] / 19.92~[21.61]** / - / 0.0049~[0.1283] | **1999 / 15.25** / - / 0.0045~[0.0505] |

```
bench/report.py --filter 'bm_(fork_join/.*shape:1/branching:8/.*aliased:0/batched:0|tbb_fork_join/.*shape:1/branching:8|tbb_q_fork_join/.*shape:1/branching:8)' \
    --cols threads --metrics traversal_us,best_ns_per_op,topology_cv,thread_cv \
    --rounds 3 --markdown
```

**Against a `topology_cv` of 3.87, joblet holds `thread_cv` to 0.0551 (branching 2) and 0.0662 (branching 8) at 16 threads**, 58x to 70x below input skew. **The TBB task arm is the most even** at 0.0083 and 0.0068, followed by joblet, `per_thread` (0.0877 and 0.1166), and `masked` (0.0938 and 0.1259). Only the shared queue fails, on time rather than balance.

**The 32-thread column hit both machine states.** Queue cells show their good round first and their bad round in brackets, up to 675x slower on the shared queue; see [What this machine does to a number](../benchmark_zen_plus.md#what-this-machine-does-to-a-number). **Treat each 32-thread cell as a magnitude and each 32-thread queue cell as a range.** The 1-thread and 16-thread columns agree with the previous pass within 8% on joblet's weight 0 row.

**Joblet leads every arm at one thread and both balanced trees at 16 threads.** At one thread and weight 0, joblet beats the TBB task arm by **2.7x to 3.8x** across all four trees. At 16 threads, joblet wins both balanced trees (526.7us against 570.1us, and 290.0us against 361.1us) and trails slightly on both unbalanced trees (585.9us against 500.6us, and 590.8us against 562.2us). **At 32 threads, joblet wins balanced branching 2 at weight 0 and the TBB task arm wins the other seven cells**, leading by 1.8x and 1.6x on the unbalanced trees. Because TBB's idle workers block, the bad state at 32 threads does not affect it.

**Joblet beats all three queue policies that do not collapse on all four trees at 16 and 32 threads.** At 16 threads, it beats `per_thread` on every tree (526.7 vs 678.3, 290.0 vs 468.9, 585.9 vs 1237, and 590.8 vs 1181). At 32 threads, it beats `per_priority` by 6.4x to 13.0x and beats `masked` in all eight cells. **At 32 threads on unbalanced trees, `masked` trails `per_thread` by 1.3x to 1.4x** (4228us vs 3314us, and 4868us vs 3513us) because joins push only one parent and queues empty frequently, though it still beats `per_priority` by 1.8x to 2.3x.

**`per_priority` collapses at the SMT boundary**, slowing 4x to 12x from 16 to 32 threads on every tree. **The shared queue records the worst numbers in this suite**: 28.1 seconds for one unbalanced branching-8 traversal at 32 threads in the bad state (190us per node, against 32.8us at one thread), while its best round takes 41.6ms.

### Both machines: fork join

- **Lopsided trees do not skew worker load on either machine.** Against `topology_cv` of 3.87, joblet holds `thread_cv` to [0.0041 to 0.0247 at 8 threads on the M1](#m1-max-fork-join) and [0.040 to 0.066 at 16 threads on Zen+](#zen-fork-join).
- **The TBB task arm flips balance across machines**: [0.223 at branching 8 on the M1](#m1-max-fork-join) (the outlier there), against [0.005 to 0.015 on Zen+](#zen-fork-join) (the most even arm). That difference belongs to the machine, not the task model.
- **Joblet beats the TBB task arm at one thread on both machines** by [1.8x to 2.8x on the M1](#m1-max-fork-join) and [2.7x to 3.8x on Zen+](#zen-fork-join) at weight 0. At full width, joblet takes every cell on `best_ns_per_op` on the M1, while the TBB task arm takes seven of eight cells at 32 threads on Zen+ because deeper trees incur more joins.
- **The shared queue collapses on both machines**, and `per_priority` collapses at Zen+'s SMT boundary.

## What population the aliasing axis forms

**Result: a fork-join traversal keeps hundreds of live entries per thread -- far above the 64-entry leaf boundary -- on both machines.** No parameter places it near one leaf. Under one shared subtree, some cells spill on the M1 and every cell spills on Zen+, so the aliased column mostly measures the spill path.

In `bm_fork_join`, `aliased:1` maps every worker to one subtree. `bm_fork_join_population` runs the same traversal and samples `get_stats()` every 256 removal attempts on one worker. **Read only its counters, not its time**: the probe walks every leaf of every subtree and steals cache lines from other workers. Each cell reports `mean_live_per_thread` / `max_live_per_thread` / `max_spilled` / `under_leaf_pct`.

**Most multi-thread cells carry `~` flags** because the tree is fixed while thread execution order varies; treat these numbers as magnitudes.

**`under_leaf_pct` counts samples with fewer than 64 entries per thread.** Every traversal starts and ends at one node, so both columns pass through low counts twice and report similar shares. Those samples reflect startup and teardown, not aliasing.

**`aliased:0` stays on the fast path**: `max_spilled` is 0 in every cell. By contrast, the static bound `fork_topology_t::max_live_nodes` that `bm_fork_join` asserts is 1.5x to over 4x above the actual frontier, too loose to identify the active regime.

**`k_aliased_working_sets` does not apply here** because topology and thread count fix the live population.

### M1 Max: population
<!-- machine: benchmark_m1_max.md -->

|  | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| aliased:0 branching:2 shape:0 | 540.4 / 993.0 / 0 / 4.17 | 331.3~[479.9] / 533.5~[746.5] / 0 / 2.90~[5.00] | 350.7~[415.7] / 527.1~[723.5] / 0 / 3.85~[6.56] |
| aliased:0 branching:2 shape:1 | 648.8 / 1103 / 0 / 4.76 | 337.6~[381.1] / 510.5~[736.5] / 0 / 7.35~[8.70] | 304.1~[340.6] / 485.5~[615.4] / 0 / 9.43~[11.76] |
| aliased:0 branching:8 shape:0 | 900.8 / 2240 / 0 / 5.56 | 696.2~[843.2] / 1978~[2271] / 0 / 1.75~[5.77] | 658.8~[842.9] / 1611~[1835] / 0 / 0~[3.70] |
| aliased:0 branching:8 shape:1 | 856.4 / 2023 / 0 / 5.56 | 678.5~[754.8] / 1339~[1729] / 0 / 9.62~[14.52] | 327.3~[423.2] / 800.4~[974.4] / 0 / 16.98~[26.19] |
| aliased:1 branching:2 shape:0 | - | 408.1~[492.2] / 719.8~[850.2] / 0 / 0~[4.76] | 339.2~[377.7] / 529.5 / 144.0~[271.0] / 3.70~[4.11] |
| aliased:1 branching:2 shape:1 | - | 447.6~[479.7] / 805.5~[974.2] / 0 / 6.06~[11.11] | 349.9~[396.5] / 595.2 / 674.0~[870.0] / 3.23~[9.09] |
| aliased:1 branching:8 shape:0 | - | 718.2~[889.5] / 1362~[1636] / 1353~[2456] / 3.28~[3.77] | 457.9~[606.9] / 855.1~[1181] / 2747~[5359] / 3.85~[9.78] |
| aliased:1 branching:8 shape:1 | - | 662.2~[750.4] / 1202~[1328] / 713.0~[1307] / 9.23~[14.29] | 476.4~[543.0] / 861.4~[996.9] / 2815~[3884] / 13.64~[18.87] |

```
bench/report.py --filter 'bm_fork_join_population/' --cols threads \
    --metrics mean_live_per_thread,max_live_per_thread,max_spilled,under_leaf_pct --rounds 3 --markdown
```

**Live population averages 304 to 901 entries per thread and peaks at 486 to 2240** (5 to 35 leaves per thread), far above the 48-entry worst case in [`bm_scaling_aliased`](scaling.md#m1-max-oversubscription). Even the lowest mean seen across any run is 150 per thread, still over two leaves.

**`aliased:1` splits into three regimes by branching factor.** At branching 2 and four threads, no cell spills (peak 720 to 806 per thread against 1024 available per worker in one subtree). At branching 2 and eight threads, cells spill 144 to 674 entries in the lowest round. At branching 8, every thread count spills, up to 2815 in the lowest round and 5359 in the highest. Across six runs (18 traversals per cell), branching 2 at four threads always stays at 0 spilled and branching 8 always exceeds 300.

### Zen+: population
<!-- machine: benchmark_zen_plus.md -->

|  | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| aliased:0 branching:2 shape:0 | 540.4 / 993.0 / 0 / 4.17 | 241.0~[272.6] / 366.9~[542.9] / 0 / 7.20~[9.28] | 2.71~[224.1] / 475.1~[516.2] / 0 / 12.96~[98.87] |
| aliased:0 branching:2 shape:1 | 648.8 / 1103 / 0 / 4.76 | 269.5~[283.9] / 556.6~[594.4] / 0 / 14.67~[18.60] | 2.40~[198.6] / 416.4~[498.7] / 0 / 20.00~[99.25] |
| aliased:0 branching:8 shape:0 | 900.8 / 2240 / 0 / 5.56 | 392.6~[495.7] / 998.1~[1297] / 0 / 2.82~[8.33] | 4.06~[379.6] / 752.2~[1152] / 0 / 6.98~[98.85] |
| aliased:0 branching:8 shape:1 | 856.4 / 2023 / 0 / 5.56 | 258.7~[335.8] / 726.6~[1031] / 0 / 23.19~[33.33] | 5.80~[263.7] / 712.6~[857.7] / 0 / 27.66~[98.55] |
| aliased:1 branching:2 shape:0 | - | 268.4~[289.0] / 394.9~[562.0] / 2263~[4896] / 2.63~[5.48] | 6.36~[237.7] / 404.0~[439.6] / 8846~[9984] / 7.55~[97.36] |
| aliased:1 branching:2 shape:1 | - | 268.8~[300.3] / 475.8~[649.0] / 3525~[6295] / 8.33~[12.68] | 1.81~[190.4] / 365.3~[433.3] / 7616~[9777] / 19.35~[99.21] |
| aliased:1 branching:8 shape:0 | - | 477.9~[516.7] / 792.7~[882.1] / 8629~[10024] / 6.45~[10.00] | 0.7656~[382.8] / 626.4~[725.4] / 15957~[19371] / 8.43~[99.80] |
| aliased:1 branching:8 shape:1 | - | 309.2~[365.6] / 669.6~[764.8] / 6633~[8196] / 24.24~[34.57] | 6.19~[318.4] / 528.9~[592.6] / 12838~[14875] / 5.78~[98.34] |

```
bench/report.py --filter 'bm_fork_join_population/' --cols threads \
    --metrics mean_live_per_thread,max_live_per_thread,max_spilled,under_leaf_pct --rounds 3 --markdown
```

**Every 32-thread cell shows fewer than 64 entries in its lowest round** (2.40 to 5.80 unaliased, 0.77 to 6.36 aliased), while upper rounds reach 190.4 to 382.8. Because the table prints the minimum of three rounds, one round where the probe ran during drain sets the lower figure. All eight 16-thread cells average 241.0 to 477.9 entries per thread (three to seven leaves).

**Every aliased cell spills**: `max_spilled` reaches 2263 to 15957 against one subtree's 4096 entries, because 16 threads create 65536 total nodes inside one 4096-entry subtree.

### Both machines: population

- **The one-thread column is deterministic and identical on both machines.** With one worker, traversal order is fixed, so [Zen+](#zen-population) and [the M1](#m1-max-population) both report 540.4 / 993.0, 648.8 / 1103, 900.8 / 2240, and 856.4 / 2023.
- **Both machines stay far above one leaf per thread**, at hundreds of live entries per thread.
- **`aliased:1` forms three regimes on the M1 and one on Zen+.** Branching 2 at four threads [does not spill on the M1](#m1-max-population), whereas [every aliased cell spills on Zen+](#zen-population). Read each aliased cell in [the batch table](publish_groups.md#what-a-batch-add-is-worth-on-a-whole-traversal) beside its `max_spilled` value; on Zen+, that column measures spill under contention rather than pure aliasing.
