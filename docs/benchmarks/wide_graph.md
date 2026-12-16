# Benchmarks: wide graphs and overflow

This document measures task graphs whose ready frontier exceeds one subtree (8192 wide by 4 deep), testing subtree sharing, spill lists, and eviction under concurrent load. Each machine has one subsection, and one final subsection compares conclusions from both machines.

[benchmark.md](../benchmark.md) explains how to read a cell and [population rows](../benchmark.md#population-rows-and-why-their-own-time-is-not-a-result). The platform documents describe [the M1 Max](../benchmark_m1_max.md#the-machine) and [Zen+](../benchmark_zen_plus.md#the-machine). **Do not compare a number in one machine's subsection with a number in the other's.**

## When the graph is wider than the tree

**Result: at 8192 ready nodes (64x the width of the shape tables), joblet leads the per-thread queue on both machines: by 1.37x on the M1 and 1.24x on Zen+.** A tree too small for the frontier spills, and a spill costs 2.1x to 7.1x. A mixed priority draw adds another 3.2x or more because a dependency graph turns a priority delay into a longer critical path.

Every row in earlier sections fits its frontier inside the tree, so none of them exercises the spill list under concurrent load. `bm_task_graph_overflow` runs the `wide` shape (`stencil` edges at width 8192 and depth 4, still 32769 nodes) on a tree sized by `subtrees` instead of thread count. `tree_t tree(num_subtrees)` provides `4096 * num_subtrees` entries. **Every point with `subtrees` below `threads` shares subtrees**, because contexts wrap around `num_subtrees`. Thus `subtrees:threads` is the fast-path control (one worker per subtree), `subtrees:threads/2` puts two workers on each subtree without overflow, and `subtrees:1` overflows (4096 entries against a frontier of 8192) with all workers on one subtree so multiple producers contend on one spill claim. See the spill claim item in `TODO.md`.

**These rows do not call `check_fast_path`.** That check tests `num_spilled_joblets != 0`, which drops back to zero as a traversal finishes. **The visit-count check replaces it**, and it proves that each node dispatches exactly once under concurrent overflow so the FIFO spill drain strands no nodes.

**Overflow also tests eviction.** When an add finds its subtree full, it scans that subtree for lower-priority work, evicts one entry to the spill list, and takes its slot. If no lower-priority entry exists, it spills the new entry. A wide layer provides the full subtree, and `k_priority_mixes` assigns node priorities. Mix 0 (`uniform`) sets all nodes to `normal` as a pure spill control; mixes 1 and 2 include a `low` tail that overflow can evict. **`evicted_per_node` is the only column that separates eviction from a direct spill.** It comes from `num_evictions` in `joblet_tree_stats_t`, a cumulative total enabled only by `-eviction_stats`. `resident_low_pct` measures priority drain enrichment rather than eviction, and its values vary from 0% to 99.68% across comparable cells, so it is omitted. Thread 0 samples it every `k_stats_sample_interval` dispatches because a poll loop would keep every leaf line in Shared state.

Each cell shows `traversal_us` / `best_ns_per_op` / `max_spilled` / `spill_pct` / `thread_cv` at weight 0, with **one table per priority mix**. The `subtrees` columns differ by thread count (`threads`, `threads / 2`, and `1`). **A queue is unbounded and never spills or evicts.** `bm_tbb_q_graph_overflow` accepts `subtrees` only to align filters; it ignores the parameter, repeats the same run across columns, and prints `-` for `max_spilled` and `spill_pct`. **The `mixed` and `spread` tables are where `per_priority_queue_t` is a real comparison arm rather than a control**, because it draws from the same priority mix as the tree.

**The width sweep tests cascade rate, not drain depth.** At width 8192, each subtree holds 512 to 1024 ready nodes instead of 8 to 16, so subtrees do not empty every few operations. **`subtrees:1` proves that a low cascade rate alone is not enough**: with one subtree, the single root bit stays set and cascades drop to zero, yet `subtrees:1` is joblet's slowest cell because the spill list becomes the bottleneck. **Cache size explains the queue side**: a 128-wide frontier takes about 16KB and fits in L1 cache, whereas an 8192-wide frontier takes about 1MB.

**`masked` loses the most on this row.** It leads `per_priority` on `uniform` but trails it on `mixed` and `spread`. Because `wide` is four layers deep, queues empty and refill constantly and rarely have three empty levels to skip. The index saves no scans and still pays for every state change; see [A mixed workload anti scales](priorities.md#a-mixed-workload-anti-scales).

### M1 Max: wide graph
<!-- machine: benchmark_m1_max.md -->

**`uniform`, every slot `normal`** (`mix:0`), the control:

| | subtrees 1, 4 or 8 workers each | subtrees 2, 2 workers each | subtrees 4, 1 or 2 workers each | subtrees 8, 1 worker each |
|---|---|---|---|---|
| joblet, threads 4 | 1126~[1218] / 34.35~[37.17] / 3876 / 11.83 / 0.0050~[0.0118] | 430.0~[480.1] / 13.12~[14.65] / 0 / 0 / 0.0084~[0.0224] | 366.5 / 11.18 / 0 / 0 / 0.0256~[0.0311] | - |
| joblet, threads 8 | 1351~[1574] / 41.23~[48.03] / 3655 / 11.15 / 0.0199~[0.0438] | - | 758.4~[821.2] / 23.14~[25.06] / 0 / 0 / 0.0266~[0.0619] | 652.6 / 19.91 / 0 / 0 / 0.0238~[0.0487] |
| tbb queue shared, threads 4 | 2875 / 87.75 / - / - / 0.0052~[0.0110] | 2850 / 86.98 / - / - / 0.0039~[0.0122] | 2880 / 87.88 / - / - / 0.0096~[0.0131] | - |
| tbb queue shared, threads 8 | 8957 / 273.3 / - / - / 0.0065~[0.0100] | - | 8744 / 266.9 / - / - / 0.0046~[0.0095] | 8924 / 272.3 / - / - / 0.0052~[0.0067] |
| tbb queue per_thread, threads 4 | 771.0~[847.3] / 23.53~[25.86] / - / - / 0.0240~[0.0584] | 774.4 / 23.63 / - / - / 0.0323~[0.0586] | 696.0~[803.0] / 21.24~[24.50] / - / - / 0.0355~[0.0555] | - |
| tbb queue per_thread, threads 8 | 819.0~[989.9] / 24.99~[30.21] / - / - / 0.0271~[0.0445] | - | 877.8~[1049] / 26.79~[32.02] / - / - / 0.0179~[0.0529] | 895.8 / 27.34 / - / - / 0.0367~[0.0504] |
| tbb queue per_priority, threads 4 | 987.7~[1057] / 30.14~[32.25] / - / - / 0.0257 | 1016~[1105] / 31.00~[33.72] / - / - / 0.0284~[0.0313] | 923.5~[983.9] / 28.18~[30.02] / - / - / 0.0105~[0.0558] | - |
| tbb queue per_priority, threads 8 | 977.0~[1206] / 29.81~[36.81] / - / - / 0.0272~[0.0422] | - | 971.4~[1091] / 29.64~[33.30] / - / - / 0.0126~[0.0298] | 961.7~[1041] / 29.35~[31.76] / - / - / 0.0224~[0.0371] |
| tbb queue masked, threads 4 | 868.1~[971.1] / 26.49~[29.63] / - / - / 0.0471~[0.0718] | 863.8~[1013] / 26.36~[30.92] / - / - / 0.0393~[0.0675] | 891.3~[969.0] / 27.20~[29.57] / - / - / 0.0317~[0.0517] | - |
| tbb queue masked, threads 8 | 1033 / 31.53 / - / - / 0.0326~[0.0420] | - | 1031~[1098] / 31.45~[33.51] / - / - / 0.0433~[0.0469] | 998.9 / 30.48 / - / - / 0.0291~[0.0488] |

```
bench/report.py --filter 'bm_(task_graph_overflow|tbb_q_graph_overflow)/.*mix:0/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

`subtrees:8` at 8 workers is [the `stencil` row](task_graph.md#m1-max-shapes) with a frontier 64x wider (`traversal_us`, one worker per subtree):

| | joblet | tbb queue, per_thread | |
|---|---:|---:|---|
| `stencil`, 128 wide, threads 4 | **481.8** | 727.8 | joblet 1.51x ahead |
| `stencil`, 128 wide, threads 8 | **748.8** | 750.0~[898.5] | joblet 1.00x to 1.20x ahead |
| `wide`, 8192 wide, threads 4 | **366.5** | 696.0~[803.0] | joblet 1.90x to 2.19x ahead |
| `wide`, 8192 wide, threads 8 | **652.6** | 895.8 | joblet 1.37x ahead |

*No command of its own: these cells come from [the `stencil` table](task_graph.md#m1-max-shapes) and the `uniform` table above.*

joblet wins at both widths; on the best round at 8 threads, its lead grows from 1.00x narrow to 1.37x wide. Per node, joblet drops from 22.85ns to **19.91ns** (-13%), while the queue rises from 22.89~[27.42]ns to **27.34ns** (+19% on the best rounds). On the M1, the wider frontier helps joblet and slows the queue's best round.

| | `pub_leaf` | `pub_root` | ratio | `clear_root` | **root writes a node** |
|---|---:|---:|---|---:|---:|
| `stencil`, 128 wide, threads 8 | 0.2796 | 0.0748 | 26.7% | 0.0865 | **0.1613** |
| `wide`, `subtrees:8`, threads 8 | 0.0577 | 0.0416 | 72.1% | 0.0461 | **0.0877** |
| `wide`, `subtrees:4`, threads 8 | 0.0355 | 0.0132 | 37.3% | 0.0205 | 0.0337 |
| `wide`, `subtrees:1`, threads 8 | 0.0088 | 0.0001 | 0.7% | 0.0004 | **0.0004** |

```
# no report.py line, for the reason the shape section's own cascade table gives
python3 make.py -build -bench -cascade_stats -config release
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph_overflow/.*mix:0/.*manual_time$'
```

**The cascade tax drops 1.84x with width**, from 0.1613 to 0.0877 root writes per node, even though the whole subtree is empty on 72.1% of leaf refills against 26.7% on `stencil`. The narrow frontier returns repeatedly to its cached leaf, where deferred clear applies, whereas the wide frontier does not. `subtrees:1` has almost no cascades (0.0004) yet is joblet's slowest cell at 1351~[1574]us at 8 threads.

**`mixed`, 1 realtime / 2 high / 8 normal / 5 low** (`mix:1`):

| | subtrees 1, 4 or 8 workers each | subtrees 2, 2 workers each | subtrees 4, 1 or 2 workers each | subtrees 8, 1 worker each |
|---|---|---|---|---|
| joblet, threads 4 | 2594 / 79.15 / 3735 / 11.40 / 0.0027~[0.0111] | 1481 / 45.20 / 0 / 0 / 0.0112~[0.0143] | 858.6 / 26.20 / 0 / 0 / 0.0036~[0.0175] | - |
| joblet, threads 8 | 5512 / 168.2 / 3463 / 10.57 / 0.0048~[0.0108] | - | 2424~[2740] / 73.97~[83.61] / 0 / 0 / 0.0734~[0.1026] | 2016 / 61.53 / 0 / 0 / 0.0213~[0.0485] |
| tbb queue shared, threads 4 | 2866 / 87.46 / - / - / 0.0048~[0.0073] | 2866 / 87.47 / - / - / 0.0057~[0.0119] | 2860 / 87.28 / - / - / 0.0035~[0.0108] | - |
| tbb queue shared, threads 8 | 8919 / 272.2 / - / - / 0.0045~[0.0058] | - | 8703 / 265.6 / - / - / 0.0038~[0.0095] | 8752 / 267.1 / - / - / 0.0068~[0.0133] |
| tbb queue per_thread, threads 4 | 744.1~[827.3] / 22.71~[25.25] / - / - / 0.0096~[0.0251] | 732.8~[772.8] / 22.36~[23.58] / - / - / 0.0116~[0.0302] | 734.8~[893.6] / 22.42~[27.27] / - / - / 0.0140~[0.0357] | - |
| tbb queue per_thread, threads 8 | 845.2~[956.4] / 25.79~[29.19] / - / - / 0.0218~[0.0404] | - | 829.2~[932.7] / 25.30~[28.46] / - / - / 0.0393~[0.0466] | 891.4~[950.5] / 27.20~[29.00] / - / - / 0.0230~[0.0849] |
| tbb queue per_priority, threads 4 | 1252 / 38.21 / - / - / 0.0153~[0.0399] | 1259 / 38.41 / - / - / 0.0183~[0.0235] | 1264 / 38.57 / - / - / 0.0185~[0.0213] | - |
| tbb queue per_priority, threads 8 | 2479 / 75.65 / - / - / 0.0203~[0.0280] | - | 2409~[2611] / 73.51~[79.69] / - / - / 0.0150~[0.0310] | 2456~[2585] / 74.95~[78.87] / - / - / 0.0200~[0.0245] |
| tbb queue masked, threads 4 | 1441 / 43.97 / - / - / 0.0405~[0.0806] | 1448 / 44.18 / - / - / 0.0452~[0.0841] | 1445 / 44.10 / - / - / 0.0411~[0.0467] | - |
| tbb queue masked, threads 8 | 3441 / 105.0 / - / - / 0.0357~[0.0424] | - | 3331~[3602] / 101.7~[109.9] / - / - / 0.0444~[0.0572] | 3476 / 106.1 / - / - / 0.0346~[0.0425] |

```
bench/report.py --filter 'bm_(task_graph_overflow|tbb_q_graph_overflow)/.*mix:1/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**`spread`, four equal quarters** (`mix:2`):

| | subtrees 1, 4 or 8 workers each | subtrees 2, 2 workers each | subtrees 4, 1 or 2 workers each | subtrees 8, 1 worker each |
|---|---|---|---|---|
| joblet, threads 4 | 2836~[3018] / 86.55~[92.11] / 3794 / 11.58 / 0.0050~[0.0116] | 1497 / 45.67 / 0 / 0 / 0.0099~[0.0345] | 969.1 / 29.57 / 0 / 0 / 0.0216~[0.0574] | - |
| joblet, threads 8 | 6054 / 184.8 / 3478~[3731] / 10.61~[11.39] / 0.0090~[0.0143] | - | 2544~[2839] / 77.62~[86.64] / 0 / 0 / 0.0299~[0.0586] | 2305 / 70.33 / 0 / 0 / 0.0376~[0.0518] |
| tbb queue shared, threads 4 | 2871 / 87.60 / - / - / 0.0030~[0.0045] | 2882 / 87.96 / - / - / 0.0047~[0.0084] | 2855 / 87.13 / - / - / 0.0058~[0.0098] | - |
| tbb queue shared, threads 8 | 8913 / 272.0 / - / - / 0.0068~[0.0092] | - | 8969 / 273.7 / - / - / 0.0067~[0.0102] | 8759 / 267.3 / - / - / 0.0064~[0.0090] |
| tbb queue per_thread, threads 4 | 724.3~[939.5] / 22.10~[28.67] / - / - / 0.0332~[0.0450] | 655.2~[749.4] / 20.00~[22.87] / - / - / 0.0130~[0.0328] | 721.8~[933.2] / 22.03~[28.48] / - / - / 0.0221~[0.0546] | - |
| tbb queue per_thread, threads 8 | 872.4~[950.3] / 26.62~[29.00] / - / - / 0.0225~[0.0461] | - | 851.7~[916.2] / 25.99~[27.96] / - / - / 0.0301~[0.0437] | 944.4 / 28.82 / - / - / 0.0293~[0.0609] |
| tbb queue per_priority, threads 4 | 1240 / 37.85 / - / - / 0.0436~[0.0666] | 1250 / 38.16 / - / - / 0.0509~[0.0627] | 1233 / 37.63 / - / - / 0.0471~[0.0588] | - |
| tbb queue per_priority, threads 8 | 2572 / 78.50 / - / - / 0.0406~[0.0472] | - | 2573 / 78.53 / - / - / 0.0375~[0.0533] | 2508~[2677] / 76.53~[81.68] / - / - / 0.0414~[0.0499] |
| tbb queue masked, threads 4 | 1595 / 48.67 / - / - / 0.0744~[0.0925] | 1619 / 49.39 / - / - / 0.0776~[0.0956] | 1594 / 48.65 / - / - / 0.0579~[0.0727] | - |
| tbb queue masked, threads 8 | 3479 / 106.2 / - / - / 0.0451~[0.0547] | - | 3532 / 107.8 / - / - / 0.0376~[0.0517] | 3541 / 108.1 / - / - / 0.0344~[0.0452] |

```
bench/report.py --filter 'bm_(task_graph_overflow|tbb_q_graph_overflow)/.*mix:2/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**Only the 1-subtree column spills, and by nearly the same amount for every mix**: 3463 to 3876 joblets, or 10.6% to 11.8% of the graph. The overflow threshold sits between 1 and 2 subtrees.

**Overflow costs 2.1x to 2.7x.** At 8 threads, 1 subtree is slower than 8 subtrees on every mix: `uniform` rises from 652.6us to 1351~[1574]us, `mixed` from 2016us to 5512us, and `spread` from 2305us to 6054us. **The middle column isolates the cost of shared subtrees**: on `uniform` at 4 threads, time goes from 366.5us (1 worker per subtree) to 430.0~[480.1]us (2 workers per subtree, 0 spills) to 1126~[1218]us (1 subtree, overflow). Two workers per subtree alone cost 1.17x to 1.31x, and the overflow column adds 2.5x to 2.6x on top, which bounds the spill list cost.

**A mixed priority draw adds 3.5x to 4.1x more cost**: 5512us against 1351~[1574]us at 1 subtree and 8 threads on the same graph. `low` nodes wait behind higher-priority work, which delays their successors.

**joblet leads `per_priority` on the mixed draws**: 2016us against 2456~[2585]us on `mixed`, and 2305us against 2508~[2677]us on `spread` at one subtree per worker. **`masked` matches `per_priority` on `uniform`** (998.9us against 961.7~[1041]us) and trails it by 1.4x on `mixed` and `spread` (3476us and 3541us against 2456us and 2508us).

**Eviction rate under overflow** (`evicted_per_node` / `spill_pct`, one run of a dedicated build):

| | subtrees 1 | subtrees 2 | subtrees 4 | subtrees 8 |
|---|---|---|---|---|
| `uniform`, threads 4 | 0 / 12.02 | 0 / 0 | 0 / 0 | - |
| `uniform`, threads 8 | 0 / 11.50 | - | 0 / 0 | 0 / 0 |
| `mixed`, threads 4 | 0.0563 / 11.58 | 9.1e-7 / 0 | 0 / 0 | - |
| `mixed`, threads 8 | 0.0541 / 11.00 | - | 0 / 0 | 0 / 0 |
| `spread`, threads 4 | 0.1163 / 11.87 | 3.9e-7 / 0 | 0 / 0 | - |
| `spread`, threads 8 | 0.0752 / 11.25 | - | 0 / 0 | 0 / 0 |

```
# no report.py line: the count is absent from an ordinary build and the switch that adds it puts an
# atomic on the eviction path, so this table is measured on its own build and read for counts
python3 make.py -build -bench -eviction_stats -config release
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph_overflow/'
```

**Overflow evicts entries only in the 1-subtree column with a mixed draw.** `mixed` evicts 0.0541 to 0.0563 times per node, and `spread` evicts 0.0752 to 0.1163 times per node (one add in 9 to 18). `uniform` reads 0 everywhere because no node sits below `normal`. Two subtrees at 4 threads also show tiny eviction counts (9.1e-7 and 3.9e-7 per node, a few adds in the full run), while `spill_pct` reads 0 because thread 0 misses such brief overflows when it samples. Thus the tables above measure eviction almost exclusively in the overflow column.

**`independent`, `uniform` (`mix:0`, `shape:0`), 8192 wide and 4 deep:**

| | subtrees 1, 4 or 8 workers each | subtrees 2, 2 workers each | subtrees 4, 1 or 2 workers each | subtrees 8, 1 worker each |
|---|---|---|---|---|
| joblet mix:0 shape:0 threads:4 | 2118 / 64.63 / 4096 / 12.50 / 0.0099~[0.0184] | 334.4 / 10.20 / 47.00~[66.00] / 0.1434~[0.2014] / 0.0194~[0.0277] | 302.5 / 9.23 / 0 / 0 / 0.0093~[0.0197] | - |
| joblet mix:0 shape:0 threads:8 | 3177 / 96.94 / 4095 / 12.50 / 0.0238~[0.0336] | - | 401.0~[427.5] / 12.24~[13.05] / 0 / 0 / 0.0747~[0.0934] | 419.0 / 12.79 / 0 / 0 / 0.0061~[0.0105] |
| tbb queue mix:0 queues:shared shape:0 threads:4 | 2975 / 90.78 / - / - / 0.0064~[0.0189] | 2922~[3089] / 89.16~[94.27] / - / - / 0.0037~[0.0115] | 2888~[3071] / 88.12~[93.73] / - / - / 0.0036~[0.0068] | - |
| tbb queue mix:0 queues:shared shape:0 threads:8 | 9937 / 303.2 / - / - / 0.0051~[0.0127] | - | 9957 / 303.9 / - / - / 0.0042~[0.0131] | 9504~[10265] / 290.0~[313.3] / - / - / 0.0059~[0.0140] |
| tbb queue mix:0 queues:per_thread shape:0 threads:4 | 328.3 / 10.02 / - / - / 0.0023~[0.0060] | 328.1~[357.2] / 10.01~[10.90] / - / - / 0.0034~[0.0062] | 336.9~[360.2] / 10.28~[10.99] / - / - / 0.0024~[0.0061] | - |
| tbb queue mix:0 queues:per_thread shape:0 threads:8 | 439.8 / 13.42 / - / - / 0.0095~[0.0107] | - | 442.5 / 13.50 / - / - / 0.0100~[0.0157] | 441.8 / 13.48 / - / - / 0.0103~[0.0154] |
| tbb queue mix:0 queues:per_priority shape:0 threads:4 | 517.3~[556.2] / 15.79~[16.97] / - / - / 0.0008~[0.0059] | 497.5~[564.7] / 15.18~[17.23] / - / - / 0.0013~[0.0068] | 542.6 / 16.56 / - / - / 0.0025~[0.0058] | - |
| tbb queue mix:0 queues:per_priority shape:0 threads:8 | 593.0 / 18.10 / - / - / 0.0027~[0.0041] | - | 593.2 / 18.10 / - / - / 0.0033~[0.0050] | 592.9 / 18.09 / - / - / 0.0033~[0.0050] |
| tbb queue mix:0 queues:masked shape:0 threads:4 | 480.2 / 14.65 / - / - / 0.0029~[0.0034] | 489.7 / 14.94 / - / - / 0.0042~[0.0056] | 480.2~[524.5] / 14.65~[16.01] / - / - / 0.0020~[0.0045] | - |
| tbb queue mix:0 queues:masked shape:0 threads:8 | 498.6 / 15.22 / - / - / 0.0022~[0.0042] | - | 498.0 / 15.20 / - / - / 0.0030~[0.0042] | 499.4 / 15.24 / - / - / 0.0034~[0.0044] |

```
bench/report.py --filter 'bm_(task_graph_wide|tbb_q_graph_wide)/.*mix:0/shape:0/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**`all_to_all`, `uniform` (`mix:0`, `shape:2`), 512 wide and 64 deep:**

| | subtrees 1, 4 or 8 workers each | subtrees 2, 2 workers each | subtrees 4, 1 or 2 workers each | subtrees 8, 1 worker each |
|---|---|---|---|---|
| joblet mix:0 shape:2 threads:4 | 246521~[267697] / 7523~[8169] / 0 / 0 / 0.0022~[0.0169] | 204579~[240151] / 6243~[7329] / 0 / 0 / 0.0041~[0.0088] | 209419~[286608] / 6391~[8746] / 0 / 0 / 0.0053~[0.0082] | - |
| joblet mix:0 shape:2 threads:8 | 198617 / 6061 / 0 / 0 / 0.0086~[0.0117] | - | 198504~[209916] / 6058~[6406] / 0 / 0 / 0.0111~[0.0191] | 208406 / 6360 / 0 / 0 / 0.0084~[0.0109] |
| tbb queue mix:0 queues:shared shape:2 threads:4 | 228650~[252353] / 6978~[7701] / - / - / 0.0014~[0.0175] | 246891~[266458] / 7534~[8131] / - / - / 0.0048~[0.0076] | 238230~[257454] / 7270~[7857] / - / - / 0.0053~[0.0081] | - |
| tbb queue mix:0 queues:shared shape:2 threads:8 | 215211 / 6568 / - / - / 0.0084~[0.0181] | - | 201078~[221374] / 6136~[6756] / - / - / 0.0098~[0.0114] | 214384 / 6542 / - / - / 0.0101~[0.0131] |
| tbb queue mix:0 queues:per_thread shape:2 threads:4 | 241528~[286348] / 7371~[8738] / - / - / 0.0055~[0.0116] | 221450~[248831] / 6758~[7593] / - / - / 0.0048~[0.0070] | 246260~[265130] / 7515~[8091] / - / - / 0.0082~[0.0151] | - |
| tbb queue mix:0 queues:per_thread shape:2 threads:8 | 206379~[219100] / 6298~[6686] / - / - / 0.0129~[0.0153] | - | 211894 / 6466 / - / - / 0.0064~[0.0094] | 212878 / 6496 / - / - / 0.0060~[0.0172] |
| tbb queue mix:0 queues:per_priority shape:2 threads:4 | 193299~[258144] / 5899~[7878] / - / - / 0.0034~[0.0124] | 230983~[251577] / 7049~[7677] / - / - / 0.0066~[0.0107] | 200217~[229571] / 6110~[7006] / - / - / 0.0040~[0.0091] | - |
| tbb queue mix:0 queues:per_priority shape:2 threads:8 | 176310 / 5380 / - / - / 0.0084~[0.0144] | - | 183260 / 5592 / - / - / 0.0079~[0.0143] | 155196~[189347] / 4736~[5778] / - / - / 0.0070~[0.0098] |
| tbb queue mix:0 queues:masked shape:2 threads:4 | 215089~[251341] / 6564~[7670] / - / - / 0.0063~[0.0070] | 197826~[246257] / 6037~[7515] / - / - / 0.0014~[0.0056] | 222808~[269359] / 6799~[8220] / - / - / 0.0057~[0.0067] | - |
| tbb queue mix:0 queues:masked shape:2 threads:8 | 194706~[206089] / 5942~[6289] / - / - / 0.0092~[0.0190] | - | 185962~[197602] / 5675~[6030] / - / - / 0.0060~[0.0090] | 191915~[208038] / 5857~[6349] / - / - / 0.0083~[0.0106] |

```
bench/report.py --filter 'bm_(task_graph_wide|tbb_q_graph_wide)/.*mix:0/shape:2/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**`random`, `uniform` (`mix:0`, `shape:3`), 8192 wide and 4 deep:**

| | subtrees 1, 4 or 8 workers each | subtrees 2, 2 workers each | subtrees 4, 1 or 2 workers each | subtrees 8, 1 worker each |
|---|---|---|---|---|
| joblet mix:0 shape:3 threads:4 | 1196~[1300] / 36.49~[39.68] / 3835 / 11.70 / 0.0048~[0.0297] | 628.5~[663.5] / 19.18~[20.25] / 0 / 0 / 0.0193~[0.0296] | 466.1 / 14.22 / 0 / 0 / 0.0120~[0.0301] | - |
| joblet mix:0 shape:3 threads:8 | 2577~[2900] / 78.65~[88.49] / 3770 / 11.50 / 0.0154~[0.0329] | - | 1066 / 32.52 / 0 / 0 / 0.0301~[0.0619] | 907.9 / 27.71 / 0 / 0 / 0.0260~[0.0394] |
| tbb queue mix:0 queues:shared shape:3 threads:4 | 3042 / 92.84 / - / - / 0.0082~[0.0160] | 3056 / 93.26 / - / - / 0.0028~[0.0051] | 3049 / 93.06 / - / - / 0.0061~[0.0105] | - |
| tbb queue mix:0 queues:shared shape:3 threads:8 | 8774 / 267.7 / - / - / 0.0051~[0.0113] | - | 8721 / 266.1 / - / - / 0.0062~[0.0092] | 8596 / 262.3 / - / - / 0.0061~[0.0066] |
| tbb queue mix:0 queues:per_thread shape:3 threads:4 | 595.1~[627.7] / 18.16~[19.16] / - / - / 0.0106~[0.0342] | 581.8~[631.8] / 17.75~[19.28] / - / - / 0.0201~[0.0435] | 588.0~[653.6] / 17.94~[19.95] / - / - / 0.0375~[0.0495] | - |
| tbb queue mix:0 queues:per_thread shape:3 threads:8 | 1085~[1213] / 33.12~[37.03] / - / - / 0.0475~[0.0570] | - | 1072~[1126] / 32.71~[34.35] / - / - / 0.0561~[0.0677] | 1090 / 33.25 / - / - / 0.0618~[0.0755] |
| tbb queue mix:0 queues:per_priority shape:3 threads:4 | 676.9 / 20.66 / - / - / 0.0362~[0.0503] | 685.9 / 20.93 / - / - / 0.0165~[0.0402] | 688.2 / 21.00 / - / - / 0.0317~[0.0388] | - |
| tbb queue mix:0 queues:per_priority shape:3 threads:8 | 1315 / 40.14 / - / - / 0.0229~[0.0294] | - | 1334 / 40.72 / - / - / 0.0223~[0.0446] | 1330 / 40.57 / - / - / 0.0210~[0.0436] |
| tbb queue mix:0 queues:masked shape:3 threads:4 | 678.5 / 20.71 / - / - / 0.0169~[0.0380] | 678.8 / 20.71 / - / - / 0.0257~[0.0491] | 670.7 / 20.47 / - / - / 0.0292~[0.0344] | - |
| tbb queue mix:0 queues:masked shape:3 threads:8 | 1176 / 35.87 / - / - / 0.0299~[0.0789] | - | 1153 / 35.18 / - / - / 0.0336~[0.0534] | 1127~[1194] / 34.39~[36.43] / - / - / 0.0387~[0.0559] |

```
bench/report.py --filter 'bm_(task_graph_wide|tbb_q_graph_wide)/.*mix:0/shape:3/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**On `independent` and `random` at width 8192, joblet leads the per-thread queue at one worker per subtree**: 302.5us against 336.9~[360.2]us and 419.0us against 441.8us on `independent`, and 466.1us against 588.0~[653.6]us and 907.9us against 1090us on `random`. `all_to_all` at width 512 is bound by its dense join (~198ms to 247ms across all arms) and does not spill.

### Zen+: wide graph
<!-- machine: benchmark_zen_plus.md -->

**`uniform`, every slot `normal`** (`mix:0`), the control:

| | subtrees 1, 16 or 32 workers each | subtrees 8, 2 workers each | subtrees 16, 1 or 2 workers each | subtrees 32, 1 worker each |
|---|---|---|---|---|
| joblet, threads 16 | 3086~[3352] / 94.19~[102.3] / 3204 / 9.78 / 0.0419~[0.0525] | 954.3~[1016] / 29.12~[31.02] / 0 / 0 / 0.0461~[0.0544] | **587.9~[639.7] / 17.94~[19.52]** / 0 / 0 / 0.1331~[0.1589] | - |
| joblet, threads 32 | 1847~[3103] / 56.37~[94.69] / 2255~[2810] / 6.88~[8.58] / 0.0528~[0.0914] | - | **397.5 / 12.13** / 0 / 0 / 0.0589~[0.0665] | **434.3 / 13.25** / 0 / 0 / 0.0586~[0.0745] |
| tbb queue shared, threads 16 | 11520 / 351.6 / - / - / 0.0854~[0.1051] | 11453 / 349.5 / - / - / 0.0929~[0.1024] | 11505 / 351.1 / - / - / 0.0727~[0.1031] | - |
| tbb queue shared, threads 32 | 156107~[3558853] / 4764~[108604] / - / - / 0.2571~[0.2986] | - | 632479~[3538673] / 19301~[107988] / - / - / 0.3458~[0.5872] | 596225~[7733996] / 18195~[236016] / - / - / 0.1030~[0.3612] |
| tbb queue per_thread, threads 16 | **686.1~[721.6] / 20.94~[22.02]** / - / - / 0.2690~[0.3114] | **686.5~[776.9] / 20.95~[23.71]** / - / - / 0.2588~[0.2960] | 672.6~[719.9] / 20.53~[21.97] / - / - / 0.1918~[0.2861] | - |
| tbb queue per_thread, threads 32 | **584.3~[3541] / 17.83~[108.1]** / - / - / 0.2202~[0.2327] | - | 540.9~[1575] / 16.51~[48.05] / - / - / 0.2070~[0.2623] | 539.7~[30837] / 16.47~[941.0] / - / - / 0.1895~[0.2455] |
| tbb queue per_priority, threads 16 | 961.4 / 29.34 / - / - / 0.2400~[0.3014] | 931.9~[1003] / 28.44~[30.60] / - / - / 0.2516~[0.2776] | 949.7~[1019] / 28.98~[31.08] / - / - / 0.2328~[0.2607] | - |
| tbb queue per_priority, threads 32 | 1713~[1810] / 52.28~[55.23] / - / - / 0.0994~[0.1124] | - | 1750 / 53.41 / - / - / 0.0987~[0.1068] | 1711~[1806] / 52.21~[55.13] / - / - / 0.1109 |
| tbb queue masked, threads 16 | 1052~[1168] / 32.09~[35.66] / - / - / 0.1274~[0.1582] | 1076~[1144] / 32.85~[34.90] / - / - / 0.1410~[0.1486] | 1065 / 32.51 / - / - / 0.1401~[0.1556] | - |
| tbb queue masked, threads 32 | 884.1~[3816] / 26.98~[116.5] / - / - / 0.0942~[0.1144] | - | 888.4~[987.3] / 27.11~[30.13] / - / - / 0.1032 | 866.4~[7904] / 26.44~[241.2] / - / - / 0.0867~[0.1075] |

```
bench/report.py --filter 'bm_(task_graph_overflow|tbb_q_graph_overflow)/.*mix:0/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

`subtrees:16` at 16 workers is [the `stencil` row](task_graph.md#zen-shapes) with a frontier 64x wider (`traversal_us`, one worker per subtree):

| | joblet | tbb queue, per_thread | |
|---|---:|---:|---|
| `stencil`, 128 wide, threads 16 | 632.1 | **564.9~[595.2]** | joblet 1.12x behind |
| `wide`, 8192 wide, threads 16 | **587.9~[639.7]** | 672.6~[719.9] | joblet 1.14x ahead |
| `wide`, 8192 wide, threads 32 | **434.3** | 539.7~[30837] | joblet 1.24x ahead |

*No command of its own: these cells come from [the `stencil` table](task_graph.md#zen-shapes) and the `uniform` table above.*

**The wider frontier reverses joblet's worst cell in the shape tables.** Per node, joblet drops from 19.29ns to **17.94ns** (-7.0%), while the queue rises from 17.24ns to **20.53ns** (+19.1%). Use the -7.0% figure when you estimate how a wider graph affects joblet itself.

| | `pub_leaf` | `pub_root` | ratio | `clear_root` | **root writes a node** |
|---|---:|---:|---|---:|---:|
| `stencil`, 128 wide, threads 16 | 0.2205 | 0.0714 | 32.4% | 0.0850 | **0.1564** |
| `wide`, `subtrees:16`, threads 16 | 0.0629 | 0.0458 | 72.8% | 0.0528 | **0.0986** |
| `wide`, `subtrees:8`, threads 16 | 0.0461 | 0.0195 | 42.3% | 0.0294 | 0.0489 |
| `wide`, `subtrees:1`, threads 16 | 0.0207 | 0.0001 | 0.3% | 0.0003 | **0.0004** |

```
# no report.py line, for the reason the shape section's own cascade table gives
python3 make.py -build -bench -compare_wc -compare_tbb -cascade_stats -isa v3 -config release -compiler vs2026-clang
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph_overflow/.*mix:0/.*manual_time$'
```

**The cascade tax drops 1.59x with width**, from 0.1564 to 0.0986 root writes per node. The `pub_root`/`pub_leaf` ratio rises from 32.4% to 72.8% because `stencil` (256 layers of 128) lets the same context refill the leaf it emptied, whereas `wide` (4 layers of 8192) collapses at layer boundaries where another context refills the leaf. **Use the root-write rate to judge cost**; the ratio only shows how a subtree emptied. `subtrees:1` has almost no cascades (0.0004) yet is joblet's slowest cell at 3086~[3352]us at 16 threads.

**`mixed`, 1 realtime / 2 high / 8 normal / 5 low** (`mix:1`):

| | subtrees 1, 16 or 32 workers each | subtrees 8, 2 workers each | subtrees 16, 1 or 2 workers each | subtrees 32, 1 worker each |
|---|---|---|---|---|
| joblet, threads 16 | 9926 / 302.9 / 3132 / 9.56 / 0.0550~[0.0738] | 5261 / 160.5 / 0 / 0 / 0.0329~[0.0766] | 4058 / 123.8 / 0 / 0 / 0.0458~[0.0845] | - |
| joblet, threads 32 | 7652 / 233.5 / 1682~[2918] / 5.13~[8.90] / 0.0766~[0.0988] | - | 3272 / 99.86 / 0 / 0 / 0.0348~[0.0748] | 3282 / 100.2 / 0 / 0 / 0.0343~[0.0835] |
| tbb queue shared, threads 16 | 11542 / 352.2 / - / - / 0.0847~[0.1058] | 11477 / 350.2 / - / - / 0.0958~[0.1103] | 11501 / 351.0 / - / - / 0.0836~[0.1096] | - |
| tbb queue shared, threads 32 | 11420~[4382397] / 348.5~[133736] / - / - / 0.3814~[0.4677] | - | 11289~[3014212] / 344.5~[91984] / - / - / 0.1855~[0.5864] | 11384~[1341695] / 347.4~[40944] / - / - / 0.3395~[1.08] |
| tbb queue per_thread, threads 16 | **679.5~[758.5] / 20.74~[23.15]** / - / - / 0.2506~[0.3062] | **656.4~[769.3] / 20.03~[23.48]** / - / - / 0.2814~[0.3150] | **694.6~[744.6] / 21.20~[22.72]** / - / - / 0.2563~[0.2898] | - |
| tbb queue per_thread, threads 32 | **564.3~[2792] / 17.22~[85.21]** / - / - / 0.2129~[0.2557] | - | **582.1~[1927] / 17.76~[58.80]** / - / - / 0.1901~[0.2418] | **584.8~[1952] / 17.85~[59.56]** / - / - / 0.2092~[0.2668] |
| tbb queue per_priority, threads 16 | 3666 / 111.9 / - / - / 0.0411~[0.0493] | 3658 / 111.6 / - / - / 0.0402~[0.0521] | 3649 / 111.4 / - / - / 0.0455~[0.0546] | - |
| tbb queue per_priority, threads 32 | 2976~[3721] / 90.80~[113.5] / - / - / 0.0402~[0.1050] | - | 2977~[3630] / 90.84~[110.8] / - / - / 0.0406~[0.0784] | 2998~[3672] / 91.49~[112.1] / - / - / 0.0399~[0.1120] |
| tbb queue masked, threads 16 | 4814 / 146.9 / - / - / 0.0358~[0.0591] | 4802 / 146.5 / - / - / 0.0348~[0.0598] | 4824 / 147.2 / - / - / 0.0406~[0.0570] | - |
| tbb queue masked, threads 32 | 3889~[4324] / 118.7~[132.0] / - / - / 0.0532~[0.0998] | - | 3878~[4096] / 118.4~[125.0] / - / - / 0.0430~[0.1005] | 3909 / 119.3 / - / - / 0.0482~[0.0977] |

```
bench/report.py --filter 'bm_(task_graph_overflow|tbb_q_graph_overflow)/.*mix:1/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**`spread`, four equal quarters** (`mix:2`):

| | subtrees 1, 16 or 32 workers each | subtrees 8, 2 workers each | subtrees 16, 1 or 2 workers each | subtrees 32, 1 worker each |
|---|---|---|---|---|
| joblet, threads 16 | 10171 / 310.4 / 3102 / 9.47 / 0.0429~[0.0810] | 5232 / 159.7 / 0 / 0 / 0.0391~[0.0653] | 4218 / 128.7 / 0 / 0 / 0.0644~[0.0881] | - |
| joblet, threads 32 | 7792 / 237.8 / 2264~[2617] / 6.91~[7.99] / 0.0869~[0.1082] | - | 3226 / 98.46 / 0 / 0 / 0.0373~[0.0850] | 3178 / 96.98 / 0 / 0 / 0.0450~[0.0973] |
| tbb queue shared, threads 16 | 11490 / 350.6 / - / - / 0.0697~[0.0896] | 11403 / 348.0 / - / - / 0.0889~[0.1076] | 11655 / 355.7 / - / - / 0.0845~[0.1155] | - |
| tbb queue shared, threads 32 | 11316~[2507559] / 345.3~[76522] / - / - / 0.4875~[1.08] | - | 11392~[993662] / 347.6~[30323] / - / - / 0.1979~[0.6517] | 11849~[2479962] / 361.6~[75680] / - / - / 0.3968~[0.4233] |
| tbb queue per_thread, threads 16 | **654.5 / 19.97** / - / - / 0.2865 | **677.6~[733.2] / 20.68~[22.37]** / - / - / 0.2609~[0.3057] | **697.4 / 21.28** / - / - / 0.2868 | - |
| tbb queue per_thread, threads 32 | **555.5~[31688] / 16.95~[967.0]** / - / - / 0.1939~[0.2465] | - | **551.9~[31555] / 16.84~[963.0]** / - / - / 0.2033~[0.2566] | **573.5~[25495] / 17.50~[778.0]** / - / - / 0.1963~[0.2503] |
| tbb queue per_priority, threads 16 | 3878 / 118.3 / - / - / 0.0563~[0.0667] | 3866 / 118.0 / - / - / 0.0511~[0.0715] | 3893 / 118.8 / - / - / 0.0511~[0.0656] | - |
| tbb queue per_priority, threads 32 | 2875~[3516] / 87.74~[107.3] / - / - / 0.0584~[0.1013] | - | 2879~[3828] / 87.87~[116.8] / - / - / 0.0553~[0.1010] | 2879~[3818] / 87.86~[116.5] / - / - / 0.0558~[0.1027] |
| tbb queue masked, threads 16 | 4968 / 151.6 / - / - / 0.0446~[0.0742] | 4999 / 152.5 / - / - / 0.0422~[0.0733] | 5005 / 152.7 / - / - / 0.0450~[0.0733] | - |
| tbb queue masked, threads 32 | 3642~[4007] / 111.1~[122.3] / - / - / 0.0424~[0.1181] | - | 3641~[4091] / 111.1~[124.8] / - / - / 0.0608~[0.1155] | 3638~[4042] / 111.0~[123.3] / - / - / 0.0609~[0.1165] |

```
bench/report.py --filter 'bm_(task_graph_overflow|tbb_q_graph_overflow)/.*mix:2/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**Only the 1-subtree column spills, by roughly the same amount for every mix**: 2255~[2810] to 3204 joblets, or 6.9% to 9.8% of the graph. The overflow threshold sits between 1 and 8 subtrees.

**Overflow costs 5.2x at 16 threads and 4.3x to 7.1x at 32 threads** (the 32-thread cell is flagged). On `uniform` at 16 threads, time moves from 587.9us (16 subtrees) to 954.3us (8 subtrees, 0 spills) to 3086us (1 subtree, overflow). Two workers per subtree alone cost 1.62x, and overflow adds 3.2x on top, which bounds the spill list cost.

**joblet gains the most from extra threads**: 32 threads beat 16 threads in every cell, by 1.30x to 1.67x in the overflow column (1847~[3103]us against 3086us) and by 1.48x on 16 subtrees. On 1 subtree, `per_thread` gains 1.17x and `masked` gains 1.19x, while `per_priority` slows from 961.4us to 1713us on `uniform`. **The shared queue reads 11.4ms to 11.7ms at 16 threads** (the good machine state), while all three rounds at 32 threads hit the collapsed state at 348ms to 7734ms; see [what this machine does to a number](../benchmark_zen_plus.md#what-this-machine-does-to-a-number).

**A mixed priority draw adds 3.2x to 7.6x more cost for joblet**: 9926us against 3086us at 1 subtree and 16 threads, and 3282us against 434.3us on the fast path at 32 threads.

**Against `per_priority_queue_t`, joblet trails at 16 threads and stays close at 32 threads.** At 16 threads with one subtree per worker, `per_priority_queue_t` leads by 11.2% on `mixed` (3649us against 4058us) and 8.3% on `spread` (3893us against 4218us). At 32 threads, joblet reads 3282us against 2998~[3672]us on `mixed` and 3178us against 2879~[3818]us on `spread`. The queue scan is cheap on a 4-layer graph, while joblet enforces strict priority across the entire tree rather than per thread. **`masked` leads `per_priority` by 1.97x on `uniform` at 32 threads** (866.4~[7904]us against 1711~[1806]us), and trails it by 1.30x on `mixed` and 1.26x on `spread`. joblet beats `masked` on `mixed` and `spread` in the 16-subtree and 32-subtree columns by 12.1% to 16.0%.

**`thread_cv` splits the arms in the opposite direction.** joblet stays between 0.033 and 0.087 in every cell, while `per_thread` (the fastest arm on the mixed tables) reads 0.190 to 0.287 and distributes work least evenly.

**`independent`, `uniform` (`mix:0`, `shape:0`), 8192 wide and 4 deep:**

| | subtrees 1, 16 or 32 workers each | subtrees 8, 2 workers each | subtrees 16, 1 or 2 workers each | subtrees 32, 1 worker each |
|---|---|---|---|---|
| joblet mix:0 shape:0 threads:16 | 4196~[4450] / 128.1~[135.8] / 4065 / 12.41 / 0.0287~[0.0751] | 346.0 / 10.56 / 0 / 0 / 0.0851~[0.0942] | 302.7 / 9.24 / 0 / 0 / 0.0537 | - |
| joblet mix:0 shape:0 threads:32 | 3918~[4226] / 119.6~[129.0] / 3581~[3930] / 10.93~[11.99] / 0.0730~[0.0791] | - | 207.3~[218.0] / 6.33~[6.65] / 0 / 0 / 0.0602 | 209.9 / 6.41 / 0 / 0 / 0.0773~[0.0843] |
| tbb queue mix:0 queues:shared shape:0 threads:16 | 12474 / 380.7 / - / - / 0.1552~[0.1725] | 12250 / 373.8 / - / - / 0.1366~[0.1883] | 12452 / 380.0 / - / - / 0.0638~[0.1758] | - |
| tbb queue mix:0 queues:shared shape:0 threads:32 | 12284 / 374.9 / - / - / 0.4239~[0.4858] | - | 12464 / 380.4 / - / - / 0.4629~[0.4869] | 12348 / 376.8 / - / - / 0.4841 |
| tbb queue mix:0 queues:per_thread shape:0 threads:16 | 332.8 / 10.16 / - / - / 0.0460 | 333.3 / 10.17 / - / - / 0.0448 | 337.8 / 10.31 / - / - / 0.0461~[0.0502] | - |
| tbb queue mix:0 queues:per_thread shape:0 threads:32 | 214.4 / 6.54 / - / - / 0.0599 | - | 212.5 / 6.48 / - / - / 0.0602 | 213.8 / 6.52 / - / - / 0.0602 |
| tbb queue mix:0 queues:per_priority shape:0 threads:16 | 441.3 / 13.47 / - / - / 0.0484 | 442.4 / 13.50 / - / - / 0.0489 | 456.2 / 13.92 / - / - / 0.0480 | - |
| tbb queue mix:0 queues:per_priority shape:0 threads:32 | 1814~[1927] / 55.36~[58.80] / - / - / 0.0446~[0.0474] | - | 1816 / 55.43 / - / - / 0.0422~[0.0485] | 1716~[1909] / 52.37~[58.27] / - / - / 0.0393~[0.0426] |
| tbb queue mix:0 queues:masked shape:0 threads:16 | 387.7 / 11.83 / - / - / 0.0473 | 380.9 / 11.62 / - / - / 0.0477 | 389.7 / 11.89 / - / - / 0.0460 | - |
| tbb queue mix:0 queues:masked shape:0 threads:32 | 244.7 / 7.47 / - / - / 0.0629 | - | 246.8 / 7.53 / - / - / 0.0635~[0.0673] | 246.7 / 7.53 / - / - / 0.0644 |

```
bench/report.py --filter 'bm_(task_graph_wide|tbb_q_graph_wide)/.*mix:0/shape:0/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**`all_to_all`, `uniform` (`mix:0`, `shape:2`), 512 wide and 64 deep:**

| | subtrees 1, 16 or 32 workers each | subtrees 8, 2 workers each | subtrees 16, 1 or 2 workers each | subtrees 32, 1 worker each |
|---|---|---|---|---|
| joblet mix:0 shape:2 threads:16 | 236463 / 7216 / 0 / 0 / 0.0090~[0.0201] | 236061 / 7204 / 0 / 0 / 0.0155~[0.0190] | 233525 / 7126 / 0 / 0 / 0.0077~[0.0301] | - |
| joblet mix:0 shape:2 threads:32 | 146839 / 4481 / 0 / 0 / 0.0117~[0.0283] | - | 145617 / 4444 / 0 / 0 / 0.0120~[0.0140] | 146484 / 4470 / 0 / 0 / 0.0114~[0.0187] |
| tbb queue mix:0 queues:shared shape:2 threads:16 | 274838 / 8387 / - / - / 0.0127~[0.0169] | 275180 / 8398 / - / - / 0.0080~[0.0148] | 273047 / 8332 / - / - / 0.0124~[0.0189] | - |
| tbb queue mix:0 queues:shared shape:2 threads:32 | 156911~[377527] / 4788~[11521] / - / - / 0.0247~[0.0391] | - | 158935~[589815] / 4850~[17999] / - / - / 0.0234~[0.0480] | 157876~[429164] / 4818~[13097] / - / - / 0.0198~[0.0383] |
| tbb queue mix:0 queues:per_thread shape:2 threads:16 | 272373 / 8312 / - / - / 0.0120~[0.0145] | 270096 / 8242 / - / - / 0.0117~[0.0145] | 273645 / 8351 / - / - / 0.0074~[0.0097] | - |
| tbb queue mix:0 queues:per_thread shape:2 threads:32 | 156798~[727411] / 4785~[22198] / - / - / 0.0109~[0.0201] | - | 158613~[695226] / 4840~[21216] / - / - / 0.0145~[0.0285] | 157340~[555168] / 4801~[16942] / - / - / 0.0122~[0.0252] |
| tbb queue mix:0 queues:per_priority shape:2 threads:16 | 226487 / 6912 / - / - / 0.0148~[0.0184] | 229382 / 7000 / - / - / 0.0203~[0.0258] | 227778 / 6951 / - / - / 0.0144~[0.0183] | - |
| tbb queue mix:0 queues:per_priority shape:2 threads:32 | 142806~[633414] / 4358~[19330] / - / - / 0.0150~[0.1439] | - | 142647~[5001489] / 4353~[152629] / - / - / 0.0209~[0.0687] | 144152~[2652379] / 4399~[80942] / - / - / 0.0143~[0.1211] |
| tbb queue mix:0 queues:masked shape:2 threads:16 | 225224 / 6873 / - / - / 0.0194~[0.0214] | 228704 / 6979 / - / - / 0.0268~[0.0317] | 229216 / 6995 / - / - / 0.0156~[0.0280] | - |
| tbb queue mix:0 queues:masked shape:2 threads:32 | 146868~[189872] / 4482~[5794] / - / - / 0.0093~[0.0150] | - | 146166~[155274] / 4461~[4738] / - / - / 0.0109~[0.0183] | 145715~[156296] / 4447~[4770] / - / - / 0.0087~[0.0167] |

```
bench/report.py --filter 'bm_(task_graph_wide|tbb_q_graph_wide)/.*mix:0/shape:2/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**`random`, `uniform` (`mix:0`, `shape:3`), 8192 wide and 4 deep:**

| | subtrees 1, 16 or 32 workers each | subtrees 8, 2 workers each | subtrees 16, 1 or 2 workers each | subtrees 32, 1 worker each |
|---|---|---|---|---|
| joblet mix:0 shape:3 threads:16 | 3357~[3713] / 102.4~[113.3] / 3212~[3402] / 9.80~[10.38] / 0.0359~[0.0454] | 930.3~[1026] / 28.39~[31.31] / 0 / 0 / 0.0218~[0.0326] | 656.5 / 20.03 / 0 / 0 / 0.0671~[0.0837] | - |
| joblet mix:0 shape:3 threads:32 | 3052 / 93.12 / 2881~[3067] / 8.79~[9.36] / 0.0530~[0.0583] | - | 438.5 / 13.38 / 0 / 0 / 0.0329~[0.0721] | 475.5~[500.2] / 14.51~[15.26] / 0 / 0 / 0.0584~[0.0741] |
| tbb queue mix:0 queues:shared shape:3 threads:16 | 10253 / 312.9 / - / - / 0.0329~[0.1159] | 10333 / 315.3 / - / - / 0.0318~[0.1301] | 10303 / 314.4 / - / - / 0.0320~[0.1087] | - |
| tbb queue mix:0 queues:shared shape:3 threads:32 | 10078 / 307.6 / - / - / 0.4127 | - | 10292 / 314.1 / - / - / 0.3711~[0.4147] | 10180 / 310.6 / - / - / 0.3962~[0.4330] |
| tbb queue mix:0 queues:per_thread shape:3 threads:16 | 713.4 / 21.77 / - / - / 0.0659~[0.0930] | 696.9~[799.7] / 21.27~[24.40] / - / - / 0.0863~[0.1132] | 681.5~[764.7] / 20.80~[23.34] / - / - / 0.0724~[0.0873] | - |
| tbb queue mix:0 queues:per_thread shape:3 threads:32 | 601.7 / 18.36 / - / - / 0.0851~[0.1083] | - | 559.8~[624.3] / 17.08~[19.05] / - / - / 0.0751~[0.1019] | 593.8~[635.6] / 18.12~[19.40] / - / - / 0.0796~[0.1012] |
| tbb queue mix:0 queues:per_priority shape:3 threads:16 | 1047~[1139] / 31.96~[34.77] / - / - / 0.0822~[0.0901] | 1084 / 33.07 / - / - / 0.0708~[0.0857] | 1084 / 33.08 / - / - / 0.0670~[0.0948] | - |
| tbb queue mix:0 queues:per_priority shape:3 threads:32 | 1934 / 59.03 / - / - / 0.0643~[0.0712] | - | 1910~[2012] / 58.28~[61.41] / - / - / 0.0608~[0.0680] | 1909 / 58.26 / - / - / 0.0632~[0.0746] |
| tbb queue mix:0 queues:masked shape:3 threads:16 | 982.8~[1057] / 29.99~[32.26] / - / - / 0.0666~[0.0966] | 987.0~[1064] / 30.12~[32.47] / - / - / 0.0612~[0.0767] | 1062 / 32.42 / - / - / 0.0530~[0.0877] | - |
| tbb queue mix:0 queues:masked shape:3 threads:32 | 717.1~[770.5] / 21.88~[23.51] / - / - / 0.0538~[0.0755] | - | 714.5~[776.2] / 21.80~[23.69] / - / - / 0.0582~[0.0782] | 713.2~[770.5] / 21.76~[23.51] / - / - / 0.0539~[0.0697] |

```
bench/report.py --filter 'bm_(task_graph_wide|tbb_q_graph_wide)/.*mix:0/shape:3/' --cols subtrees \
    --metrics traversal_us,best_ns_per_op,max_spilled,spill_pct,thread_cv \
    --rounds 3 --markdown
```

**On `independent` and `random` at width 8192, joblet leads the per-thread queue at one worker per subtree**: 302.7us against 337.8us and 209.9us against 213.8us on `independent`, and 656.5us against 681.5~[764.7]us and 475.5~[500.2]us against 593.8~[635.6]us on `random`. `all_to_all` at width 512 is bound by its dense join (~143ms to 275ms across all arms, with queue arms up to 5.0s at 32 threads) and does not spill.

### Both machines: wide graph

- **joblet leads the per-thread queue at width 8192 on both machines**: [1.37x at 8 threads on the M1](#m1-max-wide-graph) and [1.24x at 32 threads on Zen+](#zen-wide-graph). On the M1, joblet already wins narrow `stencil`, while on Zen+ the wider frontier flips [1.12x behind into 1.14x ahead](#zen-wide-graph).
- **The queue slows by about 19% on the best round on both machines when the frontier exceeds L1**: [+19.1% per node on Zen+](#zen-wide-graph) and [+19% on the M1](#m1-max-wide-graph). joblet speeds up by [-13% on the M1](#m1-max-wide-graph) and [-7.0% on Zen+](#zen-wide-graph).
- **The cascade tax drops with width on both machines** ([1.84x on the M1](#m1-max-wide-graph) and [1.59x on Zen+](#zen-wide-graph)), yet `subtrees:1` is joblet's slowest cell on both even with zero cascades.
- **Overflow costs [2.1x to 2.7x on the M1](#m1-max-wide-graph) and [4.3x to 7.1x on Zen+](#zen-wide-graph)**, and a mixed priority draw multiplies time again ([3.2x to 7.6x on Zen+](#zen-wide-graph)).
- **The machines differ on `per_priority` for mixed draws**: joblet [leads on the M1](#m1-max-wide-graph) and [trails by 8.3% to 11.2% at 16 threads on Zen+](#zen-wide-graph). `masked` flips the same way on both machines, ahead on `uniform` and behind on mixed draws.
