# Benchmarks: task graphs

This document measures the cost of a dependency graph. Each dispatch publishes its successors, so the tree grows and shrinks as the traversal runs. The sections cover four graph shapes, empty acquire attempts, root mask writes, write cost, CPU counters, and visit order. They also cover a graph wider than the tree, shared subtrees, steal masks, and data movement on a steal. Each section has one subsection per machine and one subsection that compares the two machines.

[benchmark.md](../benchmark.md) explains how to read a table cell, and [its task graph section](../benchmark.md#the-task-graph-shapes) shows the four shapes. The platform documents describe the two machines. [The M1 Max](../benchmark_m1_max.md#the-machine) runs at 1, 4, and 8 threads. [Zen+](../benchmark_zen_plus.md#the-machine) runs at 1, 16, and 32 threads, where 32 threads place a second thread on each core. Zen+ has [two states](../benchmark_zen_plus.md#what-this-machine-does-to-a-number) that shift the queue arms by up to 40x and leave joblet unchanged. **Do not compare a number in one machine subsection with a number in the other.** [fork_join.md](fork_join.md) covers a tree that grows from one root, and [publish_groups.md](publish_groups.md) covers batch adds.

| question | M1 Max | Zen+ |
|---|---|---|
| [A task graph, and what its shape costs](#a-task-graph-and-what-its-shape-costs) | [joblet leads the per-thread queue on three of four shapes at 8 threads, `stencil` included](#m1-max-shapes) | [the queue leads on `stencil` at 16 threads, and joblet leads all four at 32](#zen-shapes) |
| [How often a worker finds nothing](#how-often-a-worker-finds-nothing) | [joblet idles 1.08x as long as the queue on `stencil`, range 0.71x to 1.66x](#m1-max-misses) | [less idle time on three of four shapes, more on `stencil`](#zen-misses) |
| [How often the tree writes its root](#how-often-the-tree-writes-its-root) | [0.1613 writes per node on `stencil`](#m1-max-cascades) | [0.1564 writes per node](#zen-cascades) |
| [What a contended write costs](#what-a-contended-write-costs) | [the first write is free at 1 thread](#m1-max-write-probe) | [5.79ns to 7.84ns at 1 thread](#zen-write-probe) |
| [What the CPU counters say](#what-the-cpu-counters-say) | [joblet uses 23% fewer cycles on `stencil`](#m1-max-counters) | [a record of a gap that is now closed](#zen-counters) |
| [What order the arms visit a graph in](#what-order-the-arms-visit-a-graph-in) | [not the cause](#m1-max-visit-order) | [not the cause](#zen-visit-order) |

## A task graph, and what its shape costs

**Result: at 1 thread, joblet leads the per-thread queue on `random` and `all_to_all` on both machines. At full width, joblet leads on three of four shapes on the M1 (behind on `independent`) and on all four shapes at 32 threads on Zen+ (behind on `stencil` at 16 threads).** Against the arms that support priorities, joblet leads almost everywhere. A dense join degrades as threads increase on every arm, because the shape creates a contended cache line.

`bm_task_graph` runs the four 32769-node shapes from [benchmark.md](../benchmark.md#the-task-graph-shapes) (`shape:0` `independent` to `shape:3` `random`), and `bm_tbb_graph_dag` runs the same graphs on `tbb::flow::graph` with one `continue_node` per node.

**Each shape has its own table because the shapes differ by an order of magnitude in edges per node.** `best_ns_per_op` reports time per dispatch, and `traversal_us` reports wall-clock time for one graph. Inside one table, every arm walks the same graph, so rows compare directly. Each table shows weight 0 in the upper half and weight 64 in the lower half. Each cell shows `traversal_us` / `best_ns_per_op` / `thread_cv`. Work Contracts has no row because a `work_contract` has no edges, no join counter, and no continuation.

**The queue rows serve as a tighter control than `tbb::flow::graph`.** They drive `worker_team_t` directly and spin on a pop miss just as joblet spins on `try_remove`, whereas `tbb::flow::graph` blocks idle workers. Every node publishes at `normal` priority; see [benchmark.md](../benchmark.md#the-onetbb-arm) for the four queue policies.

**Every table in this section uses a narrow frontier.** All four shapes have at most 128 ready nodes per layer. Workers split that small layer into slices that drain every few operations. A narrow frontier also fits in L1 cache for an arm with no index. [When the graph is wider than the tree](wide_graph.md#when-the-graph-is-wider-than-the-tree) sweeps the width and changes the order of the arms. Read these tables as results for each shape at this narrow width.

**`all_to_all` is a dense join.** Each node in a layer depends on every node in the previous layer. All `width` predecessors decrement one counter, so its cache line moves across cores once per edge. No scheduler can eliminate that contention. Count edges per node before you compare throughput across graph shapes.

**At weight 0, the sparse shapes do not scale to the widest column**, except `independent` on the M1, which scales to 8 threads. With no payload, each node does only a removal and one decrement, so workers contend with each other. Use the weight 64 rows to judge how each arm scales.

### M1 Max: shapes
<!-- machine: benchmark_m1_max.md -->

**`independent`, one edge per node**, 128 wide and 256 deep:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | 643.5 / 19.64 / 0 | **176.2 / 5.38 / 0.0022~[0.0037]** | 97.29 / 2.97 / 0.0024~[0.0052] |
| tbb queue, shared, weight 0 | **514.5 / 15.70 / 0** | 2592 / 79.10 / 0.0065~[0.0218] | 8825 / 269.3 / 0.0055~[0.0099] |
| tbb queue, per_thread, weight 0 | 523.5 / 15.98 / 0 | 177.7 / 5.42 / 0.0039~[0.0072] | **80.58 / 2.46 / 0.0130~[0.0143]** |
| tbb queue, per_priority, weight 0 | 637.3 / 19.45 / 0 | 273.7~[311.9] / 8.35~[9.52] / 0.0024~[0.0033] | 216.3 / 6.60 / 0.0034~[0.0063] |
| tbb queue, masked, weight 0 | 848.8 / 25.90 / 0 | 252.7~[272.9] / 7.71~[8.33] / 0.0008~[0.0023] | 134.5~[147.9] / 4.10~[4.51] / 0.0037~[0.0054] |
| tbb, weight 0 | 955.9~[1013] / 29.17~[30.92] / 0 | 382.7 / 11.68 / 0.0242~[0.0431] | 470.5 / 14.36 / 0.3759~[0.3958] |
| joblet, weight 64 | 4161 / 127.0 / 0 | 1070 / 32.66 / 0.0009~[0.0012] | 562.9 / 17.18 / 0.0047~[0.0060] |
| tbb queue, shared, weight 64 | **3398 / 103.7 / 0** | 2417 / 73.75 / 0.0039~[0.0085] | 8888 / 271.2 / 0.0030~[0.0049] |
| tbb queue, per_thread, weight 64 | 3489 / 106.5 / 0 | **906.1 / 27.65 / 0.0008~[0.0011]** | **470.5 / 14.36 / 0.0060~[0.0088]** |
| tbb queue, per_priority, weight 64 | 4231 / 129.1 / 0 | 915.4 / 27.94 / 0.0022~[0.0026] | 542.8 / 16.56 / 0.0048~[0.0081] |
| tbb queue, masked, weight 64 | 3655 / 111.5 / 0 | 952.8 / 29.07 / 0.0012~[0.0021] | 494.5 / 15.09 / 0.0050~[0.0082] |
| tbb, weight 64 | 4131~[4352] / 126.1~[132.8] / 0 | 1182 / 36.06 / 0.0045~[0.0201] | 1019 / 31.10 / 0.1773 |

```
bench/report.py --filter 'bm_(task_graph/.*shape:0/.*batched:0|tbb_graph_dag/.*shape:0/|tbb_q_graph_dag/.*shape:0/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**`stencil`, three edges per node**, at the same 128 by 256:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | 706.5 / 21.56 / 0 | **481.8 / 14.70 / 0.0074~[0.0162]** | **748.8 / 22.85 / 0.0312~[0.0435]** |
| tbb queue, shared, weight 0 | **606.0 / 18.49 / 0** | 2333 / 71.20 / 0.0041~[0.0076] | 7565 / 230.8 / 0.0009~[0.0035] |
| tbb queue, per_thread, weight 0 | 654.1 / 19.96 / 0 | 727.8 / 22.21 / 0.0187~[0.0320] | 750.0~[898.5] / 22.89~[27.42] / 0.0512~[0.0573] |
| tbb queue, per_priority, weight 0 | 782.7 / 23.89 / 0 | 729.0~[771.9] / 22.25~[23.56] / 0.0185~[0.0340] | 895.4~[1030] / 27.32~[31.44] / 0.0409~[0.0703] |
| tbb queue, masked, weight 0 | 971.7 / 29.65 / 0 | 851.2~[917.2] / 25.97~[27.99] / 0.0093~[0.0495] | 1075 / 32.82 / 0.0298~[0.0533] |
| tbb, weight 0 | 1291 / 39.39 / 0 | 784.7~[833.4] / 23.95~[25.43] / 0.0569~[0.0972] | 1158 / 35.34 / 0.0926~[0.0994] |
| joblet, weight 64 | 4150 / 126.6 / 0 | **1101 / 33.60 / 0.0046~[0.0119]** | **923.3~[983.8] / 28.18~[30.02] / 0.0289~[0.0484]** |
| tbb queue, shared, weight 64 | **3477 / 106.1 / 0** | 2584 / 78.85 / 0.0054~[0.0120] | 7545 / 230.3 / 0.0012~[0.0029] |
| tbb queue, per_thread, weight 64 | 3538 / 108.0 / 0 | 1232 / 37.59 / 0.0067~[0.0260] | 1003~[1136] / 30.60~[34.67] / 0.0373~[0.0452] |
| tbb queue, per_priority, weight 64 | 4110 / 125.4 / 0 | 1290 / 39.38 / 0.0069~[0.0073] | 1206~[1289] / 36.79~[39.34] / 0.0385~[0.0441] |
| tbb queue, masked, weight 64 | 3644 / 111.2 / 0 | 1461 / 44.57 / 0.0127~[0.0275] | 1366 / 41.68 / 0.0438~[0.0578] |
| tbb, weight 64 | 5103 / 155.7 / 0 | 1663~[1756] / 50.76~[53.59] / 0.0165~[0.0386] | 1659~[1743] / 50.63~[53.19] / 0.0533~[0.0584] |

```
bench/report.py --filter 'bm_(task_graph/.*shape:1/.*batched:0|tbb_graph_dag/.*shape:1/|tbb_q_graph_dag/.*shape:1/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**`all_to_all`, a whole layer of edges per node**, 64 wide and 512 deep:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | **4838 / 147.6 / 0** | 24945~[29857] / 761.2~[911.1] / 0.0022~[0.0038] | **28722 / 876.5 / 0.0025~[0.0078]** |
| tbb queue, shared, weight 0 | 4996 / 152.5 / 0 | 24557~[29182] / 749.4~[890.5] / 0.0013~[0.0031] | 29898 / 912.4 / 0.0022~[0.0046] |
| tbb queue, per_thread, weight 0 | 4976 / 151.9 / 0 | 27150 / 828.5 / 0.0018~[0.0056] | 29657 / 905.0 / 0.0034~[0.0060] |
| tbb queue, per_priority, weight 0 | 5034 / 153.6 / 0 | **22107~[28197] / 674.6~[860.5] / 0.0011~[0.0030]** | 28876 / 881.2 / 0.0035~[0.0063] |
| tbb queue, masked, weight 0 | 5211 / 159.0 / 0 | 23136~[26185] / 706.0~[799.1] / 0.0025~[0.0032] | 29135 / 889.1 / 0.0021~[0.0067] |
| tbb, weight 0 | 12825 / 391.4 / 0 | 26854~[35245] / 819.5~[1076] / 0.0030~[0.0062] | 42563 / 1299 / 0.0068~[0.0118] |
| joblet, weight 64 | 7608 / 232.2 / 0 | 22030~[25882] / 672.3~[789.8] / 0.0004~[0.0016] | **28774 / 878.1 / 0.0020~[0.0094]** |
| tbb queue, shared, weight 64 | 7537 / 230.0 / 0 | 25717~[36491] / 784.8~[1114] / 0.0008~[0.0029] | 29841 / 910.7 / 0.0023~[0.0059] |
| tbb queue, per_thread, weight 64 | **7511 / 229.2 / 0** | 22209~[27348] / 677.7~[834.6] / 0.0006~[0.0022] | 29380 / 896.6 / 0.0035~[0.0068] |
| tbb queue, per_priority, weight 64 | 7572 / 231.1 / 0 | 22017~[27602] / 671.9~[842.3] / 0.0006~[0.0034] | 29114 / 888.5 / 0.0034~[0.0059] |
| tbb queue, masked, weight 64 | 8014 / 244.6 / 0 | **20961~[34710] / 639.7~[1059] / 0.0017~[0.0024]** | 29585 / 902.8 / 0.0011~[0.0057] |
| tbb, weight 64 | 11864~[15721] / 362.1~[479.8] / 0 | 32234~[39290] / 983.7~[1199] / 0.0012~[0.0077] | 42600 / 1300 / 0.0056~[0.0069] |

```
bench/report.py --filter 'bm_(task_graph/.*shape:2/.*batched:0|tbb_graph_dag/.*shape:2/|tbb_q_graph_dag/.*shape:2/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**`random`, one mandatory edge plus a mean of three more**, at 128 by 256:

| | threads 1 | threads 4 | threads 8 |
|---|---|---|---|
| joblet, weight 0 | **1058 / 32.29 / 0** | **1103 / 33.65 / 0.0121~[0.0222]** | **2080 / 63.48 / 0.0104~[0.0188]** |
| tbb queue, shared, weight 0 | 1108 / 33.82 / 0 | 2590 / 79.02 / 0.0034~[0.0069] | 7405 / 226.0 / 0.0023~[0.0043] |
| tbb queue, per_thread, weight 0 | 1283 / 39.15 / 0 | 1320 / 40.28 / 0.0240~[0.0758] | 2335 / 71.27 / 0.0472~[0.0655] |
| tbb queue, per_priority, weight 0 | 1341 / 40.93 / 0 | 1235 / 37.68 / 0.0240~[0.0526] | 2348~[2509] / 71.64~[76.58] / 0.0134~[0.0519] |
| tbb queue, masked, weight 0 | 1419 / 43.29 / 0 | 1420 / 43.35 / 0.0341~[0.0518] | 2731 / 83.35 / 0.0322~[0.0626] |
| tbb, weight 0 | 2006 / 61.21 / 0 | 1204 / 36.75 / 0.0264~[0.0616] | 2444 / 74.58 / 0.0300~[0.0423] |
| joblet, weight 64 | **3284 / 100.2 / 0** | **1485 / 45.31 / 0.0127~[0.0200]** | **2214 / 67.58 / 0.0135~[0.0260]** |
| tbb queue, shared, weight 64 | 3438 / 104.9 / 0 | 2702 / 82.46 / 0.0060~[0.0124] | 7450 / 227.4 / 0.0013~[0.0017] |
| tbb queue, per_thread, weight 64 | 3607 / 110.1 / 0 | 1557 / 47.51 / 0.0069~[0.0692] | 2428 / 74.09 / 0.0394~[0.0731] |
| tbb queue, per_priority, weight 64 | 3833 / 117.0 / 0 | 1606 / 49.00 / 0.0293~[0.0392] | 2610 / 79.64 / 0.0148~[0.0694] |
| tbb queue, masked, weight 64 | 3859 / 117.8 / 0 | 1841 / 56.17 / 0.0303~[0.0490] | 2870 / 87.57 / 0.0268~[0.0753] |
| tbb, weight 64 | 4654 / 142.0 / 0 | 1882 / 57.42 / 0.0140~[0.0274] | 2779 / 84.81 / 0.0223~[0.0255] |

```
bench/report.py --filter 'bm_(task_graph/.*shape:3/.*batched:0|tbb_graph_dag/.*shape:3/|tbb_q_graph_dag/.*shape:3/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**joblet leads the per-thread queue on `stencil` at 4 and 8 threads**: 14.70ns per node against 22.21ns at 4 threads, and 22.85ns against 22.89~[27.42]ns at 8 threads. At 1 thread, the queue leads at 19.96ns against 21.56ns. joblet also leads `random` at 8 threads (63.48ns against 71.27ns) and `all_to_all` (by 3.2%). **On `independent`, the queue leads at 1 and 8 threads**: by 3.66ns per node at 1 thread (15.98ns against 19.64ns) and by 17% at 8 threads (2.46ns against 2.97ns). At 4 threads, the two arms stay within 0.8% (5.38ns against 5.42ns).

**joblet leads the priority-aware queue arms.** At 8 threads, joblet takes `independent` (2.97ns against 6.60ns and 4.10~[4.51]ns) and `all_to_all` (876.5ns against 881.2ns and 889.1ns). **Both structures pay for priority support, and joblet pays less.** A walk over four queues (three of them empty) costs `per_priority` 2.68x on `independent` (216.3us against 80.58us). A check of four root masks costs joblet 21% against the same priority-free queue (97.29us against 80.58us).

**The `masked` arm prices that scan, and its value depends on the shape.** Compare `per_priority` against `masked` at 8 threads and weight 0:

| | scan the index removes | what the index costs | net |
|---|---|---|---|
| `independent` | 2.68x, 6.60ns against `per_thread`'s 2.46 | 1.67x | 4.10~[4.51]ns, still 67% over no priorities at all |
| `stencil` | at most 1.19x, 27.32~[31.44] against 22.89~[27.42] | more than that | 32.82, worse than either |
| `random` | none, 71.64~[76.58] against 71.27 | 1.17x | 83.35, pure loss |
| `all_to_all` | none that the shape lets show | swamped by the join | 889.1 against 881.2, a wash |

The index removes the scan cost and adds a nearly fixed cost for state changes. `independent` keeps its queues shallow and rarely empty, so the index saves time. `random` has no scan cost to remove, so the index only adds overhead. **At 1 thread, `masked` is the slowest queue policy on every shape**: 25.90ns, 29.65ns, 159.0ns, and 43.29ns. With no shared work, the count and mask load are pure overhead.

**The shared queue collapses**: it reaches 269.3ns per node at 8 threads on `independent`, which is 109x the per-thread policy.

**`all_to_all` degrades on every arm.** joblet slows from 4838us at 1 thread to 28722us at 8 threads. oneTBB slows from 12825us to 42563us, and the four queue policies slow from about 5000us to about 29500us. Each arm loses 3.3x to 6.0x.

**At weight 0, joblet on `independent` drops from 176.2us at 4 threads to 97.29us at 8 threads**, a 45% reduction. At weight 64, the same row scales 7.4x, from 4161us to 562.9us.
### Zen+: shapes
<!-- machine: benchmark_zen_plus.md -->

**`independent`, one edge per node**, 128 wide and 256 deep:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **751.7 / 22.94** / 0 | **55.90~[70.60] / 1.71~[2.15]** / 0.0195~[0.0635] | **55.40 / 1.69** / 0.0151~[0.0210] |
| tbb queue, shared, weight 0 | 1074 / 32.76 / 0 | 13878 / 423.5 / 0.1903~[0.2275] | 532507~[7337929] / 16250~[223929] / 0.0482~[0.0718] |
| tbb queue, per_thread, weight 0 | 1010~[1106] / 30.81~[33.76] / 0 | 83.60~[95.10] / 2.55~[2.90] / 0.0709~[0.0874] | 74.70~[85.00] / 2.28~[2.59] / 0.0396~[0.0580] |
| tbb queue, per_priority, weight 0 | 1024~[1089] / 31.26~[33.22] / 0 | 230.0 / 7.02 / 0.1073~[0.1281] | 1672~[1882] / 51.01~[57.44] / 0.0402~[0.0526] |
| tbb queue, masked, weight 0 | 1548 / 47.25 / 0 | 136.9~[149.9] / 4.18~[4.57] / 0.0386~[0.0589] | 94.60~[159.8] / 2.89~[4.88] / 0.0225~[0.0587] |
| tbb, weight 0 | 6916~[9573] / 211.1~[292.1] / 0 | 958.3~[1030] / 29.24~[31.42] / 0.0596~[0.1073] | 766.6~[811.2] / 23.39~[24.76] / 0.0601~[0.0924] |
| joblet, weight 64 | 6763 / 206.4 / 0 | 444.5 / 13.56 / 0.0253~[0.0514] | 289.1 / 8.82 / 0.0025~[0.0042] |
| tbb queue, shared, weight 64 | 6553 / 200.0 / 0 | 9972 / 304.3 / 0.0448~[0.0959] | 630928~[6293928] / 19254~[192070] / 0.0502~[0.0803] |
| tbb queue, per_thread, weight 64 | **6407 / 195.5** / 0 | **434.5 / 13.26** / 0.0499~[0.0686] | **285.3 / 8.71** / 0.0071~[0.0120] |
| tbb queue, per_priority, weight 64 | 7420 / 226.4 / 0 | 600.9 / 18.34 / 0.0459~[0.0806] | 1796~[2001] / 54.82~[61.07] / 0.0486~[0.0765] |
| tbb queue, masked, weight 64 | 7850 / 239.6 / 0 | 523.4 / 15.97 / 0.0245~[0.0461] | 360.4 / 11.00 / 0.0033~[0.0162] |
| tbb, weight 64 | 12683~[16865] / 387.0~[514.7] / 0 | 1393~[1492] / 42.52~[45.53] / 0.0594~[0.1186] | 1164 / 35.51 / 0.0434~[0.0756] |

```
bench/report.py --filter 'bm_(task_graph/.*shape:0/.*batched:0|tbb_graph_dag/.*shape:0/|tbb_q_graph_dag/.*shape:0/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**`stencil`, three edges per node**, at the same 128 by 256:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **1094~[1210] / 33.39~[36.94]** / 0 | 632.1 / 19.29 / 0.0665~[0.1001] | **633.6 / 19.34** / 0.0536~[0.0608] |
| tbb queue, shared, weight 0 | 1497 / 45.69 / 0 | 12950 / 395.2 / 0.1108~[0.1480] | 704567~[6634223] / 21501~[202454] / 0.0654~[0.0854] |
| tbb queue, per_thread, weight 0 | 1414 / 43.16 / 0 | **564.9~[595.2] / 17.24~[18.16]** / 0.2158~[0.2600] | 4022~[96111] / 122.7~[2933] / 0.0783~[0.1086] |
| tbb queue, per_priority, weight 0 | 1434 / 43.76 / 0 | 865.2 / 26.40 / 0.1812~[0.2180] | 1779~[3996] / 54.30~[122.0] / 0.0858~[0.0934] |
| tbb queue, masked, weight 0 | 1790~[1983] / 54.61~[60.51] / 0 | 1016~[1067] / 31.00~[32.56] / 0.0962~[0.1063] | 1104~[24790] / 33.69~[756.5] / 0.0957~[0.1008] |
| tbb, weight 0 | 8552~[10039] / 261.0~[306.4] / 0 | 1843~[2266] / 56.24~[69.14] / 0.0355~[0.0736] | 2073 / 63.27 / 0.0279~[0.0415] |
| joblet, weight 64 | 6947 / 212.0 / 0 | 1080 / 32.95 / 0.0487~[0.0851] | **979.7 / 29.90** / 0.0380~[0.0533] |
| tbb queue, shared, weight 64 | 6904 / 210.7 / 0 | 10758 / 328.3 / 0.0235~[0.0265] | 666993~[5000325] / 20354~[152593] / 0.0814~[0.0898] |
| tbb queue, per_thread, weight 64 | **6863 / 209.4** / 0 | **940.1~[1022] / 28.69~[31.18]** / 0.1640~[0.2380] | 1047~[161734] / 31.95~[4936] / 0.0777~[0.1032] |
| tbb queue, per_priority, weight 64 | 7787 / 237.6 / 0 | 1150 / 35.09 / 0.1509~[0.1789] | 2032~[102361] / 62.02~[3124] / 0.0993 |
| tbb queue, masked, weight 64 | 8289 / 253.0 / 0 | 1467 / 44.78 / 0.0724~[0.1098] | 1478~[1663] / 45.09~[50.75] / 0.0889~[0.0996] |
| tbb, weight 64 | 15322~[16939] / 467.6~[516.9] / 0 | 2614 / 79.78 / 0.0492~[0.0799] | 2117~[2319] / 64.60~[70.77] / 0.0308~[0.0458] |

```
bench/report.py --filter 'bm_(task_graph/.*shape:1/.*batched:0|tbb_graph_dag/.*shape:1/|tbb_q_graph_dag/.*shape:1/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**`all_to_all`, a whole layer of edges per node**, 64 wide and 512 deep:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **13644 / 416.4** / 0 | 28411 / 867.0 / 0.0116~[0.0188] | **21358~[33530] / 651.8~[1023]** / 0.0174~[0.0263] |
| tbb queue, shared, weight 0 | 13898 / 424.1 / 0 | 33047 / 1008 / 0.0082~[0.0101] | 510564~[3089291] / 15581~[94275] / 0.1475~[0.1737] |
| tbb queue, per_thread, weight 0 | 13820 / 421.7 / 0 | 30320 / 925.3 / 0.0111~[0.0134] | 243142~[3004179] / 7420~[91677] / 0.0260~[0.0492] |
| tbb queue, per_priority, weight 0 | 13974 / 426.5 / 0 | **27652 / 843.8** / 0.0135~[0.0175] | 132598~[1556644] / 4046~[47504] / 0.0314~[0.0585] |
| tbb queue, masked, weight 0 | 14360 / 438.2 / 0 | 31148 / 950.5 / 0.0190~[0.0440] | 262712~[1092798] / 8017~[33349] / 0.0743~[0.1320] |
| tbb, weight 0 | 50274 / 1534 / 0 | 47610~[52108] / 1453~[1590] / 0.0269~[0.0434] | 37904 / 1157 / 0.0390~[0.0468] |
| joblet, weight 64 | 19170 / 585.0 / 0 | 27787 / 848.0 / 0.0127~[0.0199] | **21246~[47549] / 648.3~[1451]** / 0.0223~[0.0353] |
| tbb queue, shared, weight 64 | 18889 / 576.4 / 0 | 27846 / 849.8 / 0.0242~[0.0316] | 300550~[1340576] / 9172~[40910] / 0.1214~[0.1370] |
| tbb queue, per_thread, weight 64 | **18628 / 568.5** / 0 | 27524 / 840.0 / 0.0209~[0.0236] | 276368~[1369631] / 8434~[41797] / 0.0232~[0.0696] |
| tbb queue, per_priority, weight 64 | 20156 / 615.1 / 0 | **27259 / 831.8** / 0.0084~[0.0241] | 123145~[811214] / 3758~[24756] / 0.0233~[0.0409] |
| tbb queue, masked, weight 64 | 20828 / 635.6 / 0 | 30694 / 936.7 / 0.0461~[0.0597] | 228350~[1451949] / 6968~[44309] / 0.0782~[0.1117] |
| tbb, weight 64 | 57520 / 1755 / 0 | 46249~[50648] / 1411~[1546] / 0.0257~[0.0403] | 38489 / 1175 / 0.0260~[0.0517] |

```
bench/report.py --filter 'bm_(task_graph/.*shape:2/.*batched:0|tbb_graph_dag/.*shape:2/|tbb_q_graph_dag/.*shape:2/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**`random`, one mandatory edge plus a mean of three more**, at 128 by 256:

| | threads 1 | threads 16 | threads 32 |
|---|---|---|---|
| joblet, weight 0 | **1462~[1549] / 44.61~[47.28]** / 0 | **1922 / 58.65** / 0.0411~[0.0473] | **1667 / 50.87** / 0.0448~[0.0493] |
| tbb queue, shared, weight 0 | 1702 / 51.94 / 0 | 11971 / 365.3 / 0.1103~[0.1267] | 530556~[2215059] / 16191~[67596] / 0.0888~[0.2562] |
| tbb queue, per_thread, weight 0 | 1855~[2330] / 56.60~[71.10] / 0 | 2617 / 79.86 / 0.1007~[0.1181] | 7730~[67732] / 235.9~[2067] / 0.0396~[0.0761] |
| tbb queue, per_priority, weight 0 | 2011 / 61.38 / 0 | 2815 / 85.91 / 0.0696~[0.0955] | 14534~[65230] / 443.5~[1991] / 0.0401~[0.0972] |
| tbb queue, masked, weight 0 | 2188 / 66.77 / 0 | 2861 / 87.31 / 0.0625~[0.0932] | 2598~[35849] / 79.29~[1094] / 0.0769~[0.1102] |
| tbb, weight 0 | 10163~[10946] / 310.1~[334.0] / 0 | 3737 / 114.0 / 0.0511~[0.0945] | 3571 / 109.0 / 0.0202~[0.0437] |
| joblet, weight 64 | 7125~[7652] / 217.4~[233.5] / 0 | **2395 / 73.10** / 0.0333~[0.0430] | **2014 / 61.45** / 0.0469 |
| tbb queue, shared, weight 64 | 7104 / 216.8 / 0 | 10080 / 307.6 / 0.0199~[0.0378] | 647003~[2173361] / 19744~[66324] / 0.0866~[0.1292] |
| tbb queue, per_thread, weight 64 | **7101 / 216.7** / 0 | 2751 / 83.95 / 0.0823~[0.0959] | 18246~[86271] / 556.8~[2633] / 0.0319~[0.0815] |
| tbb queue, per_priority, weight 64 | 7929 / 242.0 / 0 | 2947 / 89.94 / 0.0821~[0.0881] | 7545~[96947] / 230.2~[2959] / 0.0430~[0.0939] |
| tbb queue, masked, weight 64 | 8434 / 257.4 / 0 | 3204 / 97.77 / 0.0508~[0.0722] | 3217~[102161] / 98.17~[3118] / 0.0582~[0.0919] |
| tbb, weight 64 | 16619 / 507.2 / 0 | 3745 / 114.3 / 0.0478~[0.0713] | 3531~[3928] / 107.7~[119.9] / 0.0229~[0.0291] |

```
bench/report.py --filter 'bm_(task_graph/.*shape:3/.*batched:0|tbb_graph_dag/.*shape:3/|tbb_q_graph_dag/.*shape:3/)' \
    --cols threads \
    --metrics traversal_us,best_ns_per_op,thread_cv --rounds 3 --markdown
```

**This pass encountered both machine states.** The sentinel recorded the good state before rounds 1 to 3 and the bad state after the last round. Many queue cells at 32 threads reflect the collapsed state, while joblet does not move; see [what this machine does to a number](../benchmark_zen_plus.md#what-this-machine-does-to-a-number).

**At 1 thread, joblet leads the per-thread queue on all four shapes**: -7.87ns per node on `independent`, -9.77ns on `stencil`, -11.99ns on `random`, and -5.3ns on `all_to_all`. With 1 worker, there is no contention, no steal, and no cascade.

**At 16 threads, the queue leads on `stencil` and nowhere else**: 564.9~[595.2]us against 632.1us, so joblet is 1.12x behind. A tree of domains with one domain per CCX recovers that lead; see [Zen+: domains](topology.md#zen-domains). At 32 threads, joblet leads all four shapes, including `stencil` at 633.6us against the queue's collapsed 4022us. On `independent`, joblet leads by 33.1% at 16 threads (55.90us against 83.60us) and by 25.8% at 32 threads (55.40us against 74.70us).

**Against the two priority-aware queue arms, joblet leads on seven of eight pairs at 16 threads and all eight at 32 threads.** At 16 threads, joblet leads `masked` on every shape and leads `per_priority` on three shapes, while `per_priority` leads `all_to_all` by 2.7% (27652us against 28411us). At 32 threads, joblet leads both on all four shapes. **The `per_priority` scan breaks down at 32 threads**: four queues per thread over 32 threads make 128 locations. `independent` jumps from 230.0us at 16 threads to 1672us at 32 threads, which matches the collapse in [the scaling table](scaling.md#zen-steady-state). **`masked` avoids that collapse on `independent`**: 94.60us at 32 threads against 1672us, a factor of 18. However, `masked` loses when frontiers empty: `stencil` puts it behind `per_priority` at 1 thread (1790us against 1434us), and `all_to_all` reaches 262712us at 32 threads at [6.3ns per atomic](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document).

**On `independent`, only `per_priority` collapses between 16 and 32 threads (by 7.3x).** joblet improves on all four shapes between 16 and 32 threads.

**`all_to_all` degrades on five of the six arms.** joblet slows from 13644us to 21358us, and the four queue policies lose 10x to 37x in their collapsed 32-thread cells. **`tbb::flow::graph` is the one arm that improves**: it drops from 50274us to 37904us at weight 0 and from 57520us to 38489us at weight 64, because its idle workers block while every other arm spins. Even so, it starts 3.7x behind joblet at 1 thread and stays 1.77x behind at 32 threads, where joblet's 21358us is the lowest cell.

**At weight 0, `independent` still improves to 32 threads**: joblet drops from 55.90us at 16 threads to 55.40us at 32 threads, and `random` reads 1462us, 1922us, and 1667us. At weight 64, `independent` scales 23.4x, from 6763us to 289.1us.

### Both machines: shapes

- **At 1 thread, joblet leads the per-thread queue on `random` and `all_to_all` on both machines**: [6.86ns and 4.3ns per node on the M1](#m1-max-shapes), and [12.0ns and 5.3ns on Zen+](#zen-shapes). The two machines differ on `stencil` and `independent`. The queue leads on the M1 by [1.60ns and 3.66ns](#m1-max-shapes), while joblet leads on Zen+ by [9.77ns and 7.87ns](#zen-shapes).
- **At full width, `stencil` is level or favors joblet on the M1 and favors the queue on Zen+ at 16 threads**: [22.85ns against 22.89~[27.42]ns at 8 threads](#m1-max-shapes), and [19.29ns against 17.24ns at 16 threads](#zen-shapes) (1.12x behind). joblet leads `random` and `all_to_all` on both machines.
- **At full width, `independent` favors the queue on the M1 and joblet on Zen+.** On the M1, the queue [leads at 2.46ns against 2.97ns at 8 threads](#m1-max-shapes). On Zen+, joblet [leads by 25.8% at 32 threads](#zen-shapes). Both machines seed each node on the thread that owns its column.
- **joblet leads the priority-aware queue arms on both machines.** The `per_priority` scan costs the most at the highest thread count.
- **`all_to_all` degrades on every spin-wait arm on both machines**: [3.3x to 6.0x over 8 threads](#m1-max-shapes) and [1.57x on joblet over 32 threads](#zen-shapes). The sweeps use different thread counts and memory topologies, so compare only the direction. `tbb::flow::graph` improves on Zen+ but not on the M1.
- **The weight 64 rows scale on both machines**: [7.4x](#m1-max-shapes) and [23.4x](#zen-shapes) on `independent`.

## How often a worker finds nothing

**Result: after adjustment for miss cost, joblet idle time on `stencil` is 1.08x the per-thread queue on the M1 (range 0.71x to 1.66x) and 1.14x on Zen+ (range 0.72x to 1.14x).** Because the flagged cells span wide ranges, this pass cannot rule idle time in or out on either machine. On the M1, joblet leads that row anyway.

`miss_pct` is the percentage of acquire attempts that return empty, counted inside `run_dag_traversal` by the same code for both arms. All rows use weight 0 and shapes `shape 0` to `shape 3`. One thread never misses on any shape or arm, so those rows are omitted. **Read each cell as a lower bound.** `miss_pct` is descriptive, so `--rounds` reports the lowest value. Almost every cell moved by more than 5% between rounds because empty attempts depend on thread positions when a gap opens.

**`miss_pct` equals idle time divided by the cost of one attempt, and only idle time reflects the graph.** An idle worker spins on `try_acquire`, so an arm with a cheap miss records more attempts in the same idle window. Both arms retire the same node count, so misses per node equal `p / (1 - p)`. Multiply that value by the miss cost of each arm to get idle time per node, which is the quantity to compare.

**A high miss rate does not imply a loss for the tree, and miss rate does not order the arms.** On both machines, joblet wins shapes where it misses more and loses shapes where it misses less.

### M1 Max: misses
<!-- machine: benchmark_m1_max.md -->

| | `independent` | `stencil` | `all_to_all` | `random` |
|---|---|---|---|---|
| joblet, threads 4 | 0.7201~[0.7975] | 0.4820~[0.7545] | 39.37 | 1.50~[1.71] |
| joblet, threads 8 | 1.88~[2.68] | 3.04~[31.56] | 80.36 | 14.85~[16.58] |
| tbb queue, shared, threads 4 | 6.87~[11.17] | 10.18 | 76.58 | 8.49~[9.37] |
| tbb queue, shared, threads 8 | 9.46~[26.84] | 19.64~[31.30] | 96.41 | 69.18~[92.58] |
| tbb queue, per_thread, threads 4 | 1.32~[3.52] | 0.9706~[1.10] | 35.79~[38.75] | 1.12~[1.87] |
| tbb queue, per_thread, threads 8 | 2.37~[3.43] | 2.55~[41.83] | 68.24~[80.37] | 16.29~[35.05] |
| tbb queue, per_priority, threads 4 | 0.3672~[1.04] | 0.1858~[0.2410] | 13.26~[14.35] | 0.4333 |
| tbb queue, per_priority, threads 8 | 0.6174~[1.55] | 0.6665~[2.58] | 45.08~[58.03] | 6.24~[47.73] |
| tbb queue, masked, threads 4 | 0.4002 | 0.4778~[0.6691] | 29.46~[35.03] | 0.9631~[1.22] |
| tbb queue, masked, threads 8 | 0.7314~[0.9427] | 2.17~[6.47] | 84.09 | 12.23~[22.34] |

```
bench/report.py --filter 'bm_(task_graph/.*weight:0/batched:0|tbb_q_graph_dag/.*weight:0/)' \
    --cols shape --metrics miss_pct --rounds 3
```

**On `stencil` at 8 threads, joblet misses more often on the best round: 3.04~[31.56]% against 2.55~[41.83]% for the per-thread queue.** Both cells span wide ranges, so this pass cannot determine which arm idles less.

**joblet gets its best relative result on `random`**, where it has its second highest miss rate (14.85~[16.58]%) and leads the priority-free queue by 10.9%. `all_to_all` misses most (80.36%) and joblet leads by 3.2%. `independent` misses little, and joblet sits inside the queue range there.

### Zen+: misses
<!-- machine: benchmark_zen_plus.md -->

| | `independent` | `stencil` | `all_to_all` | `random` |
|---|---|---|---|---|
| joblet, 1 thread | 0 | 0 | 0 | 0 |
| joblet, threads 16 | 6.82~[8.43] | 3.52~[9.09] | 95.36 | 19.94~[33.59] |
| joblet, threads 32 | 71.64~[96.78] | 92.86~[99.13] | 99.80 | 97.43 |
| tbb queue, shared, threads 16 | 1.85~[2.60] | 3.51~[78.98] | 98.05 | 2.95~[57.34] |
| tbb queue, shared, threads 32 | 99.96 | 100.00 | 100.00 | 100.00 |
| tbb queue, per_thread, threads 16 | 0.6103~[0.7195] | 1.87~[3.28] | 75.80 | 4.12~[19.06] |
| tbb queue, per_thread, threads 32 | 86.61~[99.13] | 99.44 | 99.96 | 99.73 |
| tbb queue, per_priority, threads 16 | 0.7459~[1.08] | 0.1392~[1.07] | 48.29~[52.68] | 0.8741~[6.24] |
| tbb queue, per_priority, threads 32 | 33.22~[85.11] | 92.47~[99.24] | 99.70 | 98.45 |
| tbb queue, masked, threads 16 | 0.9572~[1.04] | 0.7287~[0.9534] | 94.44 | 4.82~[5.85] |
| tbb queue, masked, threads 32 | 46.57~[98.33] | 95.23 | 99.69 | 95.49 |

```
bench/report.py --filter 'bm_(task_graph/.*weight:0/batched:0|tbb_q_graph_dag/.*weight:0/)' --cols shape --metrics miss_pct --rounds 3
```

The rough order holds across the spread: `per_priority` misses least at 16 threads, while joblet and the shared queue miss most.

**A joblet miss runs three mask loads at [2.88ns](one_operation.md#zen-structure), while a per-thread queue `pop_miss` takes 33.15ns (11.5x).** At 16 threads:

| | `independent` | `stencil` | `all_to_all` | `random` |
|---|---|---|---|---|
| joblet attempts per dispatch | 0.088 | 0.032 | 19.1 | 0.154 |
| queue attempts per dispatch | 0.006 | 0.003 | 2.66 | 0.039 |
| ratio | 14.3x | 10.3x | 7.2x | 4.0x |
| **over the 11.5x a miss costs** | **1.24** | **0.89** | **0.62** | **0.34** |

**After adjustment for miss cost, joblet idles less than the queue on three of four shapes and more on `independent`.** The last row is derived rather than measured, and most source cells are flagged, so read it to one digit. Idle time does not order the rows: joblet idles 1.24x as long on `independent` (win), 0.89x on `stencil` (loss), 0.62x on `all_to_all` (win), and 0.34x on `random` (win).

### Both machines: misses

- **After adjustment for miss cost, joblet idle time on `stencil` is close to or below the queue on both machines**: [1.08x on the M1](#m1-max-misses) (flagged range 0.71x to 1.66x) and [0.89x on Zen+](#zen-misses).
- **The adjustment matters much more on Zen+**, where a joblet miss is [11.5x cheaper](#zen-misses) than a queue miss, against [1.35x on the M1](#m1-max-misses). The raw counter is nearly direct on the M1, but not on Zen+.
- **The miss rate does not order the rows on either machine.**

## How often the tree writes its root

**Result: on `stencil` and `random`, both machines write the root at nearly the same rate per node -- 0.16 and 0.46 times, within 3% -- despite a 3x difference in locked-write cost.** The cascade rate is a property of the graph shape, not the machine. At 1 thread, the rate is zero. It explains why joblet pays a tax on a shape that drains subtrees, but it does not by itself decide which shape joblet loses.

A build with `-cascade_stats` counts how far each publish and each clear walk per node. An ordinary build omits these counters, and the switch alters every time in this document, so these tables use a dedicated build and report counts only. `joblet_cascade_stats_t` holds four fields:

- **`pub_root` is strictly nested inside `pub_leaf`.** The root write sits inside the branch that the subtree write opens, so their ratio is exact. It measures how often an add that makes a leaf non-empty also finds the whole subtree empty.
- **`clear_root` counts root writes, not subtree empties.** `num_clear_to_root` increments inside `clear_root_work_mask` both when a subtree empties and when a scan clears a stale root bit. Read this column as root writes, which is an upper bound on subtree empties.

**The deferred leaf clear reduces root writes.** When a removal empties the leaf in its own add cache, it skips `clear_work_masks`. Neither the subtree bit nor the root bit clears, so the next add finds both set. The subtree still empties (`pub_leaf` rises rather than falls), but the tree no longer writes the root on each cycle.

**A cascade tax is an absolute cost, while a lead is a difference.** Multiply a shape's root writes by [the cost of a contended write](#what-a-contended-write-costs) to get the tax joblet pays. That tax decides a row where the rival is cheap and disappears where the rival is slow. [work_mask_invariant.md](../details/work_mask_invariant.md) gives the full analysis.

**One thread is the control on the same graph.** A single worker holds the entire frontier in its own subtree, which rarely empties.

### M1 Max: cascades
<!-- machine: benchmark_m1_max.md -->

| shape, 8 threads, weight 0 | publishes reaching the root | clears reaching the root | joblet vs `per_thread` |
|---|---|---|---|
| `independent` | 0.0027 | 0.0040 | +0.39ns, inside the queue's range |
| `all_to_all` | 0.0414 | 0.0832 | -39.50ns |
| `random` | 0.1975 | 0.2666 | -8.80ns |
| `stencil` | 0.0748 | 0.0865 | -5.19ns |

```
# no report.py line: the counters are absent from an ordinary build and the switch that adds them
# perturbs every time in this section, so this table is measured on its own build and read for counts
python3 make.py -build -bench -cascade_stats -config release
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph/threads:(1|4|8)/shape:[0-3]/weight:0/batched:0'
```

The first two columns come from the `-cascade_stats` build. The third column shows ns per node against the per-thread queue from [the shape tables](#m1-max-shapes). **`stencil` writes the root 0.1613 times per node and `random` writes it 0.4641 times.**

| shape | threads | `pub_leaf` | `pub_root` | **`pub_root`/`pub_leaf`** | `clear_leaf` | `clear_root` |
|---|---|---|---|---|---|---|
| `independent` | 1 | 0.0001 | 0.0000 | -- | 0.0000 | 0.0000 |
| `independent` | 4 | 0.0627 | 0.0025 | **3.9%** | 0.0037 | 0.0033 |
| `independent` | 8 | 0.0302 | 0.0027 | **9.0%** | 0.0043 | 0.0040 |
| `stencil` | 1 | 0.0001 | 0.0000 | -- | 0.0000 | 0.0000 |
| `stencil` | 4 | 0.2795 | 0.0652 | **23.3%** | 0.0795 | 0.0685 |
| `stencil` | 8 | 0.2796 | 0.0748 | **26.7%** | 0.0996 | 0.0865 |
| `all_to_all` | 1 | 0.0157 | 0.0000 | -- | 0.0000 | 0.0000 |
| `all_to_all` | 4 | 0.0434 | 0.0189 | 43.4% | 0.0457 | 0.0252 |
| `all_to_all` | 8 | 0.0658 | 0.0414 | 63.0% | 0.1062 | 0.0832 |
| `random` | 1 | 0.0003 | 0.0000 | -- | 0.0002 | 0.0000 |
| `random` | 4 | 0.2379 | 0.1595 | **67.0%** | 0.1948 | 0.1797 |
| `random` | 8 | 0.2875 | 0.1975 | **68.7%** | 0.2747 | 0.2666 |

**When an add makes a leaf non-empty, the whole subtree is also empty 4% to 69% of the time.** The counts match the frontier behavior: `independent` rarely empties a leaf (0.0067 root writes per node), while the coupled shapes do it 24x and 69x as often.

**At 1 thread, three of four shapes read 0.0001 to 0.0003 per node.** `all_to_all` reads 0.0157 because its 64-wide layers drain between layers even with 1 worker.

**`random` writes the root more often than `stencil` (0.4641 against 0.1613), and joblet wins both at 8 threads.** At 1 thread, the rate is 0.0001 per node so the tax is zero; joblet trails on `stencil` by 1.60ns and leads on `random` by 6.86ns. At 8 threads, joblet leads `random` by 7.79ns and stays level on `stencil`, so the shape with 3x as many root writes does not lose ground as threads increase. **The cascade explains the baseline cost, not the difference between shapes.**

**`independent` drops from 176.2us at 4 threads to 97.29us at 8 threads**, while its root writes rise from 0.0058 to 0.0067. At that low rate, root writes do not govern the row.

### Zen+: cascades
<!-- machine: benchmark_zen_plus.md -->

Root mask writes a node, publishes plus clears, weight 0:

| shape | 1 thread | 16 threads | 32 threads |
|---|---|---|---|
| `independent` | 0.0000 | 0.0097 | 0.0218 |
| `stencil` | 0.0000 | 0.1564 | 0.2702 |
| `all_to_all` | 0.0000 | 0.2859 | 2.1450 |
| `random` | 0.0000 | 0.4622 | 0.6517 |

```
# no report.py line: the counters are absent from an ordinary build and the switch that adds them
# perturbs every time in this section, so this table is measured on its own build and read for counts
python3 make.py -build -bench -compare_wc -compare_tbb -cascade_stats -isa v3 -config release -compiler vs2026-clang
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph/threads:(1|16|32)/shape:[0-3]/weight:0/batched:0'
```

Each cell is the mean of two processes. They agree within 1.9% on `stencil` and `random`, and within 5.4% on `all_to_all`. `independent` varies by up to 27%, so read it for order of magnitude only.

**At 1 thread, every shape reads zero** (raw counts are 3e-8 to 6e-7 per node). `all_to_all` reaches zero here too because the deferred clear catches a leaf that empties under the same context that refills it.

| shape | threads | `pub_leaf` | `pub_root` | **`pub_root`/`pub_leaf`** | `clear_leaf` | `clear_root` |
|---|---|---|---|---|---|---|
| `independent` | 1 | 0.0001 | 0.0000 | -- | 0.0000 | 0.0000 |
| `independent` | 16 | 0.0200 | 0.0031 | **15.6%** | 0.0054 | 0.0066 |
| `stencil` | 1 | 0.0001 | 0.0000 | -- | 0.0000 | 0.0000 |
| `stencil` | 16 | 0.2205 | 0.0714 | **32.4%** | 0.0825 | 0.0850 |
| `all_to_all` | 1 | 0.0157 | 0.0000 | 0.0% | 0.0000 | 0.0000 |
| `all_to_all` | 16 | 0.1000 | 0.0772 | 77.3% | 0.1749 | 0.2086 |
| `random` | 1 | 0.0001 | 0.0000 | -- | 0.0000 | 0.0000 |
| `random` | 16 | 0.2619 | 0.1850 | **70.6%** | 0.2187 | 0.2772 |

**The ratio is low on the two sparse shapes and high on the two dense shapes**: 15.6% on `independent`, 32.4% on `stencil`, 70.6% on `random`, and 77.3% on `all_to_all`. `clear_root` exceeds `clear_leaf` in every row for the reason noted above.

**Why joblet loses `stencil` and wins `random` on Zen+.** At 16 threads, with [the first-write cost of each shape](#zen-write-probe), `stencil` pays 0.156 x 32.33 = **5.04ns** of tax and `random` pays 0.462 x 32.46 = **15.0ns**. Yet joblet trails `stencil` by 2.05ns per node and leads `random` by 21.21ns. The per-thread queue runs `random` at 79.86ns per node (with frequent misses and cache fills from neighbor cores) and `stencil` at 17.24ns (with almost none). **joblet loses `stencil` because its subtrees drain there while the queue has no tree to drain.** Both facts are required; either alone predicts the wrong row. The 5.04ns tax over-predicts the 2.05ns deficit, as expected for an upper bound, because the probe measures the first added write without other contention.

**On the empty end of the [occupancy axis](scaling.md#zen-empty-leaf), joblet stays within 2% of the per-thread queue at 16 threads**, while `stencil` trails by 2.05ns. A nearly empty population remains joblet's worst regime on both rows.

### Both machines: cascades

- **The rates agree within 3%**: `stencil` reads [0.1613 on the M1](#m1-max-cascades) and [0.1564 on Zen+](#zen-cascades), and `random` reads 0.4641 and 0.4622 at each machine's core count. The ratio `pub_root`/`pub_leaf` also matches: [26.7% and 68.7%](#m1-max-cascades) against [32.4% and 70.6%](#zen-cascades).
- **The 1-thread rows differ on one cell**: [the M1 reads 0.0157 on `all_to_all`](#m1-max-cascades) while [Zen+ reads zero](#zen-cascades). The graph is deterministic at 1 worker, so the graph does not cause this difference; the cause is not measured.
- **On both machines, the tax sets the cost and the rival decides the lead.** On the M1, the per-thread queue is slower than joblet on `stencil`, so the tax does not flip the row. On Zen+, the queue runs `stencil` cheaply, so the tax decides the row.

## What a contended write costs

**Result: a write to a cache line that every worker reads costs tens of nanoseconds at full width on both machines.** At 1 thread, the first added write is free on the M1 and costs about 6ns on Zen+; subsequent writes cost about 6ns on both machines.

`bm_task_graph_write_probe` adds a swept count of contended writes to each dispatch on a cache line that every worker reads, which matches the root mask access pattern. It runs `stencil` (`shape:1`) and `random` (`shape:3`) at weight 0 and reports `best_ns_per_op`. **The cost grows faster than linearly with write count**, because extra writes raise the cost of each write. **Use the first column gap** for contended rows, even though it still runs high. At 1 thread, there is no contention, so the slope over writes 1 to 4 gives the uncontended price.

### M1 Max: write probe
<!-- machine: benchmark_m1_max.md -->

| | writes 0 | writes 1 | writes 2 | writes 4 | first write costs |
|---|---|---|---|---|---|
| `stencil`, 1 thread | 21.60 | 21.61 | 26.22 | 39.74 | +0.01ns |
| `stencil`, 4 threads | 14.18~[15.47] | 32.23 | 52.15 | 96.41 | +16.76ns to +18.05ns |
| `stencil`, 8 threads | 22.70~[24.09] | 61.69 | 110.1 | 211.0 | +37.60ns to +38.99ns |
| `random`, 1 thread | 31.72 | 31.60 | 32.37 | 40.38 | -0.12ns |
| `random`, 4 threads | 33.44 | 44.91 | 57.28 | 97.55 | +11.47ns |
| `random`, 8 threads | 63.24 | 86.26 | 121.7 | 216.7 | +23.02ns |

```
bench/report.py --filter 'bm_task_graph_write_probe/' --cols writes \
    --metrics best_ns_per_op,traversal_us --rounds 3
```

On `stencil` at 8 threads, each step adds +39.0ns, +48.4ns, and about +50.4ns per write. **At 1 thread, the first write is free and subsequent writes are not**: `stencil` costs **6.04ns per write over writes 1 to 4**, and `random` costs **2.93ns**. The first write hides in idle pipeline slots that a dispatch already has. An uncontended write here is within 12% of the 6.89ns that [the scratch program](../benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough) measures for a repeated write to one word.

**At 0.1613 root writes per node on `stencil`, the cascade tax is about 6.3ns at 8 threads.**

### Zen+: write probe
<!-- machine: benchmark_zen_plus.md -->

| | writes 0 | writes 1 | writes 2 | writes 4 | first write costs |
|---|---|---|---|---|---|
| `stencil`, 1 thread | 33.55~[35.91] | 41.39 | 48.71 | 60.76 | +7.84ns |
| `stencil`, 16 threads | 19.31 | 51.64 | 59.12 | 88.50 | +32.33ns |
| `stencil`, 32 threads | 19.12 | 43.64 | 52.12 | 79.28 | +24.52ns |
| `random`, 1 thread | 42.85~[47.17] | 48.64 | 54.53 | 68.44 | +5.79ns |
| `random`, 16 threads | 59.35 | 91.81 | 95.90 | 121.2 | +32.46ns |
| `random`, 32 threads | 50.92 | 69.94 | 73.72 | 95.76 | +19.02ns |

```
bench/report.py --filter 'bm_task_graph_write_probe/' --cols writes --metrics best_ns_per_op,traversal_us --rounds 3
```

**The 1-thread column gives a third, looser measurement of an atomic on Zen+.** The probe issues an uncontended `fetch_or` that costs 7.84ns on `stencil` and 5.79ns on `random` (earlier runs read 3.9ns to 9.1ns). These values bracket [the 6.37ns `bm_wc_set` fit](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document) and [the 6.25ns priority row](priorities.md#zen-at-rest). Use those two measurements as the primary price and this probe as a consistency check.

### Both machines: write probe

- **The machines differ on the first write, not on the instruction cost.** At 1 thread, the [first added write is free on the M1](#m1-max-write-probe) and subsequent writes cost about 6ns, while [the first write costs 5.79ns to 7.84ns on Zen+](#zen-write-probe). An M1 dispatch hides one write; a Zen+ dispatch does not. On a repeated write to one word, both machines agree within 5%.
- **A contended write costs tens of nanoseconds on both machines**: [+38ns to +39ns at 8 threads on the M1](#m1-max-write-probe) and [+32ns at 16 threads on Zen+](#zen-write-probe) on `stencil`.

## What the CPU counters say

**Result: on the M1, joblet uses 23% fewer cycles per node on `stencil` than the per-thread queue, with 11% fewer instructions and about 40% fewer L1D misses.** The Zen+ tables come from AMD uProf before the free-entry cache. They document the 1-thread deficit that the cache removed.

### M1 Max: counters
<!-- machine: benchmark_m1_max.md -->

`bm_counters_graph_shape` and its per-thread queue control run the same traversal with CPU counters enabled around it. These rows require root privileges, so `bench/regen.py` cannot run them; they were measured manually on 2026-10-12 on `697acd6`. **Each cell is the median over three processes**, where each process reports the median of five repetitions. Per node at 8 threads on `stencil`, joblet relative to the queue:

| `stencil`, 8 threads, per node | joblet / queue |
|---|---|
| `CORE_ACTIVE_CYCLE` | **0.77x** |
| `INST_ALL` | 0.89x |
| `L1D_CACHE_MISS_LD` / `_NONSPEC` | 0.60x / 0.78x |
| `L1D_CACHE_MISS_ST` / `_NONSPEC` | 0.58x / 0.78x |
| IPC, joblet against the queue | 0.31 against 0.28 |

```
# no report.py line: these rows need root, so regen.py cannot run them
python3 make.py -build -bench -counters -compare_tbb -config release
for process in 1 2 3; do sudo ./build/bin/joblet_bench '--benchmark_filter=bm_counters(_tbb_q)?_graph_shape/' --benchmark_out=counters_$process.json; done
```

Take the median of the three `_median` rows for each cell. **Use three processes instead of one**, because each process stays in one state for its full lifetime and one process in six enters an outlier state. A miss inflates `CORE_ACTIVE_CYCLE` and `INST_ALL` without moving wall time (`r = -0.06` across twenty runs), while the cycle ratio stays stable.

**The cycle ratio against the queue is highest on `independent`**: 1.26x at 1 thread, 0.96x at 4 threads, and 0.98x at 8 threads. `stencil` reads 1.06x, 0.71x, and 0.77x; `random` reads 0.77x to 0.88x; and `all_to_all` reads 0.96x to 0.99x. This matches the 1-thread time order: the loosest shape carries the largest cycle ratio. [work_mask_invariant.md](../details/work_mask_invariant.md) holds the full table.

**Ruled out as causes of the old `stencil` gap**: idle time ([close to the queue after adjustment](#m1-max-misses)), cascade rate ([sets baseline cost, not the gap](#m1-max-cascades)), contended `cas` and memory-order barriers (the `contention` event set reads zero for both because the descent issues no `cas`; see [work_mask_invariant.md](../details/work_mask_invariant.md)), and [visit order](#what-order-the-arms-visit-a-graph-in). Only the count of locked operations per round trip remained, and the free-entry cache removed two of them.

### Zen+: counters
<!-- machine: benchmark_zen_plus.md -->

**The pre-free-entry-cache AMD uProf tables that diagnosed the old 1-thread `stencil` retire-token stall gap are archived in [zen_stencil_counters.md](../graveyard/zen_stencil_counters.md).** The free-entry cache removed two locked operations per round trip and closed that gap.

### Both machines: counters

- **Both machines showed that the old deficit came from two to three extra locked operations per node.** The free-entry cache removed about two of them. The [M1](#m1-max-counters) now uses 23% fewer cycles than the queue, and the [Zen+ tables](#zen-counters) record the prior state.
- **The two machines differ in locked-operation cost, but they agree on how many locked operations joblet issues.**

## What order the arms visit a graph in

**Result: at 1 thread, both arms traverse each shape within 1.5 percentage points of each other on both machines, so visit order does not explain the gap.** At full width, visit orders diverge, but not in a direction that tracks which arm wins.

`same_layer_pct` is the percentage of consecutive dispatches on one thread that stay in the same layer. `next_layer_pct` is the percentage that move one layer deeper, and `mean_layer_stride` is the mean distance when a thread does neither. Each cell shows `same_layer_pct` / `mean_layer_stride` for shapes `shape:0` to `shape:3`, with `per_thread_queue_t` as the queue arm. The command uses `--rounds 1` because a minimum over rounds of a percentage is not a valid share. **A value of 99.22 with a stride of 0.008 is an exact breadth-first layer sweep**: 127 of every 128 steps stay inside a 128-wide layer. This test checks whether joblet's allocation hint, which reuses the entry a removal just released, makes a descent walk depth-first.

### M1 Max: visit order
<!-- machine: benchmark_m1_max.md -->

| | joblet, 1 thread | queue, 1 thread | joblet, 8 threads | queue, 8 threads |
|---|---|---|---|---|
| `independent` | 99.22 / 0.0078 | 99.22 / 0.0078 | 85.69 / 0.1763 | 91.58 / 0.1164 |
| `all_to_all` | 98.44 / 0.0156 | 98.44 / 0.0156 | 87.52 / 0.1248 | 87.52 / 0.1248 |
| `random` | 99.22 / 0.0078 | 99.22 / 0.0078 | 42.91 / 0.7016 | 36.70 / 0.7828 |
| `stencil` | 99.22 / 0.0078 | 99.22 / 0.0078 | 49.01 / 1.12 | 50.28 / 0.9179 |

```
bench/report.py --filter graph_visit_order --cols threads \
    --metrics same_layer_pct,next_layer_pct,mean_layer_stride --rounds 1
```

**At 1 thread, joblet matches the queue exactly**: 99.22% on three shapes and 98.44% on `all_to_all`. The allocation hint does not cause depth-first traversal. At 8 threads, joblet stays in the same layer on 49.01% of `stencil` steps against 50.28% for the queue, with a 22% longer stride. Both arms read 87.52% on `all_to_all`. On `random`, joblet is 6 points higher; on `independent`, joblet is 6 points lower.

### Zen+: visit order
<!-- machine: benchmark_zen_plus.md -->

| | joblet, 1 thread | queue, 1 thread | joblet, 16 threads | queue, 16 threads | joblet, 32 threads | queue, 32 threads |
|---|---|---|---|---|---|---|
| `independent` | 99.22 / 0.0078 | 99.22 / 0.0078 | 75.66 / 0.3382 | 83.48 / 0.2465 | 56.66 / 0.5923 | 72.58 / 0.3521 |
| `stencil` | 99.22 / 0.0078 | 99.22 / 0.0078 | 55.21 / 0.8156 | 50.55 / 0.8911 | 54.10 / 0.7722 | 24.09 / 2.68 |
| `all_to_all` | 98.44 / 0.0156 | 98.44 / 0.0156 | 75.04 / 0.2496 | 75.05 / 0.2496 | 51.39 / 0.4992 | 53.18 / 0.4989 |
| `random` | 99.22 / 0.0078 | 99.22 / 0.0078 | 45.59 / 0.6516 | 37.62 / 0.7563 | 43.54 / 0.6401 | 32.61 / 0.8124 |

```
bench/report.py --filter graph_visit_order --cols threads --metrics same_layer_pct,next_layer_pct,mean_layer_stride --rounds 1
```

**On `stencil`, joblet stays in the same layer more often than the queue**: 55.21% against 50.55% at 16 threads (with a 9% shorter stride) and 54.10% against 24.09% at 32 threads. On `independent`, joblet is less layer-local (75.66% against 83.48%) and wins the row. On `random`, joblet is about 8 points higher and also wins. **Layer locality does not track performance**: joblet is more layer-local on the one shape it loses at 16 threads and less layer-local on a shape it wins.

### Both machines: visit order

- **At 1 thread, both arms match to the digit on both machines** ([M1](#m1-max-visit-order) and [Zen+](#zen-visit-order)): 99.22% on three shapes and 98.44% on `all_to_all`.
- **At full width, the `stencil` difference has opposite signs**: joblet is [less layer-local on the M1](#m1-max-visit-order) and [more layer-local on Zen+](#zen-visit-order). Visit order does not cause a `stencil` loss on either machine.
