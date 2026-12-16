# Benchmarks: latency

This document reports per-operation latency distributions rather than means, and measures single-hop latency on a serial dependency chain with one ready node. Each question has one subsection per machine and one subsection that compares both machines. See [priorities.md](priorities.md#how-long-urgent-work-waits) for urgent-work latency under priority dispatch.

[benchmark.md](../benchmark.md) explains how to read a cell. The platform documents describe [the M1 Max](../benchmark_m1_max.md#the-machine) and [Zen+](../benchmark_zen_plus.md#the-machine). **Do not compare a number in one machine's subsection with a number in the other's**: the two clocks differ in resolution by 2.4x.

| question | M1 Max | Zen+ |
|---|---|---|
| [Latency and the tail](#latency-and-the-tail) | [joblet's p99 stays at 14ns to 15ns over 8 threads](#m1-max-tail) | [26ns at 32 threads, p99/p50 1.13](#zen-tail) |
| [One hop of a chain](#one-hop-of-a-chain) | [every arm that spins loses; joblet p99 is 1292ns at 8 threads](#m1-max-chain) | [same; 3500ns at 32 threads](#zen-chain) |

## Latency and the tail

**Result: joblet has the lowest p99 in every column from two threads up on both machines, and keeps p99 within 1.6x of p50 at every thread count.** Every rival arm's p99 grows by multiples as threads increase. The per-thread queue wins the median on the M1, but not on Zen+.

`bm_scaling_latency` runs the steady-state workload and reports a latency distribution instead of a mean. A mean hides stalls that break a frame budget: 23ns per op with a 40us stall once per window has the same mean as a steady 23ns.

**Each percentile covers a batch of 64 operations, not one operation**, because of clock resolution. One operation takes less than half a `steady_clock` tick on both machines, whereas 64 operations span multiple ticks. Each sample averages 64 consecutive ops, which smooths out isolated single-op blips while preserving stalls that a caller feels. Read p99 as "the worst 1% of 64-op runs". All rows use weight 0, 64 items per thread, and `--rounds 1` (the minimum of several maximums is not a true maximum).

**Work Contracts includes multi-thread rows here even though `bm_wc_scaling_local` omits them.** Throughput rows sum counts across threads, which uneven windows distort. Here, each percentile measures one thread's own 64-op runs. Because `thread_cv` on Work Contracts reaches 0.55 on the M1 (against 0.020 for joblet), read their numbers as the latency one worker observes.

**Treat p50 and p99 as scheduler measurements, and p99.9 and max as upper bounds that include OS preemption.** Tails shift across runs while p50 stays stable, and they do not scale monotonically with thread count. Any worker can lose its core for an OS quantum. The harness barrier now blocks Google Benchmark's main thread, so other outliers come from the OS.

### M1 Max: tail
<!-- machine: benchmark_m1_max.md -->

Here `steady_clock` uses `mach_absolute_time`, **with a 41.67ns tick and about 15.7ns read cost** against an operation of about 16ns. Table values are `p50 / p99` in nanoseconds:

| threads | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| joblet | 13 / **14** | **13** / **14** | **13** / **14** | 13 / **14** | 13 / **14** | 13 / **14** | 13 / **14** | 13 / **15** |
| tbb, one shared queue | **11** / 15 | 143 / 654 | 183 / 736 | 516 / 952 | 703 / 1221 | 1171 / 1597 | 1447 / 2730 | 2257 / 4277 |
| tbb, queue per thread | **11** / 16 | 14 / 31 | 14 / 39 | **12** / 35 | **12** / 35 | **12** / 35 | **12** / 40 | **12** / 41 |
| tbb, queue per priority | 14 / 18 | 16 / 26 | 19 / 45 | 22 / 42 | 26 / 42 | 30 / 52 | 33 / 79 | 35 / 84 |
| tbb, q per priority, masked | 20 / 24 | 20 / 26 | 20 / 44 | 20 / 39 | 20 / 36 | 20 / 41 | 20 / 69 | 20 / 70 |
| tbb, tasks | 28 / 32 | 29 / 31 | 29 / 34 | 29 / 31 | 29 / 34 | 29 / 34 | 30 / 34 | 29 / 35 |
| wc, subtree 512 | 39 / 42 | 39 / 223 | 39 / 480 | 40 / 648 | 42 / 991 | 76 / 1162 | 63 / 1436 | 78 / 1873 |
| wc, chart | 29 / 34 | 29 / 230 | 30 / 234 | 30 / 314 | 30 / 315 | 31 / 357 | 31 / 352 | 31 / 376 |

`p99.9 / max`, the maximum in microseconds:

| threads | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| joblet | 42.0 / 0.5 | 27.0 / 0.8 | 17.0 / 0.9 | 16.0 / 0.8 | 16.0 / 8.5 | 16.0 / 1.4 | 20.0 / 3.8 | 25.0 / 16.4 |
| tbb queue, shared | 38.0 / 0.6 | 807 / 1.6 | 1027 / 2.5 | 1329 / 2.0 | 1592 / 5.0 | 2431 / 7.7 | 4197 / 10.1 | 5733 / 8.2 |
| tbb queue, per_thread | 20.0 / 0.4 | 41.0 / 3.8 | 58.0 / 0.9 | 57.0 / 0.8 | 62.0 / 0.8 | 59.0 / 1.4 | 63.0 / 24.0 | 61.0 / 3.3 |
| tbb queue, per_priority | 87.0 / 0.3 | 64.0 / 0.8 | 74.0 / 0.7 | 72.0 / 0.8 | 73.0 / 0.8 | 84.0 / 1.9 | 130 / 13.1 | 162 / 5.2 |
| tbb queue, masked | 124 / 0.7 | 107 / 0.8 | 70.0 / 0.9 | 65.0 / 0.8 | 65.0 / 0.8 | 70.0 / 1.6 | 72.0 / 11.7 | 93.0 / 5.8 |
| tbb, tasks | 152 / 2.4 | 113 / 1.8 | 130 / 2.0 | 110 / 1.6 | 62.0 / 23.4 | 61.0 / 2.1 | 100 / 5.1 | 132 / 2.5 |

```
bench/report.py --filter '(bm_scaling_latency|bm_tbb_q_latency|bm_tbb_task_latency|bm_wc_latency)/.*weight:0/' \
    --cols threads --metrics p50_ns,p99_ns,p999_ns,max_ns,thread_cv --rounds 1
```

The table omits `p99.9` and `max` for Work Contracts only for width: they span 140ns to 4.0us and 0.4us to 65.6us. Joblet's maximum stays between 0.5us and 16.4us.

**Joblet's p99 stays at 14ns from one to seven threads and 15ns at eight threads.** Every other arm grows by multiples:

| | p99, one thread to eight | growth |
|---|---|---|
| joblet | 14 to 15ns | **1.1x** |
| tbb, one shared queue | 15 to 4277ns | 285x |
| tbb, queue per thread | 16 to 41ns | 2.6x |
| tbb, queue per priority | 18 to 84ns | 4.7x |
| tbb, q per priority, masked | 24 to 70ns | 2.9x |
| tbb, tasks | 32 to 35ns | 1.1x |
| wc, subtree 512 | 42 to 1873ns | 45x |
| wc, chart | 34 to 376ns | 11x |

*No separate command: ratios come from the first table.*

A scan-and-CAS structure could easily suffer a wide p99 under eight threads, as the rival arms do. Instead, joblet keeps p50 flat at 13ns while aggregate throughput climbs 7.53x.

**The per-thread queue wins the median at eight threads (12ns against 13ns)** because a local FIFO pop does less work than a tree descent. It loses p99 at 41ns against 15ns (p99/p50 of 3.4x against 1.15x), so median-based budgets underestimate its tail.

**`masked` keeps its median flat, not its tail.** Its p50 stays at 20ns across all thread counts because a local hit skips the mask. Its p99 still grows 2.9x (against 4.7x for `per_priority`, 70ns vs 84ns at eight threads), and exceeds `per_thread` from five threads up.

**Work Contracts' tails are one to two orders of magnitude wider.** `subtree:512` trails `chart` at three threads and from five threads up, which reverses their steady-state order, because deeper trees add more levels where a `select` can lose a CAS race and retry. On `chart`, p50 stays at 29ns (1-2 threads) and 30ns to 31ns (4-8 threads), matching the hint drift shown in [wc_chart.md](calibration.md#work-contracts-published-chart).

### Zen+: tail
<!-- machine: benchmark_zen_plus.md -->

Add to dispatch on a saturated pool, `p50 / p99 / p999` in nanoseconds:

| | 1 | 4 | 16 | 24 | 32 |
|---|---|---|---|---|---|
| joblet | **15** / **17** / **34** | **15** / **17** / **46** | **15** / **23** / **43** | **23** / **25** / **48** | **23** / **26** / **54** |
| tbb, one shared queue | 23 / 29 / 46 | 373 / 446 / 843 | 6634 / 10212 / 12604 | 6160 / 46320 / 46320 | 6027136 / 6027136 / 6027136 |
| tbb, queue per thread | 23 / 32 / 50 | 23 / 39 / 57 | 23 / 84 / 128 | 28 / 92 / 137 | 29 / 89 / 120 |
| tbb, queue per priority | 23 / 35 / 67 | 35 / 50 / 84 | 68 / 167 / 262 | 165 / 237 / 304 | 1717 / 2095 / 3548 |
| tbb, queue masked | 35 / 46 / 73 | 35 / 54 / 103 | 37 / 90 / 126 | 50 / 112 / 146 | 53 / 121 / 156 |
| tbb, tasks | 60 / 98 / 132 | 60 / 76 / 153 | 60 / 110 / 181 | 98 / 118 / 167 | 100 / 118 / 171 |
| work contracts, subtree 512 | 53 / 57 / 101 | 54 / 145 / 214 | 87 / 1137 / 1531 | 226 / 1146 / 1703 | 406 / 1146 / 1885 |
| work contracts, chart | 50 / 73 / 164 | 40 / 112 / 195 | 96 / 650 / 787 | 154 / 642 / 832 | 240 / 659 / 1012 |

```
bench/report.py --filter '(bm_scaling_latency|bm_tbb_q_latency|bm_tbb_task_latency|bm_wc_latency)/.*threads:(1|2|4|8|16|24|32)/weight:0/' --cols threads --metrics p50_ns,p99_ns,p999_ns,max_ns,thread_cv --rounds 1
```

The table omits `max_ns`: every arm hits 0.5us to 6.0us at one thread from OS events. At 32 threads, maximums reach 532us for joblet, 501us for `tbb::task_group`, and 6.0ms for the shared queue. On the shared queue at 32 threads, p50, p99, and p999 all reflect one stalled sample in [Zen+'s bad state](../benchmark_zen_plus.md#what-this-machine-does-to-a-number) and are not quotable.

**Joblet wins p50, p99, and p999 in every column.** At one and four threads, p50 is 15ns, p99 is 17ns, and p999 is 34ns and 46ns. At 32 threads, p99 is **26ns against a p50 of 23ns** (a **1.13x** ratio), against 3.1x for `per_thread`, 2.8x for Work Contracts default, 2.3x for `masked`, and 1.2x for `per_priority` on numbers 70x larger. **At 32 threads, joblet's p999 (54ns) beats every other arm's p99**, and is 34.9x lower than Work Contracts' default p999.

**The per-thread queue never wins the median on Zen+**: 23ns against 15ns at one thread, and 29ns against 23ns at 32 threads. Its p99 climbs from 32ns to 89ns, while joblet climbs from 17ns to 26ns.

**`masked` stabilizes the median, not the tail.** Its p50 stays between 35ns and 53ns (while `per_priority` climbs from 23ns to 1717ns), but its p99 climbs from 46ns to 121ns because empty queues make individual pops much slower.

**The shared queue and `per_priority` collapse**, matching the throughput table: `per_priority` p50 jumps 74.7x from one to 32 threads, with a 3.5us p999.

**Work Contracts' tails track tree depth.** At `subtree:512`, p50 grows from 53ns to 406ns and p999 grows from 101ns to 1885ns (p999/p50 widens from 1.9x to 4.6x). `chart` stays lower because depth 0 shortens the common path, while its 1012ns p999 reflects misses that walk across trees.

### Both machines: tail

- **Joblet keeps p99 close to p50 on both machines**: [1.15x at 8 threads on the M1](#m1-max-tail) and [1.09x to 1.13x at 32 threads on Zen+](#zen-tail). Every other arm's p99 grows sharply with thread count.
- **The per-thread queue wins p50 on the M1 and loses it on Zen+**: [12ns vs 13ns at 8 threads](#m1-max-tail), against [29ns vs 23ns at 32 threads](#zen-tail). It loses p99 on both machines.
- **`masked` fixes p50 but not p99 on both machines**, and Work Contracts' tails widen with tree depth on both.

## One hop of a chain

**Result: on a serial chain with one ready node at a time, every scheduler whose idle workers spin degrades as threads increase on both machines, while `tbb::flow::graph` (whose idle workers block) stays flat.** This penalty belongs to the spin-retry loop, not to one data structure. Deferred leaf clear hurts joblet's tail here; callers that run sparse chains can disable it with `k_defer_cached_leaf_clear`.

`bm_task_graph_chain` runs a 2048-node chain with in-degree 1, so only one node is ready at any moment. Each predecessor records `issued_ns` right before calling `add` for its successor (the same method as [How long urgent work waits](priorities.md#how-long-urgent-work-waits)), and the successor records `now_ns() - issued_ns`. Each hop takes hundreds of nanoseconds, so one sample measures one hop rather than a batch. The trailing slash in `bm_task_graph_chain/` excludes `bm_task_graph` rows.

`bm_tbb_graph_chain` runs the same chain on `tbb::flow::graph`. Because the graph submits the successor after a node body returns, each body stamps `issued_ns` at its own return, so it omits runtime overhead between bodies. **Treat the TBB numbers as a lower bound rather than a direct match for joblet's full submission time.**

**The queue rows isolate the spin effect.** They run `worker_team_t` directly and spin on pop misses just as joblet spins on `try_remove`. Every arm that spins slows down as threads increase, which proves the tail comes from idle consumers that continuously poll shared cache lines while one active worker updates them.

**Deferred leaf clear hurts joblet on this workload.** With one ready node, every removal empties its leaf. Deferral leaves the subtree bit set for a context that may not add again soon, which sends other workers into an empty leaf. **`masked` suffers most**: almost every queue is empty at all times, so idle workers loop through clear and restore with two read-modify-writes on a shared word per poll. Joblet's masks walk up only as far as the empty level.

**This row tests caller behavior.** `try_remove` exposes a retry contract; callers that spin pay this cost, while callers that park idle workers avoid it. Closed-population benchmarks hide this cost because workers always find work. **Ignore `max_ns` here**: it varies by orders of magnitude across rounds and carries spread flags on almost every cell. Focus on p50 and p99.

### M1 Max: chain
<!-- machine: benchmark_m1_max.md -->

`p50 / p99` in nanoseconds:

| threads | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| joblet | 42.00 / 42.00 | 125.0 / 541.0 | 167.0 / 625.0 | 292.0~[417.0] / 750.0 | 334.0~[375.0] / 875.0 | 334.0 / 1000 | 375.0 / 1084 | 417.0 / 1292 |
| tbb queue, shared | 41.00 / 42.00 | 166.0 / 708.0 | 167.0 / 583.0~[625.0] | 375.0 / 666.0~[708.0] | 375.0 / 709.0~[792.0] | 375.0~[416.0] / 709.0~[834.0] | 417.0 / 792.0~[917.0] | 458.0 / 834.0~[917.0] |
| tbb queue, per_thread | 41.00 / 42.00 | 166.0 / 666.0 | 167.0~[291.0] / 584.0~[625.0] | 292.0~[375.0] / 667.0~[750.0] | 375.0 / 750.0 | 375.0 / 750.0 | 416.0 / 834.0 | 417.0 / 917.0 |
| tbb queue, per_priority | 42.00 / 42.00 | 167.0 / 667.0 | 167.0 / 583.0 | 375.0 / 750.0 | 416.0 / 750.0 | 417.0 / 750.0~[791.0] | 417.0 / 833.0 | 417.0 / 875.0 |
| tbb queue, masked | 42.00 / 83.00 | 250.0 / 917.0 | 250.0~[292.0] / 1042~[1166] | 375.0~[791.0] / 1166 | 875.0 / 1250 | 1000 / 1250 | 1000 / 1292 | 750.0 / 1250 |
| tbb, flow graph | 42.00 / 83.00 | 42.00 / 84.00~[125.0] | 42.00 / 125.0 | 42.00 / 125.0~[166.0] | 42.00 / 125.0 | 42.00 / 167.0 | 42.00 / 166.0 | 42.00 / 167.0 |

```
bench/report.py --filter 'bm_(task_graph_chain|tbb_graph_chain|tbb_q_graph_chain)/' --cols threads \
    --metrics p50_ns,p99_ns,p999_ns,max_ns --rounds 3 --markdown
```

**One clock tick is 42ns here, and every arm sits at that floor at one thread**, so the sweep isolates contention cost. Joblet's median rises from 42ns to 334ns at five threads and 417ns at eight threads, matching the three plain queues. **p99 separates the arms**: joblet reaches 1292ns against 834ns to 917ns for the plain queues. **`masked` is worst**, with medians of 750ns to 1000ns across five to eight threads (1.8x to 2.7x above the plain queues). At eight threads, contention adds about 375ns on joblet and the plain queues, and about 708ns on `masked`.

### Zen+: chain
<!-- machine: benchmark_zen_plus.md -->

`p50 / p99` in nanoseconds:

| threads | 1 | 2 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|---|
| joblet | 100 / 100 | 200 / 400 | 200 / 500 | 400~[500] / 1400~[1500] | 900 / 2800 | 900~[1000] / 3100~[3300] | 1100 / 3500 |
| tbb queue, shared | 100 / 100 | 300~[400] / 400~[500] | 300 / 500 | 800 / 1500~[1600] | 1300 / 2200 | 1400 / 2500~[3000] | 1400 / 5000~[64099000] |
| tbb queue, per_thread | 0 / 100 | 300 / 400 | 300 / 500 | 500~[600] / 1100~[1200] | 800~[900] / 1900 | 900~[1000] / 2300 | 1000~[1100] / 2600~[33636100] |
| tbb queue, per_priority | 0~[100] / 100 | 300 / 400 | 300~[400] / 500 | 500~[600] / 700~[1100] | 900~[1000] / 1800 | 1200 / 2100 | 1200~[1300] / 2300 |
| tbb queue, masked | 100 / 100 | 200 / 200 | 200 / 400 | 600~[700] / 1500~[1600] | 1000~[1100] / 2300~[2500] | 1300~[1400] / 3100~[3500] | 1700 / 3900~[4300] |
| tbb, flow graph | 200~[300] / 500~[600] | 200~[300] / 500 | 200 / 500 | 200 / 500 | 200 / 500 | 200 / 500~[600] | 200 / 600 |

```
bench/report.py --filter 'bm_(task_graph_chain|tbb_graph_chain|tbb_q_graph_chain)/.*threads:(1|2|4|8|16|24|32)/' --cols threads \
    --metrics p50_ns,p99_ns,p999_ns,max_ns --rounds 3 --markdown
```

**One clock tick is 100ns here**, and every arm's one-thread median sits at or below one tick (two read 0 because hops complete inside one tick). The four arms that spin and start at 100ns climb 11x to 17x across the sweep, and joblet's p99 climbs 35x from one tick, while `tbb::flow::graph` stays flat at 200ns. **Joblet sits in the middle of the arms that spin**: at 32 threads, its 1100ns p50 is second best behind `per_thread` (1000ns), while its 3500ns p99 (3400ns to 3800ns across runs) is second worst among arms that do not collapse, behind `masked` (3900ns). **All five arms that spin stay within 1.7x on median at 32 threads**, and form one band of 400ns to 1700ns from eight threads up. The shared queue's 32-thread p99 hits 64ms in Zen+'s bad state.

### Both machines: chain

- **Every arm that spins loses on both machines, while `tbb::flow::graph` stays flat**: p99 of [83ns to 167ns on the M1](#m1-max-chain) and [500ns to 600ns on Zen+](#zen-chain).
- **Joblet matches the better spin arms on median, and sits near the worst on p99**: [1292ns on the M1](#m1-max-chain) and [3500ns on Zen+](#zen-chain). Deferred leaf clear is the likely cause; on the M1, chain p99 jumped from 417ns to 1167ns when we added deferral.
- **`masked` is the slowest arm that does not collapse on both machines**, by [1.8x to 2.7x on the M1](#m1-max-chain) and [1.1x to 1.6x on Zen+](#zen-chain).
