# Benchmarks: topology

This document measures the cost and benefit of `k_topology`. A single-subtree tree has no root level ([A tree of one subtree](../details/single_subtree_tree.md)), while a domain tree adds a level above the root ([A tree of domains](../details/multi_domain_tree.md)). The first section measures these levels on one thread over the same subtree. The second section measures the target workload for a single-subtree tree: many producers add work and one consumer runs it in priority order. The third section measures the target workload for a domain tree: many threads grouped by shared cache domains. Each question has one subsection per machine and one subsection that compares both machines.

See [benchmark.md](../benchmark.md) for how to read a cell. The platform documents describe each machine: [the M1 Max](../benchmark_m1_max.md#the-machine) (8 performance cores) and [Zen+](../benchmark_zen_plus.md#the-machine) (16 cores, 32 threads).

| question | M1 Max | Zen+ |
|---|---|---|
| [What the root level costs one thread](#what-the-root-level-costs-one-thread) | [`single_subtree` cuts mixed time by 11.5% to 11.9%](#m1-max-one-thread) | [`single_subtree` cuts mixed time by 27.7% to 29.0%](#zen-one-thread) |
| [N producers, one consumer](#n-producers-one-consumer) | [joblet leads `mix:0` and `single_subtree` leads `mix:1` at 1 producer](#m1-max-n-producers) | [`single_subtree` beats `one_subtree` on `mix:1` everywhere](#zen-n-producers) |
| [What a level of domains costs and saves](#what-a-level-of-domains-costs-and-saves) | [`multi_ccx` cuts `stencil` weight 64 by 14.1% at 8 threads](#m1-max-domains) | [`multi_ccx` cuts `stencil` by 17.6% to 35.8% and beats the queue](#zen-domains) |
| [When a few workers share one subtree](#when-a-few-workers-share-one-subtree) | [1.6x to 3.7x fewer root writes, 5% to 5.1x slower](#m1-max-aliasing) | [loses 41 of 48 cells inside one CCX](#zen-aliasing) |

## What the root level costs one thread

**Result on Zen+: each level above the subtree adds about 10ns to 12ns per operation on a mixed workload, and almost nothing on single-priority operations.** `single_subtree` cuts mixed-workload time by 27.7% and 29.0% and removal time by 5.0% to 5.4%. `multi_domain` adds 31.5% to the mixed workloads and matches `single_domain` on every other row. M1 Max shows the same pattern with smaller gaps.

Each row mirrors a benchmark from [one_operation.md](one_operation.md) or [priorities.md](priorities.md) across three topologies: `topology:single_subtree` (one subtree, no root), `topology:single_domain` (default `tree_t` with one subtree), and `topology:multi_domain` (domain tree with one subtree in one domain; see [A tree of domains](../details/multi_domain_tree.md)). All rows run on one thread over the same subtree, so only the levels above the subtree differ (none, root, or domain plus top). Cells report `best_ns_per_op`:

* `bm_topology_add` and `bm_topology_remove_hit` match `bm_add` and `bm_remove_hit` at each priority. In `single_domain`, an add writes the root mask when the subtree transitions from empty to occupied, and a removal reads the root mask of each skipped priority.
* `bm_topology_remove_miss` matches `bm_remove_miss` (idle poll). `single_domain` reads four subtree masks, four root masks, and one spill mask. `single_subtree` reads four subtree masks and four spill counts.
* `bm_topology_pair` matches `bm_add_remove_pair`. At `resident:0`, every removal empties its leaf.
* `bm_topology_mix` matches `bm_priority_mix` at one thread across all three mixes.

### M1 Max: one thread
<!-- machine: benchmark_m1_max.md -->

**An add and a removal at each priority.**

| | priority 0 | priority 1 | priority 2 | priority 3 |
|---|---|---|---|---|
| add, `single_subtree` | 7.16 | 7.14 | 7.14 | 7.14 |
| add, `single_domain` | 7.16 | 7.14 | 7.14 | 7.14 |
| add, `multi_domain` | 7.22 | 7.20 | 7.20 | 7.20 |
| removal, `single_subtree` | **9.26** | **9.01** | **9.03** | **8.97** |
| removal, `single_domain` | 9.87 | 9.70 | 9.58 | 9.68 |
| removal, `multi_domain` | 9.85 | 9.68 | 9.60 | 9.70 |

```
bench/report.py --filter '^bm_topology_(add|remove_hit)/' --cols priority --metrics best_ns_per_op --rounds 3
```

**An idle poll, a pair, and a mixed workload.**

| | `single_subtree` | `single_domain` | `multi_domain` |
|---|---|---|---|
| `remove_miss` | **2.56** | 5.49 | 5.47 |
| pair, empty | **18.33** | 18.90 | 19.12 |
| pair, resident 63 | **12.67** | 13.08 | 13.20 |
| mix 0, all `normal` | **12.40** | 13.29 | 13.25 |
| mix 1, `mixed` | **21.91** | 24.86 | 27.35 |
| mix 2, `spread` | **23.91** | 27.02 | 29.22 |

```
bench/report.py --filter '^bm_topology_(remove_miss|pair|mix)/' --cols resident,mix,topology \
    --metrics best_ns_per_op --rounds 3
```

**On M1 Max, `single_subtree` cuts mixed-workload time by 11.9% (`mix:1`) and 11.5% (`mix:2`) and cuts removal time by 5.7% to 7.3%.** `multi_domain` adds 10.0% to `mix:1` and 8.1% to `mix:2`, and stays within 0.22ns of `single_domain` on every other row.

### Zen+: one thread
<!-- machine: benchmark_zen_plus.md -->

**An add and a removal at each priority.**

| | priority 0 | priority 1 | priority 2 | priority 3 |
|---|---|---|---|---|
| add, `single_subtree` | **7.91~[8.79]** | 8.74 | **8.74** | 8.64 |
| add, `single_domain` | 7.96~[8.89] | **8.06~[8.89]** | 8.84 | **8.06~[8.84]** |
| add, `multi_domain` | 9.03~[9.57] | 8.94~[9.42] | 8.98~[9.57] | 9.03 |
| removal, `single_subtree` | **9.28** | **9.33** | **9.28** | **9.28** |
| removal, `single_domain` | 9.77 | 9.81 | 9.81 | 9.81 |
| removal, `multi_domain` | 9.77 | 9.77 | 9.81 | 9.81 |

```
bench/report.py --filter '^bm_topology_(add|remove_hit)/' --cols priority --metrics best_ns_per_op --rounds 3
```

**The idle poll, the pair, and the three mixes.**

| | `single_subtree` | `single_domain` | `multi_domain` |
|---|---|---|---|
| `bm_topology_remove_miss` | 2.54 | 2.39 | **2.29** |
| `bm_topology_pair`, `resident:0` | **21.58** | 21.58~[23.68] | 21.58~[23.68] |
| `bm_topology_pair`, `resident:63` | 14.79 | 14.60~[15.43] | **14.40~[15.43]** |
| `bm_topology_mix`, `mix:0` | **16.12** | 16.41 | 16.41 |
| `bm_topology_mix`, `mix:1` | **25.49** | 35.28~[38.78] | 46.41 |
| `bm_topology_mix`, `mix:2` | **26.29** | 37.01 | 48.66 |

```
bench/report.py --filter '^bm_topology_(remove_miss|pair|mix)/' --cols resident,mix,topology \
    --metrics best_ns_per_op --rounds 3
```

**Each level above the subtree adds about the same cost to `mix:1` and `mix:2`.** Without the root level, `mix:1` is 9.79ns faster and `mix:2` is 10.72ns faster. With a domain level above the root, they are 11.13ns and 11.65ns slower. `mix:0` (all `normal`) stays within 1.8% across all three arms. In a mixed workload, each priority empties often; every empty-to-occupied transition clears and sets the bit at each upper level, with one read-modify-write per side plus a re-check on clear. No hardware counter confirms this directly, but the measured times agree.

**A single-priority removal does not pay for the extra levels.** `single_subtree` saves 0.48ns to 0.53ns at every priority because it skips the root-mask cross-check. `multi_domain` matches `single_domain` because its fast-path walk performs the same loads.

**The idle poll varies with binary code layout rather than topology.** The miss path runs the same eight loads and tests in `single_domain` and `multi_domain`, and differs only in the final branch placement.

`bm_topology_add` and `bm_topology_pair` match across all three arms within round variance.

### Both machines: one thread

Both machines show the same trend with different magnitudes. `single_subtree` cuts mixed-workload time by [11.5% to 11.9% on the M1 Max](#m1-max-one-thread) and by [27.7% to 29.0% on Zen+](#zen-one-thread). `multi_domain` adds [8.1% to 10.0% on the M1 Max](#m1-max-one-thread) and [31.5% on Zen+](#zen-one-thread).

## N producers, one consumer

**Result: on M1 Max, one consumer with `single_subtree`, `one_subtree`, or `subtree_per_producer` stays level with or ahead of the queues at `mix:0` and `mix:1`.** On Zen+, `single_subtree` beats `one_subtree` at every producer count on `mix:1`, beats every queue at `mix:0` up to 4 producers, and trails the per-producer queues from 4 or 8 producers onward.

N producers add joblets while one consumer removes, dispatches, and returns each joblet to its producer. This models a single-thread priority consumer fed by multiple producer threads. Each producer owns 32 joblets and re-adds one only after the consumer returns it, so every arm shares the same flow control of at most 32 joblets per producer. Priorities come from [the mixed workload](priorities.md): `mix:1` is the realistic mix and `mix:0` (all `normal`) is the control. Each joblet occupies its own cache line because every joblet crosses between producer and consumer. See `bench/sources/bench_mpsc_workload.h`.

The benchmark compares six structures:

* **joblet, `structure:single_subtree`**: single-subtree tree shared by all threads.
* **joblet, `structure:one_subtree`**: default `tree_t` with one subtree shared by all threads; differs from `single_subtree` only by the root level.
* **joblet, `structure:subtree_per_producer`**: default `tree_t` with one subtree per thread. Each producer adds to its own subtree, and the consumer steals every item.
* **tbb, `queues:per_priority` and `structure:shared`**: one `tbb::concurrent_queue` per priority shared by all producers, popped in priority order. Direct rival to `single_subtree`.
* **tbb, `queues:per_priority` and `structure:per_producer`**: one queue per producer and priority, scanned by priority. Direct rival to `subtree_per_producer`.
* **tbb, `queues:masked` and `structure:per_producer`**: the same per-producer queues with one bitmask per priority to skip empty queues, like joblet's root masks.

**`items_per_second` measures consumer throughput.** Two ratios identify the bottleneck: `miss_pct` is the fraction of empty consumer polls (producers lag), and `stall_pct` is the fraction of producer adds that wait for a returned joblet (consumer lags).

**Latency measures add-to-dispatch time** sampled on 1 in 16 adds in a per-priority histogram. Strict priority order serves `realtime` first and `low` last, so `realtime_p99_ns` shows the priority guarantee and `low_p99_ns` shows its tail cost. A `low` joblet can wait while producers fill their 32-item windows, so its tail can exceed the 16us histogram range, which then reports the largest sample.

### M1 Max: N producers
<!-- machine: benchmark_m1_max.md -->

**The realistic mix.**

|  | producers 1 | producers 2 | producers 4 | producers 7 |
|---|---|---|---|---|
| joblet mix:1 structure:single_subtree | 9918065~[8261222] / 1083~[1167] / 478125~[617125] / 10.88~[20.55] / 52.63 | 7689198~[7014979] / 1208 / 1696000~[1992291] / 0.8214~[1.30] / 49.60 | 6977997 / 1208 / 3911417~[5289333] / 0.0036~[0.0075] / 48.38 | 6047741~[5454433] / 1333 / 7214000~[11535834] / 0~[0.0002] / 47.65 |
| joblet mix:1 structure:one_subtree | 7925346~[7506668] / 1292~[1416] / 677291~[908583] / 9.57~[12.39] / 54.12 | 6800552 / 1334 / 1505375~[1947459] / 0.3456~[0.5136] / 53.94 | 5669929 / 1417 / 4865250~[5491625] / 0.0010~[0.0070] / 52.43 | 5097993~[4683776] / 1500~[1708] / 10361084~[16632166] / 0~[0.0008] / 51.89 |
| joblet mix:1 structure:subtree_per_producer | 8051652~[7430238] / 1417 / 619292~[751500] / 9.85~[13.32] / 54.79 | 6173610 / 1500~[1625] / 16165667 / 0.5379~[0.6894] / 54.25 | 5957399 / 1541~[2333] / 31412708~[43353167] / 0.0065~[0.0142] / 54.45 | 4456810~[3014633] / 1708~[2750] / 89856708~[137923291] / 0~[0.0015] / 51.71 |
| tbb queue mix:1 queues:per_priority structure:shared | 8244278~[7558257] / 875.0 / 1042~[1459] / 62.55 / 0.0188~[0.0210] | 8479560~[7682625] / 1000 / 103584~[124208] / 0.5346~[0.6372] / 23.54 | 4885573~[4640987] / 1125 / 200000~[269833] / 0~[0.0033] / 52.88 | 3914665 / 1167 / 490792~[807916] / 0~[0.0005] / 72.62 |
| tbb queue mix:1 queues:per_priority structure:per_producer | 8380109~[7883724] / 875.0~[1000] / 959.0~[1375] / 51.38 / 0.0143~[0.0234] | 10756782~[9599304] / 958.0~[1083] / 211625~[375958] / 0.1834~[0.2259] / 18.40~[20.13] | 7892622~[7338570] / 1000~[1625] / 75513000~[200031375] / 0 / 11.39~[12.09] | 7013489~[3077578] / 1125~[1333] / 12811125~[200053042] / 0 / 5.23~[5.88] |
| tbb queue mix:1 queues:masked structure:per_producer | 7000353~[6110566] / 1125~[1334] / 3709~[5458] / 49.78 / 0.0468~[0.0671] | 7210388~[6664316] / 1500~[1625] / 569458~[665708] / 0.5053~[0.5683] / 12.70~[13.36] | 6445328~[5836421] / 1500 / 81226333~[199967834] / 0.0011~[0.0094] / 11.17~[12.16] | 9597337~[5442923] / 750.0~[1542] / 55455417~[200003625] / 0.0022~[0.0048] / 16.06~[17.03] |

```
bench/report.py --filter '^bm_(mpsc|tbb_q_mpsc)/.*mix:1/' --cols producers \
    --metrics items_per_second,realtime_p99_ns,low_p99_ns,miss_pct,stall_pct --rounds 3
```

**The control, every joblet `normal`.**

|  | producers 1 | producers 2 | producers 4 | producers 7 |
|---|---|---|---|---|
| joblet mix:0 structure:single_subtree | 15304956~[14103183] / 7250 / 9.76~[13.31] / 53.83 | 13834098 / 16375~[64750] / 0.5020~[0.6642] / 46.25 | 11859327 / 71375~[107333] / 0.0050~[0.0068] / 37.54 | 10883829~[10045773] / 248750~[279458] / 0 / 34.32~[38.53] |
| joblet mix:0 structure:one_subtree | 15633932~[12538502] / 7084~[7500] / 4.53~[8.54] / 49.32~[52.96] | 13514686 / 60500~[72292] / 0.1965~[0.3162] / 44.07~[47.16] | 11562254~[9650488] / 91959~[4417250] / 0.0033~[2.37] / 36.81 | 11232077~[7987638] / 211334~[366125] / 0~[0.0010] / 32.08~[36.30] |
| joblet mix:0 structure:subtree_per_producer | 17730351~[13389193] / 5375~[7416] / 4.30~[6.78] / 45.49~[50.93] | 12506386~[11166905] / 7916~[9958] / 0.2863~[0.3940] / 45.96~[48.43] | 11195907~[10294432] / 7792~[9291] / 0~[0.0029] / 43.78 | 12933411~[7270510] / 7500~[15084] / 0~[0.0004] / 32.29~[47.10] |
| tbb queue mix:0 queues:per_priority structure:shared | 8272701~[7470366] / 875.0~[1250] / 61.30 / 0.0095~[0.0170] | 10406616~[8396044] / 61875~[94083] / 0.7705~[1.05] / 4.63~[6.45] | 5630161 / 83792~[91750] / 0~[0.0095] / 58.14 | 4826279 / 511000~[2468750] / 0~[0.0017] / 72.29 |
| tbb queue mix:0 queues:per_priority structure:per_producer | 8215579 / 834.0~[1083] / 57.22 / 0.0145~[0.0188] | 10000205~[9458501] / 78916~[203750] / 0.3767~[0.4354] / 19.46 | 7300563 / 90269750~[200048583] / 0~[0.0037] / 16.83~[18.53] | 9591394~[3469606] / 7000~[12750] / 0 / 0.2017~[0.3380] |
| tbb queue mix:0 queues:masked structure:per_producer | 6062554~[5500755] / 1208~[1500] / 34.12~[39.87] / 0.0184~[0.0260] | 5704784~[5319263] / 437000~[544709] / 0.4617~[0.6594] / 3.03~[3.73] | 5058711~[4687985] / 44884208~[200044792] / 0.0044~[0.0092] / 2.84~[3.02] | 8036680~[1928190] / 200006792 / 0.0004~[0.0012] / 3.07~[3.96] |

```
bench/report.py --filter '^bm_(mpsc|tbb_q_mpsc)/.*mix:0/' --cols producers \
    --metrics items_per_second,p99_ns,miss_pct,stall_pct --rounds 3
```

**On `mix:0` (all `normal`), all three joblet structures lead every queue at every producer count** (10.9M to 17.7M ops/s against 4.8M to 10.4M). On `mix:1`, `single_subtree` beats `one_subtree` at every producer count (6.05M to 9.92M against 5.10M to 7.93M) and leads every arm at 1 producer; from 2 to 7 producers, per-producer queues reach higher peak throughput (7.01M to 10.76M) with wider multi-round spread.

### Zen+: N producers
<!-- machine: benchmark_zen_plus.md -->

**The realistic mix.**

|  | producers 1 | producers 2 | producers 4 | producers 8 | producers 16 | producers 24 | producers 31 |
|---|---|---|---|---|---|---|---|
| joblet mix:1 structure:single_subtree | 8447215 / 500.0 / 217200~[504400] / 7.14~[8.60] / 2.21~[2.63] | 8725587 / 500.0 / 1075700~[1327500] / 0.1442~[0.5400] / 10.74 | 6653582~[6133408] / 1500~[1900] / 13906000~[15977600] / 0~[0.0035] / 11.89~[12.53] | 4510206~[3998716] / 2100~[2300] / 27554300~[35243300] / 0 / 12.34~[12.98] | 3246948~[2665339] / 2600 / 51464300~[82780300] / 0 / 14.03~[15.35] | 4612188~[3854580] / 2400 / 65687000~[102737200] / 0 / 12.06~[13.45] | 3908825~[3431868] / 2600 / 79436600~[112700600] / 0 / 12.47 |
| joblet mix:1 structure:one_subtree | 8306181~[7707512] / 500.0 / 112900~[1615800] / 8.40~[23.71] / 0.0413~[1.51] | 8170114 / 500.0 / 1905700~[2229300] / 0.0937~[0.1917] / 8.87~[9.89] | 6183584 / 1800~[2100] / 10994400~[12460200] / 0~[0.0019] / 11.01 | 3851785~[3528377] / 2500~[2700] / 22033200~[32560800] / 0 / 11.78 | 2763298~[2621494] / 2800 / 50837100~[77920100] / 0 / 14.11 | 3474205~[3043965] / 2700 / 75391400~[110848400] / 0 / 12.86 | 2751651~[2373666] / 2900 / 77596400~[95073400] / 0 / 13.29~[14.21] |
| joblet mix:1 structure:subtree_per_producer | 7895418~[7393581] / 500.0~[600.0] / 298200~[4184200] / 6.25~[7.22] / 2.40~[2.65] | 7882458 / 500.0~[600.0] / 13425000~[34899400] / 0.0544~[0.3231] / 2.19~[3.32] | 5509636~[5199697] / 2100~[2300] / 46063400~[87368000] / 0~[0.0043] / 2.82~[3.78] | 6702107~[3405919] / 1700~[2800] / 120427000~[146612100] / 0 / 2.98~[4.65] | 2035816~[1594654] / 3000 / 168504800~[186865500] / 0 / 28.98~[36.97] | 9117057~[3054922] / 2400~[2900] / 199200900 / 0 / 11.22~[33.87] | 5955861~[2230639] / 2700~[3100] / 193075700 / 0 / 13.45~[28.67] |
| tbb queue mix:1 queues:per_priority structure:shared | 7623430 / 400.0 / 4300 / 7.26~[7.78] / 0.0029~[0.0071] | 8842626 / 400.0 / 141900~[224300] / 0.0050~[0.0119] / 29.25 | 3465424 / 1600~[1800] / 173100~[223500] / 0~[0.0046] / 57.98 | 2139151 / 2100 / 493400~[604500] / 0 / 76.90 | 1538294 / 2200 / 1224500~[2808100] / 0 / 88.52 | 1619427 / 2200 / 1713300~[2918100] / 0 / 89.62 | 1511862 / 2200 / 3866600~[5569700] / 0 / 80.44~[89.14] |
| tbb queue mix:1 queues:per_priority structure:per_producer | 8471839 / 400.0 / 14700 / 0.9587~[1.05] / 0.4017~[0.4876] | 8149716 / 400.0 / 16100~[44057800] / 0.0002~[0.0080] / 1.15~[1.69] | 7697565 / 400.0 / 46062400~[200018300] / 0~[0.0001] / 3.32~[3.95] | 6799476~[6390348] / 400.0 / 220600~[199985200] / 0 / 8.64~[12.30] | 5542890 / 400.0~[500.0] / 713300~[200023100] / 0 / 27.19~[32.84] | 4464773 / 500.0 / 1169200~[165974000] / 0 / 66.23~[75.58] | 3445805 / 500.0 / 1947700~[3718800] / 0 / 85.32 |
| tbb queue mix:1 queues:masked structure:per_producer | 6961919 / 500.0 / 1200~[2200] / 20.98~[32.36] / 0.0056~[0.0070] | 8381262 / 500.0 / 258500~[518300] / 0.0137~[0.0704] / 8.07~[12.41] | 8411332~[8001041] / 500.0 / 181200~[200000800] / 0.0000~[0.0025] / 7.58~[12.63] | 8416534 / 500.0 / 199997200 / 0 / 12.36~[13.30] | 6070309 / 500.0 / 70088800~[200006200] / 0 / 11.31~[13.11] | 6190560 / 500.0 / 74808900~[199937600] / 0 / 8.92~[13.11] | 6128088 / 500.0 / 38038800~[89142300] / 0 / 10.74~[12.59] |

```
bench/report.py --filter '^bm_(mpsc|tbb_q_mpsc)/.*mix:1/' --cols producers \
    --metrics items_per_second,realtime_p99_ns,low_p99_ns,miss_pct,stall_pct --rounds 3
```

**The control, every joblet `normal`.**

|  | producers 1 | producers 2 | producers 4 | producers 8 | producers 16 | producers 24 | producers 31 |
|---|---|---|---|---|---|---|---|
| joblet mix:0 structure:single_subtree | 14162161 / 2900 / 4.78~[8.16] / 0.7875~[0.8606] | 16845594 / 6800 / 0.0652~[0.1432] / 3.04 | 11867674~[11083863] / 92300~[143700] / 0.0003~[0.0256] / 4.45~[4.68] | 7793499~[7106805] / 143600~[198600] / 0 / 5.06 | 5205461 / 390800~[633300] / 0 / 5.67 | 5717914~[5438315] / 523100~[2257500] / 0 / 5.95 | 5433541 / 919800~[3928800] / 0 / 6.09 |
| joblet mix:0 structure:one_subtree | 14842510~[13989820] / 2900 / 3.28~[4.14] / 0.3306~[1.78] | 16778160 / 6800 / 0.0697~[0.4568] / 3.06~[3.32] | 12053708 / 138500~[607900] / 0.0012~[0.0013] / 4.25 | 7367629 / 157000~[648200] / 0 / 5.01 | 5076501 / 406800~[1002100] / 0 / 5.68 | 5567713 / 546100~[889700] / 0 / 6.03 | 5233143 / 3445600~[5352800] / 0 / 6.01 |
| joblet mix:0 structure:subtree_per_producer | 15033361 / 2900 / 4.87~[5.81] / 0.8088~[1.95] | 13534596 / 3700~[6100] / 0.0509~[0.0684] / 1.95~[2.62] | 8002578~[6225158] / 11100~[13000] / 0~[0.0018] / 2.68~[3.70] | 6718798~[4039048] / 12700~[14700] / 0 / 3.39~[3.62] | 2292748~[1966256] / 143090100~[198284400] / 0 / 31.61~[35.79] | 3074317~[2472774] / 97842100~[124287700] / 0 / 25.76~[28.83] | 7508564~[3223519] / 136186200~[147768300] / 0 / 14.35~[29.65] |
| tbb queue mix:0 queues:per_priority structure:shared | 7263706 / 400.0 / 13.94~[15.36] / 0.0016~[0.0042] | 11185803 / 800.0~[900.0] / 0.0348~[0.0616] / 0.0038~[0.0059] | 5290497~[4891369] / 76200~[200300] / 0~[0.0002] / 55.52~[59.55] | 3430227~[3247083] / 121800~[200300] / 0 / 68.08 | 2345609 / 271300~[367600] / 0 / 74.03 | 2421870 / 411800~[678900] / 0 / 76.84 | 2158799 / 2617400~[5272200] / 0 / 79.71 |
| tbb queue mix:0 queues:per_priority structure:per_producer | 8254882 / 400.0 / 2.94~[5.77] / 0.0025~[0.0183] | 8560535 / 731500~[4937000] / 0.0031~[0.0052] / 1.01~[1.50] | 8720542 / 600.0~[700.0] / 0~[0.0027] / 0.3375~[0.4792] | 8722690 / 600.0~[800.0] / 0 / 0.0222~[0.0705] | 7673068 / 4300~[4600] / 0 / 2.72~[3.46] | 5660255~[5216239] / 6100~[6500] / 0 / 27.38~[50.28] | 4149476~[3690916] / 8900~[9600] / 0 / 91.27 |
| tbb queue mix:0 queues:masked structure:per_producer | 6374082 / 400.0 / 45.20~[50.38] / 0.0032~[0.0035] | 8109921~[7545499] / 48400~[141900] / 0.1141~[0.3631] / 9.08~[10.24] | 8065856 / 136397500~[200008300] / 0~[0.0031] / 9.28~[10.90] | 8121583 / 136659100~[200009100] / 0 / 9.37~[9.95] | 7225856 / 1000~[1100] / 0 / 0.0360~[0.1593] | 6789697~[6070419] / 700.0~[1700] / 0 / 0.0533~[0.2000] | 6012543 / 2100~[2600] / 0 / 0.2370~[0.3579] |

```
bench/report.py --filter '^bm_(mpsc|tbb_q_mpsc)/.*mix:0/' --cols producers \
    --metrics items_per_second,p99_ns,miss_pct,stall_pct --rounds 3
```

**On Zen+ at `mix:1`, `single_subtree` beats `one_subtree` by 1.7% to 42.1% at every producer count.** Both beat the shared queue from 4 producers onward, where `tbb` `shared` drops to 1.51M items/s. The per-producer masked queue holds 6.07M to 8.42M items/s from 2 to 31 producers, ahead of `single_subtree` from 4 producers. At `mix:0`, `single_subtree` and `one_subtree` stay within 5.8% of each other and beat every queue up to 4 producers, before the per-producer queues take the lead at 8 producers.

### Both machines: N producers

Both machines show the same pattern: `single_subtree` removes the root-level cost from `one_subtree` on `mix:1` and stays within 6% of it on `mix:0` ([M1 Max](#m1-max-n-producers), [Zen+](#zen-n-producers)). On `mix:0`, joblet leads every queue across all producer counts on [the M1 Max](#m1-max-n-producers) and up to 4 producers on [Zen+](#zen-n-producers).

## What a level of domains costs and saves

**Result on Zen+: one domain per CCX cuts `stencil` traversal time by 17.6% to 35.8% and `random` by 16.7% to 20.7%.** On those two shapes, the domain level itself adds up to 26.3% when all subtrees share one domain. `independent` and `all_to_all` do not move. Mixed workloads shift from 2.2% faster to 2.5% slower at 16 threads, and from 1.1% faster to 3.9% slower at 32 threads. A steal costs 1.37ns more (+9.7%) in both domain layouts. On `stencil`, where `single_domain` trails a per-thread queue, one domain per CCX beats that queue by 5.6% to 80.6% in the same pass. On M1 Max, macOS does not pin threads to clusters, so `multi_ccx` stays close to `single_domain` on most shapes.

Each row mirrors a benchmark from [task_graph.md](task_graph.md), [priorities.md](priorities.md), or [one_operation.md](one_operation.md) across four arms:

* **`topology:single_domain`**: default `tree_t` with worker `i` on subtree `i`.
* **`topology:single_domain_grouped`**: default `tree_t` with workers on the same L3 placed on consecutive subtrees. Because pin order fills one thread per physical core first, this matches `single_domain` at 16 threads on Zen+, while at 32 threads CCX 0 holds workers 0 to 3 and 16 to 19. Domain trees require consecutive subtrees per domain, so this arm isolates the effect of thread-to-subtree order at 32 threads.
* **`topology:multi_one_domain`**: domain tree with all subtrees in one domain and grouped order. It pays the domain-level cost without any locality gain.
* **`topology:multi_ccx`**: domain tree with one domain per L3 and grouped order: four domains on Zen+ (4 subtrees each at 16 threads, 8 at 32). A write reaches the top masks only when an entire CCX transitions between empty and occupied.

The benchmark rows:

* **`bm_domain_graph`**: `bm_task_graph` at 16 and 32 threads across all four shapes, weights 0 and 64, `batched:0` (32768 nodes). Reports `traversal_us` / `miss_pct`.
* **`bm_domain_mix`**: `bm_priority_mix` at 16 and 32 threads across all three mixes. Reports `best_ns_per_op` / `max_retries`.
* **`bm_domain_steal`**: `bm_remove_steal` with two threads on one CCX (one fills, one steals all). Compares `single_domain`, `multi_one_domain`, and `multi_per_thread` (one domain per subtree) in `best_ns_per_op`.
* **`bm_tbb_q_graph_dag/queues:per_thread`**: per-thread queue baseline for `stencil` and `random` from [task_graph.md](task_graph.md) (requires `-compare_tbb`). Runs in the same pass as the four tree arms so cells compare directly.

### M1 Max: domains
<!-- machine: benchmark_m1_max.md -->

**Task graphs**, microseconds a traversal / `miss_pct`:

**`independent`**:

| | threads 4 | threads 8 |
|---|---|---|
| `single_domain`, weight 0 | 177.2 / 0.7050~[0.7580] | **96.33** / 1.95~[2.98] |
| `single_domain_grouped`, weight 0 | 177.9 / 0.7163 | 97.62 / 3.73~[4.75] |
| `multi_one_domain`, weight 0 | **176.0** / 0.7268 | 98.00 / 2.20~[2.42] |
| `multi_ccx`, weight 0 | 176.1 / 0.6723 | 97.71 / 2.02~[6.70] |
| `single_domain`, weight 64 | 1076 / 0.5044~[0.5948] | 560.2 / 2.63~[4.15] |
| `single_domain_grouped`, weight 64 | **1071** / 0.5133~[0.6052] | **559.2** / 3.13~[25.10] |
| `multi_one_domain`, weight 64 | 1074 / 0.5223~[0.6296] | 563.7 / 2.57~[5.56] |
| `multi_ccx`, weight 64 | 1079 / 0.4782~[0.6283] | 563.0 / 2.93~[3.52] |

**`stencil`**:

| | threads 4 | threads 8 |
|---|---|---|
| `single_domain`, weight 0 | **448.2~[492.8]** / 0.5025~[0.5939] | 699.7~[769.4] / 3.20~[13.64] |
| `single_domain_grouped`, weight 0 | 471.5~[504.8] / 0.5178~[0.5737] | 671.3~[730.4] / 4.66~[39.06] |
| `multi_one_domain`, weight 0 | 466.1 / 0.5343~[0.7050] | **666.8** / 2.97~[4.43] |
| `multi_ccx`, weight 0 | 479.5 / 0.6276~[0.6636] | 712.3 / 2.95~[7.49] |
| `single_domain`, weight 64 | 1092 / 0.5673~[0.7512] | 1020 / 4.59~[15.93] |
| `single_domain_grouped`, weight 64 | 1095 / 0.4367~[0.5399] | 892.1~[980.9] / 4.22~[61.50] |
| `multi_one_domain`, weight 64 | 1095 / 0.6444~[0.8385] | 954.4~[1045] / 6.37~[10.21] |
| `multi_ccx`, weight 64 | **1086** / 0.6482~[1.11] | **876.4~[1038]** / 4.60~[34.36] |

**`all_to_all`**:

| | threads 4 | threads 8 |
|---|---|---|
| `single_domain`, weight 0 | **17291~[28416]** / 30.17~[41.10] | 28339 / 81.95~[86.35] |
| `single_domain_grouped`, weight 0 | 28248 / 37.61~[41.97] | **28277** / 82.70~[98.00] |
| `multi_one_domain`, weight 0 | 20832~[30786] / 33.59~[43.54] | 28395 / 80.91 |
| `multi_ccx`, weight 0 | 24055~[27886] / 37.95 | 28525 / 80.13 |
| `single_domain`, weight 64 | 23839~[31161] / 31.79~[41.04] | 29058 / 79.80~[86.87] |
| `single_domain_grouped`, weight 64 | 27712~[33246] / 37.54 | 28710 / 81.56~[89.87] |
| `multi_one_domain`, weight 64 | **20426~[31387]** / 37.71 | 28747 / 85.04~[91.31] |
| `multi_ccx`, weight 64 | 22297~[25800] / 37.49 | **28569** / 82.80~[97.12] |

**`random`**:

| | threads 4 | threads 8 |
|---|---|---|
| `single_domain`, weight 0 | 1088 / 1.17~[1.41] | 2056 / 18.48~[24.89] |
| `single_domain_grouped`, weight 0 | 1102 / 0.9259~[1.43] | 2058 / 15.66~[49.19] |
| `multi_one_domain`, weight 0 | **1076** / 1.45~[1.65] | 2064 / 9.74~[24.83] |
| `multi_ccx`, weight 0 | **1076** / 1.24~[1.69] | **2048** / 19.61~[64.44] |
| `single_domain`, weight 64 | 1479 / 0.7176~[1.39] | 2236 / 16.24~[17.72] |
| `single_domain_grouped`, weight 64 | 1476 / 1.01~[1.43] | 2202 / 17.07~[59.42] |
| `multi_one_domain`, weight 64 | **1441** / 1.10~[1.37] | 2204 / 18.46~[35.99] |
| `multi_ccx`, weight 64 | 1442 / 1.16~[1.28] | **2200** / 20.97~[40.85] |

```
bench/report.py --filter '^bm_domain_graph/' --cols threads --metrics traversal_us,miss_pct --rounds 3 --markdown
```

**Mixed priorities**, nanoseconds an operation / `max_retries`:

|  | threads 4 | threads 8 |
|---|---|---|
| joblets:64 mix:0 topology:multi_ccx | 3.48 / 0 | 1.77 / 0 |
| joblets:64 mix:0 topology:multi_one_domain | 3.47 / 0 | 1.76 / 0 |
| joblets:64 mix:0 topology:single_domain | 3.47 / 0 | 1.76 / 0 |
| joblets:64 mix:0 topology:single_domain_grouped | 3.47 / 0 | 1.77 / 0 |
| joblets:64 mix:1 topology:multi_ccx | 68.51~[73.51] / 0 | 94.52 / 0 |
| joblets:64 mix:1 topology:multi_one_domain | 72.00 / 0 | 93.68 / 0 |
| joblets:64 mix:1 topology:single_domain | 57.11~[62.22] / 0 | 86.27 / 0 |
| joblets:64 mix:1 topology:single_domain_grouped | 59.25~[63.44] / 0 | 85.47 / 0 |
| joblets:64 mix:2 topology:multi_ccx | 74.37~[87.78] / 0 | 103.0 / 0 |
| joblets:64 mix:2 topology:multi_one_domain | 79.40~[84.39] / 0 | 103.3 / 0 |
| joblets:64 mix:2 topology:single_domain | 54.92~[66.71] / 0 | 82.69 / 0 |
| joblets:64 mix:2 topology:single_domain_grouped | 64.48 / 0 | 82.99 / 0 |

```
bench/report.py --filter '^bm_domain_mix/' --cols threads --metrics best_ns_per_op,max_retries --rounds 3 --markdown
```

**Steal**, nanoseconds a removal:

|  | topology multi_one_domain | topology multi_per_thread | topology single_domain |
|---|---|---|---|
| `bm_domain_steal` | 14.16 | 14.40 | 13.53 |

```
bench/report.py --filter '^bm_domain_steal/' --cols topology --metrics best_ns_per_op --rounds 5 --markdown
```

**On M1 Max, `multi_ccx` stays close to `single_domain` on `independent` and `random`, and cuts `stencil` time by 14.1% at 8 threads and weight 64.** macOS does not pin threads to clusters. `multi_domain` adds 8.6% on `mix:1` and 24.6% on `mix:2` at 8 threads, and adds 0.63ns to 0.87ns to a steal.

### Zen+: domains
<!-- machine: benchmark_zen_plus.md -->

**`independent`**, microseconds a traversal / `miss_pct`:

| | threads 16 | threads 32 |
|---|---|---|
| `single_domain`, weight 0 | **56.90~[69.60]** / 6.46~[9.10] | 55.80 / 71.00~[75.23] |
| `single_domain_grouped`, weight 0 | 64.20~[70.10] / 6.33~[8.92] | **51.50~[58.80]** / 78.31~[98.82] |
| `multi_one_domain`, weight 0 | 64.20~[73.20] / 8.42~[9.54] | 59.60 / 75.12~[81.98] |
| `multi_ccx`, weight 0 | 59.10~[67.90] / 5.98~[7.82] | 52.80 / 74.11~[84.73] |
| `single_domain`, weight 64 | 448.3 / 6.42~[11.34] | 289.0 / 88.54 |
| `single_domain_grouped`, weight 64 | 445.8 / 5.75~[11.03] | 288.2 / 87.65~[94.44] |
| `multi_one_domain`, weight 64 | 445.3 / 7.18~[10.22] | 247.6 / 86.12~[97.65] |
| `multi_ccx`, weight 64 | **442.4~[464.8]** / 6.54~[12.12] | **244.5** / 88.71 |

**`stencil`**:

| | threads 16 | threads 32 |
|---|---|---|
| `single_domain`, weight 0 | 621.9 / 4.79~[6.99] | 627.7 / 94.96 |
| `single_domain_grouped`, weight 0 | 636.8 / 4.24~[8.52] | 561.7 / 94.38 |
| `multi_one_domain`, weight 0 | 638.2 / 4.64~[7.16] | 709.7 / 93.74 |
| `multi_ccx`, weight 0 | **504.3** / 4.06~[5.54] | **403.0~[427.2]** / 94.58 |
| `single_domain`, weight 64 | 1078 / 4.90~[7.96] | 977.5 / 96.32 |
| `single_domain_grouped`, weight 64 | 1079 / 7.68~[30.81] | 902.1 / 88.11~[98.98] |
| `multi_one_domain`, weight 64 | 1108 / 5.63~[6.20] | 1108 / 96.43 |
| `multi_ccx`, weight 64 | **888.1~[935.7]** / 4.72~[4.99] | **631.3~[669.7]** / 95.25 |

**`all_to_all`**:

| | threads 16 | threads 32 |
|---|---|---|
| `single_domain`, weight 0 | 27980 / 95.26 | 21202 / 99.79 |
| `single_domain_grouped`, weight 0 | 28343 / 95.16 | 21379~[23466] / 99.15 |
| `multi_one_domain`, weight 0 | 27879 / 94.42 | 20977~[23571] / 99.78 |
| `multi_ccx`, weight 0 | **27680** / 93.70 | **20929~[39527]** / 99.75 |
| `single_domain`, weight 64 | 27062 / 96.07 | 21316 / 99.75 |
| `single_domain_grouped`, weight 64 | 27811 / 96.37 | 21174~[22287] / 99.85 |
| `multi_one_domain`, weight 64 | **26962** / 95.39 | 20849~[35691] / 99.75 |
| `multi_ccx`, weight 64 | 27073 / 95.14 | **20708~[35895]** / 99.80 |

**`random`**:

| | threads 16 | threads 32 |
|---|---|---|
| `single_domain`, weight 0 | 1939 / 24.88~[33.68] | 1639 / 96.33 |
| `single_domain_grouped`, weight 0 | 1931 / 18.90~[27.71] | 1591 / 89.64~[97.38] |
| `multi_one_domain`, weight 0 | 2008 / 19.31~[36.21] | 2004 / 97.10 |
| `multi_ccx`, weight 0 | **1558** / 19.02~[27.47] | **1313** / 95.51 |
| `single_domain`, weight 64 | 2401 / 23.90~[33.17] | 2021 / 97.26 |
| `single_domain_grouped`, weight 64 | 2373 / 22.52~[28.42] | 1956 / 98.45 |
| `multi_one_domain`, weight 64 | 2518 / 23.37~[35.73] | 2420 / 98.32 |
| `multi_ccx`, weight 64 | **2001** / 21.81~[31.94] | **1603** / 98.08 |

The four tables come from one command:

```
bench/report.py --filter '^bm_domain_graph/' --cols threads --metrics traversal_us,miss_pct --rounds 3 --markdown
```

**The mixed workload**, nanoseconds an operation / `max_retries`:

| | threads 16 | threads 32 |
|---|---|---|
| `single_domain`, `mix:0` | **1.03** / 0 | 0.7715 / 0 |
| `single_domain_grouped`, `mix:0` | 1.04 / 0 | 0.7732 / 0 |
| `multi_one_domain`, `mix:0` | 1.04 / 0 | 0.7747 / 0 |
| `multi_ccx`, `mix:0` | 1.04 / 0 | **0.7711** / 0 |
| `single_domain`, `mix:1` | 173.7 / 0 | 138.5 / 0 |
| `single_domain_grouped`, `mix:1` | 173.9 / 0 | **136.3** / 0 |
| `multi_one_domain`, `mix:1` | 209.7 / 0 | 169.5 / 0 |
| `multi_ccx`, `mix:1` | **169.9** / 0 | 137.0 / 0 |
| `single_domain`, `mix:2` | 182.9 / 0 | 141.0 / 0 |
| `single_domain_grouped`, `mix:2` | **182.7** / 0 | **138.9** / 0 |
| `multi_one_domain`, `mix:2` | 216.5 / 0 | 162.2 / 0 |
| `multi_ccx`, `mix:2` | 187.5 / 0 | 146.5~[159.3] / 0 |

```
bench/report.py --filter '^bm_domain_mix/' --cols threads --metrics best_ns_per_op,max_retries --rounds 3 --markdown
```

**The steal**, nanoseconds a removal:

| | `single_domain` | `multi_one_domain` | `multi_per_thread` |
|---|---|---|---|
| `bm_domain_steal` | **14.11** | 15.48 | 15.48 |

```
bench/report.py --filter '^bm_domain_steal/' --cols topology --metrics best_ns_per_op --rounds 5 --markdown
```

**Against the queue for each thread**, microseconds a traversal / `miss_pct`, measured on 2026-12-08
in a pass of its own. Every arm of the tree reads 4% to 10% slower here than in the tables above, so
read this table against itself only.

`stencil`:

| | threads 16 | threads 32 |
|---|---|---|
| `single_domain`, weight 0 | 637.3 / 3.67~[8.97] | 624.6 / 86.42~[98.46] |
| `single_domain_grouped`, weight 0 | 628.9 / 4.78~[8.73] | 546.7~[579.1] / 93.10~[99.49] |
| `multi_one_domain`, weight 0 | 608.5~[647.7] / 4.32~[6.68] | 711.3 / 95.35 |
| `multi_ccx`, weight 0 | **481.9~[522.9]** / 4.39~[5.00] | **393.9~[430.4]** / 92.30 |
| tbb queue, per_thread, weight 0 | 562.3~[593.3] / 0.2020~[1.16] | 2034~[65821] / 99.39 |
| `single_domain`, weight 64 | 1065 / 4.26~[9.14] | 991.0 / 97.86 |
| `single_domain_grouped`, weight 64 | 1082 / 4.14~[4.84] | 892.9 / 95.93 |
| `multi_one_domain`, weight 64 | 1109 / 7.43~[9.74] | 1102 / 95.77 |
| `multi_ccx`, weight 64 | **919.9** / 5.22~[6.08] | **656.1** / 91.36~[98.95] |
| tbb queue, per_thread, weight 64 | 974.0 / 0.4265~[1.89] | 1077~[33511] / 99.29 |

`random`:

| | threads 16 | threads 32 |
|---|---|---|
| `single_domain`, weight 0 | 1931 / 22.75~[30.77] | 1671 / 97.55 |
| `single_domain_grouped`, weight 0 | 1896 / 23.67~[28.01] | 1602 / 97.45 |
| `multi_one_domain`, weight 0 | 1997 / 21.25~[30.15] | 1989 / 96.91 |
| `multi_ccx`, weight 0 | **1542** / 19.21~[26.31] | **1292** / 96.67 |
| tbb queue, per_thread, weight 0 | 2643 / 4.68~[8.53] | 13709~[159900] / 99.75 |
| `single_domain`, weight 64 | 2409 / 21.20~[23.73] | 2031 / 98.10 |
| `single_domain_grouped`, weight 64 | 2357 / 23.20~[34.61] | 1951 / 98.20 |
| `multi_one_domain`, weight 64 | 2547 / 22.89~[27.05] | 2404 / 98.48 |
| `multi_ccx`, weight 64 | **2012** / 24.93~[28.54] | **1579** / 97.25 |
| tbb queue, per_thread, weight 64 | 2774 / 4.52~[10.40] | 4108~[396270] / 99.64 |

```
bench/report.py --filter '^bm_(domain_graph/.*shape:(1|3)/|tbb_q_graph_dag/queues:per_thread/threads:(16|32)/shape:(1|3)/)' --cols threads,queues --metrics traversal_us,miss_pct --rounds 3 --markdown
```

**One domain per CCX cuts `stencil` by 17.6% to 35.8% and `random` by 16.7% to 20.7%** against `single_domain` (and by 17.7% to 30.0% and 15.7% to 19.3% against `single_domain_grouped`). At 16 threads, both default arms use the same order and stay within 2.4%. At weight 0, the per-node gain is 3.59ns (`stencil`, 16t), 6.86ns (`stencil`, 32t), 11.6ns (`random`, 16t), and 9.95ns (`random`, 32t). The `TODO.md` bound from avoided shared-root writes is 2.38ns, 3.72ns, 5.92ns, and 6.60ns for those four cells. Thus domains save more than root writes alone; one likely source is scan order, because a domain scan wraps inside its own CCX before it crosses to another CCX.

**The extra level costs up to 6.1% at 16 threads and 22.8% to 26.3% at 32 threads**, measured by `multi_one_domain` against `single_domain_grouped` on `stencil` and `random` at both weights. One domain puts every cascade on two shared lines (domain mask and top mask) instead of one, so contention grows with thread count.

**`all_to_all` moves by at most 3.1% across all arms**, with 93.7% to 99.8% miss rate everywhere. **`independent` moves by at most 1.3% at 16 threads and weight 64.** At 32 threads and weight 64, that cell flips between two states across passes (here 244.5us and 247.6us for domain trees against 289.0us and 288.2us for default trees, but within 0.9% in an earlier pass), so treat it as no result. At weight 0, most cells have over 10% spread and are not readable.

**Mixed workloads change slightly, with a small loss at 32 threads.** `multi_ccx` beats `single_domain` on `mix:1` by 2.2% (16 threads) and 1.1% (32 threads), and trails on `mix:2` by 2.5% (16 threads) and 3.9% (32 threads). Across four passes, `multi_ccx` beat `single_domain` on 16-thread `mix:1` by 1.6% to 10.6%. `multi_one_domain` adds 15.0% to 22.4% on both mixes, so per-CCX domains recover almost all of the extra level's cost. As in the single-thread table, frequent priority transitions clear and set every level above the subtree. `mix:0` keeps one priority active and does not move.

**A steal costs 1.37ns more (+9.7%) in both domain layouts.** Both threads share a CCX, so cache traffic matches across all three arms and the scan adds the cost. The domain scan reads top mask, domain mask, and subtree mask in a dependent load chain that `single_domain` lacks, and keeps a data dependency from the top mask so the core does not speculatively load a contended domain mask. See [multi_domain_tree.md](../details/multi_domain_tree.md) for the scan details and AMD uProf cycle counts.

**One domain per CCX closes the `stencil` gap to the per-thread queue, and the domain level causes the gain rather than thread order.** At 16 threads in this pass, the queue measures 562.3us (weight 0) and 974.0us (weight 64). `single_domain` trails at 637.3us (+13.3%) and 1065us (+9.3%), as in [task_graph.md](task_graph.md#zen-shapes). `multi_ccx` beats the queue at 481.9us (-14.3%) and 919.9us (-5.6%). `single_domain_grouped` stays at 628.9us and 1082us, so thread order alone does not help. At 32 threads, the queue collapses to 2034~[65821]us and 1077~[33511]us, and `multi_ccx` beats its best round by 80.6% and 39.1%. On `random`, every tree arm already beats the queue at 16 threads, and `multi_ccx` leads by 41.7% at weight 0 (1542us against 2643us).

### Both machines: domains

[Zen+](#zen-domains) pins workers to CCXs, where `multi_ccx` cuts `stencil` by 17.6% to 35.8% and beats the per-thread queue. macOS does not pin threads to clusters on [the M1 Max](#m1-max-domains), so `multi_ccx` stays close to `single_domain` on `independent` and `random` and gains mainly on `stencil` at weight 64; see `TODO.md`.

## When a few workers share one subtree

**Result: on the M1, 2 or 4 workers on one subtree are slower than 1 worker per subtree on every shape at weight 0, by 5% to 5.1x.** They write the root less often (4 workers on 1 subtree at 4 threads write it almost never), but that reduction does not pay off on the M1. **On Zen+, where a group stays inside one CCX, `random` gains up to 9.9% at 32 threads and weight 64, and `stencil` gains 4.1% at 32 threads and weight 64.** `independent` slows down on both machines, by up to 7.2x on Zen+.

A narrow frontier empties each subtree every few operations, and each empty and refill writes a root mask that every core reads (measured in [How often the tree writes its root](task_graph.md#how-often-the-tree-writes-its-root)). Workers that share a subtree keep it non-empty longer and reduce root writes, at the cost of contention on the shared subtree and leaf cache lines. `bm_task_graph_alias` runs `bm_task_graph` (unbatched) with `group` adjacent workers per subtree and `threads / group` subtrees. **This row tests a static assignment**: any dynamic scheme that moves a thread between a shared and private subtree can gain no more than these aliased columns while aliased. See [the graveyard](../graveyard/shared_subtree_per_cluster.md).

**Adjacent workers share a subtree, not round-robin pairs.** The default map assigns worker `i` to subtree `i % subtrees`, which pairs distant workers, so this row maps `i / group` instead. On Zen+, the pin order fills one CCX before the next, so a group of 2 or 4 stays inside one CCX. **Groups stop at 4**: all workers on one structure is covered in [Oversubscription](scaling.md#oversubscription). Only joblet runs here because no rival has subtrees to share.

### M1 Max: aliasing
<!-- machine: benchmark_m1_max.md -->

**macOS does not pin threads, so a group lands on either P-cluster at random.** These cells reflect random placement rather than a group confined to one cluster.

Cells show `traversal_us` / `best_ns_per_op` / `miss_pct` / `thread_cv`:

| | group 1 | group 2 | group 4 |
|---|---|---|---|
| shape:0 threads:4 weight:0 | 176.5 / 5.39 / 0.7620 / 0.0023~[0.0060] | 485.9 / 14.83 / 1.37~[1.45] / 0.0019~[0.0379] | 644.2~[686.2] / 19.66~[20.94] / 0.7492 / 0.0104~[0.0189] |
| shape:0 threads:4 weight:64 | 1071 / 32.69 / 0.5942~[0.6904] / 0.0007~[0.0020] | 1121 / 34.22 / 1.51~[1.68] / 0.0111~[0.0190] | 1177 / 35.92 / 0.7565~[0.9419] / 0.0036~[0.0105] |
| shape:0 threads:8 weight:0 | 96.50 / 2.94 / 2.07~[5.96] / 0.0038~[0.0073] | 368.9~[662.2] / 11.26~[20.21] / 3.68~[4.49] / 0.0744~[0.1231] | 495.5~[927.2] / 15.12~[28.30] / 3.47~[3.81] / 0.0554~[0.2232] |
| shape:0 threads:8 weight:64 | 563.1 / 17.18 / 2.95~[4.20] / 0.0040~[0.0068] | 619.0~[992.8] / 18.89~[30.30] / 3.98~[5.50] / 0.0952~[0.2754] | 723.1~[1214] / 22.07~[37.04] / 5.04~[5.50] / 0.0284~[0.0561] |
| shape:1 threads:4 weight:0 | 480.0 / 14.65 / 0.4014~[0.7082] / 0.0083~[0.0232] | 944.6 / 28.83 / 0.6418~[0.8951] / 0.0205~[0.0232] | 897.6~[977.2] / 27.39~[29.82] / 0.6400~[0.8104] / 0.0107~[0.0163] |
| shape:1 threads:4 weight:64 | 1104 / 33.69 / 0.6836~[0.7921] / 0.0094~[0.0161] | 1501 / 45.80 / 0.5950~[0.7314] / 0.0120~[0.0128] | 1292~[1384] / 39.42~[42.24] / 0.7043~[0.8105] / 0.0115~[0.0159] |
| shape:1 threads:8 weight:0 | 682.0 / 20.81 / 2.86~[6.28] / 0.0241~[0.0464] | 1033~[1540] / 31.52~[46.98] / 5.90~[10.82] / 0.0358~[0.0767] | 1368~[2026] / 41.75~[61.84] / 2.55~[8.29] / 0.0410~[0.1251] |
| shape:1 threads:8 weight:64 | 963.3~[1015] / 29.40~[30.96] / 2.62~[41.77] / 0.0245~[0.0419] | 1609 / 49.10 / 4.03~[5.87] / 0.0958~[0.1570] | 1578~[2328] / 48.15~[71.05] / 3.04~[4.85] / 0.0369~[0.1043] |
| shape:2 threads:4 weight:0 | 21782~[25910] / 664.7~[790.7] / 35.90 / 0.0009~[0.0031] | 22647~[31028] / 691.1~[946.9] / 36.13~[39.94] / 0.0004~[0.0018] | 18598~[32667] / 567.6~[996.9] / 26.20~[35.26] / 0.0015~[0.0032] |
| shape:2 threads:4 weight:64 | 24843~[30098] / 758.1~[918.5] / 35.73~[37.53] / 0.0010~[0.0029] | 23411~[24902] / 714.4~[759.9] / 32.72~[40.02] / 0.0009~[0.0010] | 20210~[26323] / 616.7~[803.3] / 25.71~[28.97] / 0.0005~[0.0008] |
| shape:2 threads:8 weight:0 | 28319 / 864.2 / 77.69~[83.33] / 0.0058~[0.0091] | 28460 / 868.5 / 79.02~[84.88] / 0.0060~[0.0082] | 28402 / 866.7 / 79.03~[95.55] / 0.0049~[0.0095] |
| shape:2 threads:8 weight:64 | 28785 / 878.4 / 81.15~[91.01] / 0.0078~[0.0087] | 28794 / 878.7 / 81.07 / 0.0042~[0.0098] | 29150 / 889.6 / 79.40~[87.85] / 0.0063~[0.0083] |
| shape:3 threads:4 weight:0 | 1105 / 33.71 / 1.15~[1.47] / 0.0148~[0.0301] | 1426 / 43.50 / 1.21~[2.13] / 0.0091~[0.0348] | 1454 / 44.37 / 0.8890~[1.10] / 0.0124~[0.0221] |
| shape:3 threads:4 weight:64 | 1484 / 45.29 / 0.7689~[1.95] / 0.0061~[0.0232] | 1805 / 55.09 / 0.7528~[1.07] / 0.0053~[0.0233] | 1783 / 54.41 / 0.8348~[1.03] / 0.0074~[0.0147] |
| shape:3 threads:8 weight:0 | 2072 / 63.24 / 19.21~[61.79] / 0.0124~[0.0164] | 2194~[2563] / 66.95~[78.21] / 18.49~[52.68] / 0.0529~[0.0647] | 2177~[2888] / 66.42~[88.15] / 8.74~[69.92] / 0.0180~[0.0265] |
| shape:3 threads:8 weight:64 | 2216 / 67.63 / 11.97~[75.02] / 0.0099~[0.0179] | 2425~[2713] / 74.01~[82.79] / 15.86~[35.71] / 0.0222~[0.1227] | 3033 / 92.56 / 9.27~[33.23] / 0.0274~[0.0563] |

```
bench/report.py --filter 'bm_task_graph_alias/' --cols group \
    --metrics traversal_us,best_ns_per_op,miss_pct,thread_cv --rounds 3 --markdown
```

Root writes a node, `pub_root` plus `clear_root`, weight 0:

| shape, threads | group 1 | group 2 | group 4 |
|---|---:|---:|---:|
| `independent`, 4 | 0.0037 | 0.0019 | 0.0004 |
| `independent`, 8 | 0.0061 | 0.0053 | 0.0027 |
| `stencil`, 4 | 0.1305 | 0.0814 | **0.0002** |
| `stencil`, 8 | 0.1635 | 0.1388 | 0.0665 |
| `all_to_all`, 4 | 0.0439 | 0.0485 | 0.0464 |
| `all_to_all`, 8 | 0.1254 | 0.1379 | 0.1519 |
| `random`, 4 | 0.3361 | 0.1737 | **0.0002** |
| `random`, 8 | 0.4612 | 0.2907 | 0.1240 |

```
# no report.py line, for the reason the shape section's own cascade table gives
python3 make.py -build -bench -cascade_stats -config release
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph_alias/.*weight:0/.*manual_time$'
```

**Fewer root writes never pay for the shared cache lines on the M1.** At 4 threads, a group of 4 uses one subtree, so `stencil` and `random` drop to 0.0002 root writes per node (no cascade). Yet `stencil` slows by **1.87x** and `random` slows by **1.32x**. At 8 threads, `stencil` slows by 1.51x and 2.01x in exchange for 1.18x and 2.46x fewer root writes.

**`random` at 8 threads is the closest trade, and it still loses.** Root writes drop by 1.59x and 3.72x, while traversal time increases by **5.9% and 5.1%**.

**`independent` isolates the cost of shared cache lines**, because its root-write rate stays below 0.01 per node in every column. At weight 0, groups of 2 and 4 slow it by 2.75x and 3.65x at 4 threads, and by 3.82x and 5.13x at 8 threads. A payload reduces the relative cost: at weight 64, 8-thread cells slow by 1.10x and 1.28x, and 4-thread cells by 4.7% and 9.9%.

**`all_to_all` changes little.** The three columns stay within 0.5% at 8 threads, and group 4 is 15% faster at 4 threads, because edge contention dominates over the tree. See [shared_subtree_per_cluster.md](../graveyard/shared_subtree_per_cluster.md) for the disabled-deferral check.

### Zen+: aliasing
<!-- machine: benchmark_zen_plus.md -->

**Every group stays inside one CCX on Zen+ at both thread counts**: the pin order puts workers 0 to 3 on the first hardware threads of cores 0 to 3, and workers 16 to 19 on their second threads. These cells test whether intra-CCX placement reverses the M1 result.

Cells show `traversal_us` / `best_ns_per_op` / `miss_pct` / `thread_cv`:

| | group 1 | group 2 | group 4 |
|---|---|---|---|
| `independent`, threads 16, weight 0 | 57.40~[67.50] / 1.75~[2.06] / 5.57~[7.15] / 0.0363~[0.0633] | 202.0 / 6.16 / 3.73~[4.89] / 0.0395~[0.0691] | 411.9~[456.2] / 12.57~[13.92] / 3.01~[3.70] / 0.1797~[0.3288] |
| `independent`, threads 16, weight 64 | 430.3~[452.3] / 13.13~[13.80] / 3.00~[8.32] / 0.0018~[0.0371] | 469.3~[496.1] / 14.32~[15.14] / 6.33~[7.28] / 0.0164~[0.0615] | 581.9 / 17.76 / 5.90~[6.33] / 0.0380~[0.0728] |
| `independent`, threads 32, weight 0 | 55.40~[60.80] / 1.69~[1.86] / 20.35~[97.48] / 0.0157~[0.0302] | 134.7 / 4.11 / 20.85~[98.75] / 0.0189~[0.0206] | 273.2 / 8.34 / 24.47~[97.63] / 0.1120~[0.1216] |
| `independent`, threads 32, weight 64 | 290.8 / 8.87 / 45.13~[97.32] / 0.0029~[0.0033] | 303.5 / 9.26 / 44.81~[96.03] / 0.0202~[0.0270] | 332.6 / 10.15 / 44.39~[90.96] / 0.0162 |
| `stencil`, threads 16, weight 0 | 630.9 / 19.25 / 4.39~[7.11] / 0.0626~[0.0848] | 813.4 / 24.82 / 5.08~[16.49] / 0.0279~[0.0510] | 1026 / 31.30 / 3.82~[6.79] / 0.0290~[0.0553] |
| `stencil`, threads 16, weight 64 | 1058 / 32.30 / 3.70~[5.75] / 0.0492~[0.0588] | 1137 / 34.70 / 4.76~[6.54] / 0.0328~[0.0438] | 1285 / 39.22 / 3.80~[5.41] / 0.0291~[0.0548] |
| `stencil`, threads 32, weight 0 | 630.5 / 19.24 / 59.86~[99.41] / 0.0536~[0.0604] | 695.0 / 21.21 / 72.44~[98.84] / 0.0342~[0.0413] | 724.4~[779.3] / 22.11~[23.78] / 63.92~[94.98] / 0.0186~[0.0247] |
| `stencil`, threads 32, weight 64 | 980.8 / 29.93 / 72.70~[97.00] / 0.0460~[0.0538] | 971.6 / 29.65 / 59.51~[96.48] / 0.0295~[0.0316] | 940.5 / 28.70 / 66.60~[96.91] / 0.0143~[0.0168] |
| `all_to_all`, threads 16, weight 0 | 28808 / 879.1 / 95.17 / 0.0150~[0.0212] | 29027 / 885.8 / 95.66 / 0.0149~[0.0276] | 29555 / 901.9 / 95.83 / 0.0247~[0.0346] |
| `all_to_all`, threads 16, weight 64 | 27276 / 832.4 / 96.01 / 0.0137~[0.0255] | 27476 / 838.5 / 96.64 / 0.0155~[0.0223] | 27909 / 851.7 / 96.84 / 0.0210~[0.0342] |
| `all_to_all`, threads 32, weight 0 | 21302 / 650.1 / 99.24 / 0.0165~[0.0243] | 21838 / 666.4 / 99.30 / 0.0160~[0.0266] | 22611 / 690.0 / 99.31 / 0.0259~[0.0348] |
| `all_to_all`, threads 32, weight 64 | 21177~[23559] / 646.2~[718.9] / 99.64 / 0.0183~[0.0273] | 21672~[23653] / 661.4~[721.8] / 99.32 / 0.0178~[0.0523] | 22464 / 685.5 / 99.43 / 0.0206~[0.0397] |
| `random`, threads 16, weight 0 | 1922 / 58.64 / 22.62~[32.68] / 0.0388~[0.0518] | 1882 / 57.44 / 23.17~[32.49] / 0.0236~[0.0425] | 1959 / 59.79 / 24.46~[34.47] / 0.0247~[0.0311] |
| `random`, threads 16, weight 64 | 2361 / 72.04 / 26.92~[33.62] / 0.0322~[0.0442] | 2251 / 68.71 / 27.23~[35.36] / 0.0220~[0.0411] | 2178 / 66.46 / 22.13~[34.07] / 0.0177~[0.0329] |
| `random`, threads 32, weight 0 | 1657 / 50.57 / 79.14~[97.36] / 0.0447~[0.0782] | 1621 / 49.48 / 69.73~[98.87] / 0.0464~[0.0506] | 1624 / 49.57 / 69.09~[97.09] / 0.0288 |
| `random`, threads 32, weight 64 | 2029 / 61.92 / 97.29 / 0.0460~[0.0691] | 1888 / 57.62 / 85.14~[99.19] / 0.0420~[0.0476] | 1828 / 55.79 / 76.18~[97.83] / 0.0209~[0.0290] |

```
bench/report.py --filter 'bm_task_graph_alias/' --cols group \
    --metrics traversal_us,best_ns_per_op,miss_pct,thread_cv --rounds 3 --markdown
```

**`independent` isolates the cost of shared cache lines**, as on the M1. At weight 0, groups of 2 and 4 slow it by 3.52x and 7.18x at 16 threads, and by 2.43x and 4.93x at 32 threads. At weight 64, the overhead drops to 9.1% and 35.2% at 16 threads, and 4.4% and 14.4% at 32 threads.

**`stencil` slows down at 16 threads and gains at 32 threads with a payload.** At weight 0, groups of 2 and 4 slow it by 1.29x and 1.63x at 16 threads, and by 10.2% and 14.9% at 32 threads. At weight 64, it slows by 7.5% and 21.5% at 16 threads, and speeds up by **0.9% and 4.1%** at 32 threads.

**`random` is the shape that gains from intra-CCX groups.** At 16 threads and weight 0, groups stay within 2.1% of 1 worker per subtree. In all other cases, groups are faster: **2.2% and 2.0%** at 32 threads weight 0, 4.7% and 7.8% at 16 threads weight 64, and **6.9% and 9.9%** at 32 threads weight 64. On the M1, the same row at 8 threads is 5.9% and 5.1% slower.

**`all_to_all` changes little**: within 2.6% at 16 threads and 2.5% to 6.1% slower at 32 threads, because edge contention dominates.

Only joblet runs here, so [the two Zen+ machine states](../benchmark_zen_plus.md#what-this-machine-does-to-a-number) do not affect this table.

Root writes per node (`pub_root` plus `clear_root`, mean of two processes):

| shape, threads, weight | group 1 | group 2 | group 4 |
|---|---:|---:|---:|
| `independent`, 16, 0 | 0.0091 | 0.0056 | 0.0035 |
| `independent`, 16, 64 | 0.0059 | 0.0070 | 0.0033 |
| `independent`, 32, 0 | 0.0224 | 0.0241 | 0.0162 |
| `independent`, 32, 64 | 0.0175 | 0.0332 | 0.0185 |
| `stencil`, 16, 0 | 0.1559 | 0.1483 | 0.1040 |
| `stencil`, 16, 64 | 0.2008 | 0.1750 | 0.1218 |
| `stencil`, 32, 0 | 0.2625 | 0.1992 | 0.1250 |
| `stencil`, 32, 64 | 0.3449 | 0.2435 | 0.1524 |
| `all_to_all`, 16, 0 | 0.2810 | 0.3212 | 0.3268 |
| `all_to_all`, 16, 64 | 0.3230 | 0.3994 | 0.4431 |
| `all_to_all`, 32, 0 | 2.3303 | 2.6282 | 3.3537 |
| `all_to_all`, 32, 64 | 2.2935 | 2.6299 | 3.2576 |
| `random`, 16, 0 | 0.4617 | 0.3410 | **0.2134** |
| `random`, 16, 64 | 0.5069 | 0.3601 | 0.2239 |
| `random`, 32, 0 | 0.6518 | 0.4820 | **0.3090** |
| `random`, 32, 64 | 0.7264 | 0.5228 | 0.3368 |

```
# no report.py line, for the reason the shape section's own cascade table gives
python3 make.py -build -bench -compare_wc -compare_tbb -cascade_stats -isa v3 -config release -compiler vs2026-clang
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph_alias/.*manual_time$'
```

**The two processes agree within 1.5% on every `random` cell and every `stencil` row except one.** `stencil` at 32 threads weight 64 varies by 3.9% to 13.7%, and `all_to_all` by up to 14.8%. `independent` writes the root fewer than 0.04 times per node and varies by up to 48%; read it for order of magnitude only.

**On `random` at 32 threads, the gain matches the root writes that the group removes.** At weight 0, groups of 2 and 4 remove 0.170 and 0.343 root writes per node and speed up traversal by 1.09ns and 1.00ns per node. **At 16 threads, the same cut does not pay off**: groups of 2 and 4 remove 0.121 and 0.248 root writes per node, while traversal is 1.20ns faster for group 2 and 1.15ns slower for group 4. At 16 threads, shared-line contention roughly cancels the saved root writes.

**`stencil` removes few root writes at 16 threads**: 5% and 33% fewer at weight 0, while time rises by 5.57ns and 12.05ns per node. At 32 threads, groups cut root writes by 1.32x and 2.10x at weight 0 and by 1.42x and 2.26x at weight 64, where `stencil` gains.

**`all_to_all` writes the root more often in a group**, by 13% and 44% at 32 threads weight 0. The cause is not measured.

**CPU counters split the 32-thread discount into two factors.** AMD uProf, per node, summed over all cores (mean of two processes; `ns a node` is the process mean, not `best_ns_per_op`):

| shape, threads | group | ns a node | write to a line held Shared (`ChangeToX`) | fill from a remote CCX |
|---|---:|---:|---:|---:|
| `random`, 16 | 1 | 63.99 | 1.281 | 2.850 |
| | 2 | 64.64 | 2.048 | 2.748 |
| | 4 | 65.54 | 2.433 | 2.640 |
| `random`, 32 | 1 | 76.43 | 1.723 | 3.214 |
| | 2 | 73.53 | 2.098 | 3.054 |
| | 4 | 71.50 | 2.376 | 2.896 |
| `stencil`, 16 | 1 | 23.42 | 1.065 | 0.956 |
| | 2 | 32.10 | 2.236 | 1.061 |
| | 4 | 39.86 | 2.856 | 1.092 |
| `stencil`, 32 | 1 | 32.97 | 1.191 | 1.364 |
| | 2 | 34.41 | 1.839 | 1.371 |
| | 4 | 36.06 | 2.275 | 1.369 |

The two processes agree within 1.4% on every `ChangeToX` cell and within 4% on every remote fill cell.

* **A group adds about half as many shared-line writes per node at 32 threads.** `ChangeToX` counts writes to a cache line held in Shared state, which tracks shared subtree and leaf lines as they change hands. Groups of 2 and 4 add 0.767 and 1.152 per node on `random` at 16 threads against 0.375 and 0.653 at 32 threads (0.49x and 0.57x). On `stencil`, they add 1.171 and 1.791 at 16 threads against 0.648 and 1.084 at 32 threads (0.55x and 0.61x).
* **Each added write also costs about half as much at 32 threads.** `stencil` gives a clean estimate because groups remove few root writes there. Added time per node plus saved root writes (at [the probe's first-write price](task_graph.md#zen-write-probe)) equal 8.94ns and 18.20ns at 16 threads, and 2.88ns and 6.22ns at 32 threads. Divided by added writes, that gives 7.6ns and 10.2ns per write at 16 threads against 4.4ns and 5.7ns at 32 threads (0.58x and 0.56x). The write probe shows a similar ratio between widths: 0.67 on `stencil` and 0.52 on `random`. The cause of the lower per-write cost at 32 threads is not measured.
* **Remote fills drop with a group on `random`, not on `stencil`**: down by 0.21 per node at 16 threads and 0.32 at 32 threads on `random`, where groups remove the most root writes. On `stencil`, remote fills rise by 0.11 and 0.14 at 16 threads and stay within 0.01 at 32 threads. Group lines stay inside one CCX, whereas the root line crosses CCXs.
* **`random` at 32 threads cannot be priced from process means**, because its mean (76.43ns) sits far above its best traversal (56.72ns), so the tail dominates the cell.

```
# no report.py line: AMD uProf reads the PMU from outside the suite, one benchmark point a process
AMDuProfPcm -r
AMDuProfPcm -i <set>.conf -a --per-core -C -d 14 -O <dir>   # start this first, workload beside it
./build/bin/joblet_bench '--benchmark_filter=bm_task_graph_alias/threads:16/shape:3/weight:0/group:2/manual_time$' \r
    --benchmark_min_time=3 --v=2
```

The event set is `PMCx076` (cycles), `PMCx0C0` (retired instructions), `PMCx043` masks 02 and 10, `PMCx060` mask 08, and `PMCx0AF` mask 40, in user mode only. `--v=2` logs every iteration-search run in Google Benchmark; sum those counts and multiply by 32769 to get the window node count. **`PMCx043` mask 02 (fill from another core in this CCX) does not repeat reliably here** and is omitted: two processes read 7.84 and 15.27 per node while instructions moved with it. Idle workers poll the masks and trigger cache fills, whereas `ChangeToX` counts writes only and stays stable.

### Both machines: aliasing

- **`independent` slows down on both machines**: [2.75x to 5.13x on the M1](#m1-max-aliasing) and [2.43x to 7.18x on Zen+](#zen-aliasing) at weight 0. Shared lines cost more than the few root writes they save.
- **`random` moves in opposite directions**: [5.9% and 5.1% slower at 8 threads on the M1](#m1-max-aliasing) against [6.9% and 9.9% faster at 32 threads weight 64 on Zen+](#zen-aliasing). The M1 cannot confine a group to one cluster while Zen+ keeps it in one CCX, so the two results test different placements.
- **Root-write reduction alone does not decide the result.** On `random`, the M1 cuts root writes by [1.59x and 3.72x at 8 threads](#m1-max-aliasing) and slows down, while Zen+ cuts them by [1.35x and 2.11x at 32 threads](#zen-aliasing) and speeds up. The cost of shared lines decides the outcome.
