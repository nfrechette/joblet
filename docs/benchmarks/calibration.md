# Benchmarks: calibration

This document validates the benchmark harness before the other documents use it. It measures what each contention weight costs, tests ten job payloads, and checks whether each rival arm runs fairly. Each question has one subsection per machine and one subsection that compares both machines.

[benchmark.md](../benchmark.md) explains how to read a cell. The platform documents describe [the M1 Max](../benchmark_m1_max.md#the-machine) and [Zen+](../benchmark_zen_plus.md#the-machine). **Do not compare a number in one machine's subsection with a number in the other's.** The "Both machines" subsections compare conclusions, not numbers.

| question | M1 Max | Zen+ |
|---|---|---|
| [The contention weight](#the-contention-weight) | [weight 64 is 89% payload](#m1-max-contention-weight), lighter than theirs | [92% payload](#zen-contention-weight), heavier than theirs |
| [The payload a job runs](#the-payload-a-job-runs) | [`stack` cells reflect code generation; joblet leads the other nine kinds on the steady-state loop](#m1-max-payload) | [`stack` trails on the task graph at one thread; 4MB chase is level at 32 threads](#zen-payload) |
| [The Work Contracts arm is calibrated](#the-work-contracts-arm-is-calibrated) | [1.5% from their driver](#m1-max-work-contracts-calibration) | [4.0%](#zen-work-contracts-calibration) |
| [What their padding costs them](#what-their-padding-costs-them) | [+39.7% at 8 threads](#m1-max-their-padding) | [up to +67% at 24 threads](#zen-their-padding) |
| [Work Contracts' published chart](#work-contracts-published-chart) | [7.57x over 8 cores](#m1-max-published-chart) | [10.42x over 16 physical cores](#zen-published-chart) |
| [The oneTBB queue arm is calibrated](#the-onetbb-queue-arm-is-calibrated) | [2.6% and 6.5% from a standalone program](#m1-max-onetbb-calibration) | [internal check only, 7.8%](#zen-onetbb-calibration) |
| [TBB's threads do not perturb the joblet rows](#tbbs-threads-do-not-perturb-the-joblet-rows) | [median -0.24% over 72 rows](#m1-max-tbb-threads) | [median 0.0% over 45 cells, one exception](#zen-tbb-threads) |

## The contention weight

**Result: weight 0 measures the tree itself.** At weight 64, the payload takes 89% of an operation on the M1 and 92% on Zen+. Weighted rows mostly verify that the scheduler stays stable when real work runs. A near-linear curve at weight 256 proves little, because an operation that is 97% independent arithmetic scales on almost any structure.

[benchmark.md](../benchmark.md#the-contention-weight) defines `weight`. Its cost in nanoseconds depends on the machine. The command below regenerates the first column of each table; the payload share follows by subtraction. The Work Contracts driver prints its own calibration for `hash_task<64>` and `hash_task<256>`, shown beside ours below. The weights differ because the two payloads execute different arithmetic.

### M1 Max: contention weight
<!-- machine: benchmark_m1_max.md -->

| weight | ns per op, 1 thread | of which is the payload | what it is |
|---|---|---|---|
| 0 | 13.40 | 0 | their "maximum contention", pure scheduler |
| 64 | 129.7 | ~116 | payload is 89% of the op |
| 256 | 517.4 | ~504 | payload is 97% of the op |

```
bench/report.py --filter 'bm_scaling_local/threads:1/.*joblets:64/' --cols weight --rounds 3
```

**Our payloads are 30% to 36% lighter than theirs.** Their driver reports `hash_task<64>` at about 181ns and `hash_task<256>` at about 713ns, against 116ns and 504ns here. A weight 64 row here has higher contention than their weight 64 row, which is the harder test for joblet.

### Zen+: contention weight
<!-- machine: benchmark_zen_plus.md -->

| weight | ns per op, 1 thread | of which is the payload | what it is |
|---|---|---|---|
| 0 | 15.85~[17.73] | 0 | their "maximum contention", pure scheduler |
| 64 | 189.7 | ~174 | payload is 92% of the op |
| 256 | 793.8 | ~778 | payload is 98% of the op |

```
bench/report.py --filter 'bm_scaling_local/threads:1/.*joblets:64/' --cols weight --rounds 3
```

**Our payloads are heavier than theirs by 17% at weight 64 and 10% at weight 256.** Their driver reports `hash_task<64>` at about 148.6ns and `hash_task<256>` at about 708ns in the same run, against about 174ns and 778ns here. A weight 64 row here still has slightly higher contention than theirs.

### Both machines: contention weight

- **Weight 0 isolates the tree on both machines.** The payload takes [89%](#m1-max-contention-weight) of a weight 64 operation on the M1 and [92%](#zen-contention-weight) on Zen+.
- **The weight ratio flips across machines.** Our payloads are [30% to 36% lighter on the M1](#m1-max-contention-weight) and [10% to 17% heavier on Zen+](#zen-contention-weight). Each CPU executes the two payloads at different speeds. On both machines, our weight 64 row keeps the higher contention, with a smaller margin on Zen+.

## The payload a job runs

**Result: on Zen+, joblet trails the per-thread queue on `stack`, which is the payload of every weighted row. On the task graph's 4MB chase at 32 threads, giving each worker its own start position makes both arms level. On the M1, the `stack` cells measure compiler code generation for each copy and say nothing about the scheduler.** Other payloads move the gap a few percent in the opposite direction. Treat any gap on a weighted row as a property of `stack` unless the payload rows show the same gap.

[The payload axis](../benchmark.md#the-payload-axis) runs ten job kinds through the `independent` task graph and through the steady-state loop. It compares joblet against the per-thread queue and against the inline baseline (`bm_payload_inline`) with no scheduler. Each cell reports the best of three rounds in nanoseconds per node. **At the widest thread count, a cell shows team wall time per node**; multiply by the thread count to get per-worker time.

The inline row is not a lower bound for the 256MB chase on either machine. Back-to-back inline calls overlap cache misses across jobs, whereas a scheduler between two jobs breaks that overlap.

### M1 Max: payload
<!-- machine: benchmark_m1_max.md -->

|  | payload branch | payload chase_256m | payload chase_4m | payload chase_64k | payload fp | payload hash | payload ilp | payload reg | payload stack | payload stream_64m |
|---|---|---|---|---|---|---|---|---|---|---|
| bm_payload_inline job:short threads:1 | 119.4 | 15.74 | 28.54 | 71.40 | 80.24 | 108.4 | 96.09 | 84.02 | 89.55 | 96.13 |
| bm_scaling_local_payload job:short threads:1 | 124.7 | 53.74~[147.6] | 49.69~[133.7] | 80.15 | 90.31 | 114.8 | 99.78 | 86.39 | 104.4 | 98.00 |
| bm_task_graph_payload job:short threads:1 | 126.6 | 77.78 | 78.51 | 85.58~[90.44] | 91.28 | 116.0 | 99.99 | 88.66 | 70.35 | 97.89 |
| bm_tbb_q_scaling_local_payload job:short queues:per_thread threads:1 | 130.1 | 56.75 | 52.85~[55.69] | 90.19 | 93.46 | 119.8 | 103.3 | 89.99 | 100.7 | 99.69 |
| bm_tbb_q_graph_dag_payload job:short queues:per_thread threads:1 | 129.2 | 76.60 | 77.12 | 94.59 | 93.88 | 118.4 | 100.9 | 88.99 | 98.65 | 98.95 |
| bm_payload_inline job:short threads:8 | 15.90 | 2.10 | 4.05 | 9.47 | 10.67 | 14.47 | 12.79 | 11.23 | 11.89 | 21.96 |
| bm_scaling_local_payload job:short threads:8 | 16.65 | 6.96~[18.78] | 6.86~[18.06] | 10.67 | 11.88 | 15.16 | 13.26 | 11.54 | 13.76 | 22.51~[24.77] |
| bm_task_graph_payload job:short threads:8 | 16.93 | 9.59~[10.43] | 11.32 | 11.80 | 12.37 | 15.67 | 13.51 | 11.99 | 9.64 | 19.75 |
| bm_tbb_q_scaling_local_payload job:short queues:per_thread threads:8 | 17.09 | 7.14 | 7.36 | 12.12 | 12.49 | 15.76 | 13.72 | 12.02 | 13.38 | 22.20~[25.94] |
| bm_tbb_q_graph_dag_payload job:short queues:per_thread threads:8 | 17.41 | 9.70~[10.37] | 10.75~[12.23] | 13.02~[13.84] | 12.72~[13.98] | 15.99~[16.92] | 13.65~[14.98] | 12.09~[13.13] | 13.29 | 19.96~[21.05] |
| bm_payload_inline job:long threads:1 | 1012 | 181.4~[194.7] | 873.7 | 1072 | 987.7 | 1007 | 993.2 | 1025 | 949.3 | 968.7 |
| bm_scaling_local_payload job:long threads:1 | 1023 | 415.1~[1269] | 912.8 | 1091 | 996.6 | 1007 | 1005 | 1025 | 986.9 | 971.8 |
| bm_task_graph_payload job:long threads:1 | 1019 | 596.8~[629.9] | 969.1 | 1095 | 992.0 | 1011 | 994.1 | 1021 | 952.7 | 975.1 |
| bm_tbb_q_scaling_local_payload job:long queues:per_thread threads:1 | 1033 | 430.8 | 936.1 | 1093 | 1006 | 1012 | 1000 | 1038 | 996.2 | 973.2 |
| bm_tbb_q_graph_dag_payload job:long queues:per_thread threads:1 | 1022 | 609.1~[641.1] | 957.5 | 1091 | 1000 | 1005 | 987.6 | 1023 | 987.2 | 969.0 |
| bm_payload_inline job:long threads:8 | 133.6 | 25.50 | 118.7 | 143.4 | 130.7 | 132.3 | 131.5 | 136.3 | 126.4 | 221.5~[234.9] |
| bm_scaling_local_payload job:long threads:8 | 134.5 | 55.20~[147.5] | 121.7 | 144.3 | 131.9 | 133.2 | 133.0 | 135.9 | 131.8 | 216.1~[233.5] |
| bm_task_graph_payload job:long threads:8 | 132.0 | 78.15 | 124.5 | 144.1 | 131.7 | 132.7 | 132.0 | 135.5 | 126.4 | 198.0 |
| bm_tbb_q_scaling_local_payload job:long queues:per_thread threads:8 | 133.7 | 56.15 | 122.0 | 146.1 | 134.1 | 134.5 | 134.0 | 136.9 | 133.0 | 221.1~[232.4] |
| bm_tbb_q_graph_dag_payload job:long queues:per_thread threads:8 | 133.2 | 78.32 | 125.2 | 145.0 | 132.7 | 133.0 | 129.7 | 135.7 | 130.8 | 194.4~[205.9] |

```
bench/report.py --filter '^bm_(task_graph|scaling_local|tbb_q_graph_dag|tbb_q_scaling_local)_payload/|^bm_payload_inline/' --cols payload --rounds 3
```

**The `stack` cells do not measure the scheduler on this build.** On the task graph, a short `stack` job at one thread takes 70.35ns per node, while `bm_payload_inline` takes 89.55ns with no scheduler. Because the scheduled row is faster than the inline baseline, these cells reflect how the compiler generates each instantiation. At eight threads, joblet reads 9.64ns against the queue's 13.29ns, which carries the same artifact. Every row instantiates the payload separately, so the steady-state `stack` cells have the same issue. This subsection draws no conclusion from any `stack` cell.

**For short jobs at one thread, joblet leads the per-thread queue on all nine other kinds in the steady-state loop**, by 1.7% to 11.1% (most on the 64KB chase). On the task graph, joblet leads by 0.4% to 9.5% on seven kinds, and trails by 1.5% and 1.8% on the two larger chases.

**At eight threads, joblet leads on eight of the nine kinds in the task graph**, by 0.8% to 9.4%. It trails only on the 4MB chase at the best round (11.32ns against 10.75~[12.23]), which sits inside the queue's range. On the steady-state loop, joblet leads on eight kinds by 2.5% to 12.0%, and trails on `stream_64m` (22.51~[24.77] against 22.20~[25.94]), also inside the range.

**At five to seven threads, joblet trails on the task graph for both larger chases.** This table does not include those thread counts; see [the M1 platform document](../benchmark_m1_max.md#the-task-graph-chase-loss-at-five-to-seven-threads) for the data.

**For long jobs at one thread, joblet and the queue stay within 3.6% on all nine other kinds.** On the steady-state loop, joblet leads by 0.2% to 3.6% on eight kinds and trails by 0.5% on `ilp`. On the task graph, joblet trails by up to 1.2% on five kinds, most on `chase_4m`. At eight threads, every cell sits within 2.3% of the queue, including the 256MB chase (78.15 against 78.32) and `stream_64m` (198.0 against 194.4~[205.9]). At one thread, the inline row runs a long 256MB chase in 181.4~[194.7]ns, while each scheduler arm takes 415ns to 609ns.

### Zen+: payload
<!-- machine: benchmark_zen_plus.md -->

**The M1 determined the iteration counts, so jobs here run longer than their names suggest.** A short inline job takes 55.27ns to 362.8ns, and a long one takes 487.7ns to 3.7us, against about 100ns and 1us on the M1. A short job here sits between the M1's short and long sizes, so extra work dilutes scheduler overhead.

|  | payload branch | payload chase_256m | payload chase_4m | payload chase_64k | payload fp | payload hash | payload ilp | payload reg | payload stack | payload stream_64m |
|---|---|---|---|---|---|---|---|---|---|---|
| bm_payload_inline job:short threads:1 | 140.4 | 55.27 | 98.17~[132.0] | 197.4~[278.1] | 115.3 | 239.2 | 110.4 | 122.0 | 120.1 | 362.8 |
| bm_scaling_local_payload job:short threads:1 | 150.0 | 163.1 | 225.5 | 263.5 | 163.8 | 246.0 | 121.8 | 133.3 | 142.2 | 402.2 |
| bm_task_graph_payload job:short threads:1 | 153.9 | 162.7 | 229.9 | 268.6 | 167.1 | 248.4 | 127.1 | 137.2 | 159.2 | 414.4 |
| bm_tbb_q_scaling_local_payload job:short queues:per_thread threads:1 | 155.2 | 104.0 | 216.7~[242.6] | 254.7 | 157.9 | 250.6 | 131.1 | 136.9 | 142.3 | 406.4 |
| bm_tbb_q_graph_dag_payload job:short queues:per_thread threads:1 | 157.5 | 163.0 | 234.8 | 279.8 | 167.1 | 254.2 | 136.8 | 140.2 | 147.5 | 425.5 |
| bm_payload_inline job:short threads:32 | 4.68 | 3.21 | 4.26 | 9.33~[13.28] | 4.63 | 8.69 | 6.55 | 4.08~[4.31] | 4.32 | 28.78~[36.27] |
| bm_scaling_local_payload job:short threads:32 | 5.23 | 6.15~[6.92] | 7.90 | 14.26 | 5.58 | 9.19 | 7.14 | 5.10 | 6.43~[6.92] | 27.46~[38.14] |
| bm_task_graph_payload job:short threads:32 | 6.09 | 7.45 | 9.38 | 14.93 | 6.16 | 10.07 | 7.97 | 5.64 | 6.20 | 24.41~[62.08] |
| bm_tbb_q_scaling_local_payload job:short queues:per_thread threads:32 | 5.76 | 7.20 | 8.73 | 14.72 | 5.84~[6.32] | 9.82 | 7.73~[8.59] | 5.32 | 6.30~[6.86] | 27.51~[35.33] |
| bm_tbb_q_graph_dag_payload job:short queues:per_thread threads:32 | 6.22 | 7.77 | 9.25 | 15.69 | 6.29 | 10.25 | 8.16 | 5.74 | 7.11 | 25.47~[53.66] |
| bm_payload_inline job:long threads:1 | 1110 | 487.7 | 1785~[2144] | 3102~[5673] | 1187 | 2218 | 1005 | 1267 | 1511 | 3658 |
| bm_scaling_local_payload job:long threads:1 | 1120 | 1403 | 2085~[2967] | 3192 | 1236 | 2226 | 1017 | 1279 | 1533 | 3679 |
| bm_task_graph_payload job:long threads:1 | 1124 | 1421 | 2076 | 3190 | 1238 | 2229 | 1022 | 1281 | 1550 | 3730 |
| bm_tbb_q_scaling_local_payload job:long queues:per_thread threads:1 | 1124 | 1406 | 2065~[5858] | 3176 | 1232 | 2229 | 1027 | 1283 | 1534 | 3738 |
| bm_tbb_q_graph_dag_payload job:long queues:per_thread threads:1 | 1128 | 1409 | 2093 | 3194 | 1239 | 2233 | 1031 | 1285 | 1541 | 3775 |
| bm_payload_inline job:long threads:32 | 38.86 | 31.22~[33.06] | 70.96 | 105.4~[203.0] | 38.50 | 80.96 | 62.60~[65.82] | 40.03 | 48.05 | 448.3~[552.7] |
| bm_scaling_local_payload job:long threads:32 | 39.15 | 52.41 | 94.91 | 114.4 | 39.15~[41.90] | 81.42 | 63.14 | 40.99 | 50.27 | 393.4~[443.2] |
| bm_task_graph_payload job:long threads:32 | 39.83 | 60.50 | 100.2 | 115.7 | 39.59 | 82.10 | 63.77 | 41.43 | 49.77 | 311.5~[375.5] |
| bm_tbb_q_scaling_local_payload job:long queues:per_thread threads:32 | 39.46~[43.05] | 58.78~[63.29] | 95.19 | 114.9~[127.2] | 39.29 | 82.03 | 63.51~[68.61] | 41.31~[45.16] | 50.44 | 340.5~[419.4] |
| bm_tbb_q_graph_dag_payload job:long queues:per_thread threads:32 | 39.90 | 62.10 | 100.3 | 115.7 | 39.63 | 82.32 | 63.75 | 41.46 | 51.01 | 278.5~[440.3] |

```
bench/report.py --filter '^bm_(task_graph|scaling_local|tbb_q_graph_dag|tbb_q_scaling_local)_payload/|^bm_payload_inline/' --cols payload --rounds 3
```

**Since 2026-11-19, each worker starts its own walk through the buffers, and this table uses that change.** Previously, all workers chased the same cache lines in the same order. On the task graph's 4MB chase at 32 threads, that shared walk put joblet 15.7% behind the queue (10.91~[11.62]ns against 9.43ns). With independent start positions, both arms are level (9.38ns against 9.25ns). A probe on 2026-10-25 found the cause: two SMT siblings on one core often chased the same segment at once. In joblet, that collision cost 2.2x to 2.5x more than a chase far from the sibling, and joblet siblings collided 1.3x to 2.6x more often than queue siblings. Independent walks also slow down every arm on long chases at 32 threads, including the inline row. A long 256MB chase rises from 23.75ns to 31.22~[33.06]ns inline, and from 44.64ns to 62.10ns on the queue's task graph, because workers no longer reuse lines fetched by another worker. At one thread, nothing changes beyond noise because there is no second worker.

**For short jobs at one thread, joblet trails the queue on `stack` in the task graph.** Joblet reads 159.2ns against 147.5ns (7.9% slower), while on the nine other kinds it ranges from 7.1% faster to 0.3% slower. On the steady-state loop, `stack` is level (142.2ns against 142.3ns).

**On the steady-state loop at one thread, the 256MB chase shows a larger gap than `stack`.** Joblet reads 163.1ns against the queue's 104.0ns (57% slower), while the task graph keeps both level at 162.7ns and 163.0ns. Inline, the same job takes 55.27ns because consecutive calls overlap misses. The queue's steady-state loop preserves more of that overlap than joblet's loop, and neither arm preserves it on the task graph. On the same loop, `chase_4m` and `fp` put joblet 4.1% and 3.7% behind.

**At 32 threads, the task graph shows no loss outside round spread.** `stack` reads 6.20ns against the queue's 7.11ns (12.8% faster). On `stream_64m`, both cells have wide ranges (`24.41~[62.08]ns` against `25.47~[53.66]ns`). On the other eight kinds, joblet ranges from 4.1% faster to 1.4% slower.

**At 32 threads, the steady-state loop shows no loss.** Joblet leads by 1.5% to 14.6% on eight kinds (most on the 256MB and 4MB chases), and both ranges overlap on `stream_64m`. On `stack`, joblet reads 6.43~[6.92]ns against 6.30~[6.86]ns (2.1% slower, inside the range).

**For long jobs at one thread, joblet and the queue stay within 1.0% on all ten kinds.** At 32 threads, the task graph stays within 1.6% on eight kinds, and puts joblet 2.6% ahead on the 256MB chase and 2.4% ahead on `stack`. The steady-state loop stays within 1.0% on seven kinds. It puts joblet 0.3% ahead on `chase_4m`, 10.8% ahead on the 256MB chase, and 15.5% behind on `stream_64m` (where both cells carry flags). At one thread, the inline row runs a long 256MB chase in 487.7ns, while each scheduler arm takes 1403ns to 1421ns.

### Both machines: payload

- **`stack` is an outlier on Zen+ and unreadable on the M1.** At one thread on Zen+, joblet is [level on the steady-state loop and 7.9% behind on the task graph](#zen-payload). On the M1, the task graph runs a short `stack` job [faster than the inline baseline](#m1-max-payload), so those cells measure code generation rather than the scheduler.
- **The 4MB chase at full width on the task graph is level on both machines**, now that each worker starts its own walk. Joblet is [level with the queue on Zen+](#zen-payload) (where `stack` at 32 threads is 12.8% ahead), and [5.3% behind inside the range on the M1](#m1-max-payload). The M1 still loses at five to seven threads, which no table shows.
- **The 256MB chase at one thread on the steady-state loop flips direction across machines.** Joblet is [ahead on the M1](#m1-max-payload) (53.74~[147.6]ns against 56.75ns) and [57% behind on Zen+](#zen-payload). Independent worker starts do not affect a one-thread run.
- **Long jobs hide scheduler overhead on both machines**, keeping the two arms within [3.6% on the M1](#m1-max-payload) and [1.0% on Zen+](#zen-payload) at one thread.

## The Work Contracts arm is calibrated

**Result: this harness runs the Work Contracts workload within 1.5% of their own driver on the M1 and within 4.0% on Zen+, and runs faster than their driver on both.** A harness that handicapped them would read slower, not faster.

At one thread, `bm_wc_scaling_local` runs the exact workload from their driver: 8192 contracts that each re-schedule themselves through `this_contract::schedule`.

### M1 Max: Work Contracts calibration
<!-- machine: benchmark_m1_max.md -->

This harness reads 28.54ns against 28.98ns (34.5M ops/sec) from their driver for the same configuration on this machine.

*No `bench/report.py` command: their driver's number comes from `wc_ref`, whose command is in [How it scales](scaling.md#m1-max-steady-state).*

### Zen+: Work Contracts calibration
<!-- machine: benchmark_zen_plus.md -->

At `subtree:64` and weight 0, this harness reads **39.86ns** against **41.44ns** (24.13M tasks/sec) from their driver in the same pass, a 4.0% gap. At weight 64, it reads 213.0ns against 206.9ns for their medium contention point, 2.9% in the other direction. Their `schedule` row has no spread flag in this pass.

*No `bench/report.py` command: their driver's number comes from `wc_ref`, whose command is in [How it scales](scaling.md#zen-steady-state).*

### Both machines: Work Contracts calibration

- This harness agrees with their driver within [1.5% on the M1](#m1-max-work-contracts-calibration) and [4.0% on Zen+](#zen-work-contracts-calibration), both inside the 5% threshold of the `~` flag, and runs faster at weight 0 on both. **This suite does not handicap the Work Contracts rows.**

## What their padding costs them

**Result: Work Contracts aligns its nodes to 64 bytes, and 128-byte alignment speeds them up on both machines as thread count grows**: up to +39.7% at eight threads on the M1, and up to about +67% at 24 threads on Zen+. The cache line is 128 bytes on the M1 and 64 bytes on Zen+, so line size alone does not explain it. On both machines, two writers interfere at a 128-byte granularity.

`signal_tree`, `aligned_node`, `contract_state`, and `this_contract` all use `alignas(64)`. Their signal tree README states: "cache-line-aligned nodes assume one 64-byte aligned tree node". Each subsection rebuilds their driver with only that alignment constant changed. *This tree cannot regenerate these tables because they require patched rival headers.*

**Every Work Contracts number in the other documents uses the shipped library**, so it carries this penalty. The penalty hits hardest on rows with many threads and shallow trees.

### M1 Max: their padding
<!-- machine: benchmark_m1_max.md -->

At `subtree:64`, ops/sec:

| threads | `alignas(64)` | `alignas(128)` | |
|---|---|---|---|
| 1 | 34.93M | 34.79M | -0.4% |
| 2 | 65.07M | 66.96M | +2.9% |
| 4 | 108.4M | 118.5M | +9.3% |
| 8 | 139.7M | **195.2M** | +39.7% |

The result repeats across four runs. At their default `subtree:512`, the eight-thread gain drops to +12% instead of +38% because 16 large trees pair up less often than 128 small trees.

**The gain starts at zero for one thread and grows with thread count, which confirms false sharing.** On the M1, a cache line is 128 bytes, so two adjacent 64-byte trees or nodes share one physical line.

**Not every contended row changes.** When we rebuild the full suite with patched headers, single-thread rows stay unchanged: `select_hit` stays 8.71ns, `set` goes from 3.91ns to 3.87ns, and `execute_miss` goes from 87.63ns to 87.59ns. Within their spread, [One producer, N consumers](scaling.md#m1-max-seeded-handoff) and the eight-thread [burst](scaling.md#m1-max-bursts) drains do not move either. Only the saturated steady-state row improves. Adjacent trees on one line hurt throughput when many threads select across many trees at once, not when one producer or an empty-tree walk sets the limit.

**TLB pressure is not the cause.** The patched build doubles the structure size (`signal_tree<6>` grows from 305,856 to 611,712 bytes) and runs faster.

### Zen+: their padding
<!-- machine: benchmark_zen_plus.md -->

Zen+ has 64-byte cache lines, which matches their constant, so the M1 mechanism predicts no gain here. **That prediction fails.** At `subtree:64`, maximum contention, tasks/sec:

| threads | `alignas(64)` | `alignas(128)` | |
|---|---|---|---|
| 1 | 24.12M | 23.61M | -2.1% |
| 2 | 46.84M | 47.81M | +2.1% |
| 4 | 91.23M | 95.81M | +5.0% |
| 8 | 72.22M | 81.20M | +12.4% |
| 16 | 116.8M | 144.3M | +23.5% |
| 24 | 122.7M | **204.6M** | +66.8% |
| 32 | 119.0M | **197.7M** | +66.1% |

At their default `subtree:512` the gain is small and one point goes the other way:

| threads | 1 | 2 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|---|
| `alignas(64)` | 17.80M | 33.62M | 67.35M | 85.79M | 72.22M | 75.78M | 70.68M |
| `alignas(128)` | 17.50M | 35.23M | 68.79M | 61.04M | 74.42M | 79.81M | 74.28M |
| | -1.7% | +4.8% | +2.1% | -28.8% | +3.0% | +5.3% | +5.1% |

The `alignas(64)` baseline takes the better of two `wc_ref` runs. At `subtree:512` and eight threads, the baseline spikes to 85.79M and 78.46M (against 67.35M at four threads and 72.22M at 16 threads). Treat the -28.8% cell as noise around that spike, not as a real regression.

**Treat the +66.8% and +23.5% cells as magnitudes, not exact numbers.** Their `alignas(64)` arm varies by 28% at 24 threads and by 36% at 16 threads. Against the highest baseline value, `alignas(128)` gains +33% instead of +67%. Two facts hold despite the noise: the gain is zero at one thread and grows with thread count, and 204.6M beats every `alignas(64)` value.

**On Zen+, two writers interfere at 128-byte granularity even though a coherence line is 64 bytes.** An adjacent-line prefetcher causes that interference. For this reason, several x86-64 toolchains set `std::hardware_destructive_interference_size` to 128 on 64-byte hardware; this toolchain sets it to 64.

**Joblet changed its own alignment in response.** Previously, `k_false_sharing_size` used only the toolchain value (64 on Zen+). Two findings pointed to 128 bytes: the table above, and [the priority grouping](priorities.md#zen-under-load), where joblet's four root masks behaved as two pairs. `k_false_sharing_size` now uses the larger of the toolchain value and a 128-byte floor. **Only the first finding supports the floor**: 128-byte alignment changed the priority pairing without removing it. See [cache_line_padding.md](../details/cache_line_padding.md) for the full rationale.

### Both machines: their padding

- **`alignas(64)` hurts Work Contracts on both machines**: [+39.7% at 8 threads on the M1](#m1-max-their-padding) and [up to about +67% at 24 threads on Zen+](#zen-their-padding). Both show zero gain at one thread and larger gains as threads increase.
- **Line size alone does not explain the cost.** On the M1 the cache line is 128 bytes, but on Zen+ [the line is 64 bytes and 128-byte alignment still gains up to 67%](#zen-their-padding). Both machines interfere at 128 bytes through different mechanisms.
- **Joblet's alignment follows from this result.** `k_false_sharing_size` is already 256 on the M1. On Zen+ it moved from 64 to a 128-byte floor.

## Work Contracts' published chart

**Result: the published chart reproduces as near-linear over the M1's eight cores and over Zen+'s sixteen physical cores, then stops at the SMT boundary.** This result is real for `signal_set<0>`. It is not a scheduler throughput number, and it shows their best case: the same configuration needs thousands of nanoseconds to prove empty.

Their chart comes from `src/executable/signal_tree_benchmark` (`throughput_benchmark.h`), not from the `src/executable/benchmark` driver that the other Work Contracts rows use. It measures `signal_set<0>` alone: a `select` and a `set` of a bare integer, with no contract state machine and no dispatch. The test uses 262144 slots at 25% fill, pinned to sixteen homogeneous cores. With `signal_tree_size = 0`, one tree is one 64-bit word, so the set holds 4096 independent trees. `bm_wc_signal_chart` runs that exact configuration in this harness, with their signal layout, their per-thread start hint, and their per-signal counter array inside the timed loop.

**An operation here is not the same as an operation in the steady-state table.** Here, one operation does a `select` and a `set` on an integer, with no work item, no entry allocation, and no dispatch. In [How it scales](scaling.md#how-it-scales), one operation removes, dispatches, and adds a joblet. Compare the shapes of the curves, not their absolute levels.

**Their chart never shows the empty-tree walk.** The workload adds each signal back as soon as it runs, so the hint always stays near work. The same configuration needs [thousands of nanoseconds to prove empty and for a create pair](one_operation.md#the-structure-on-its-own). It also pays a fixed walk to drain a [burst](scaling.md#bursts-and-what-a-structure-costs-on-the-way-down).

### M1 Max: published chart
<!-- machine: benchmark_m1_max.md -->

OS X has no thread affinity call, so this run drops thread pins. The table shows ops/sec beside joblet's steady-state row for shape comparison:

| threads | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | scale |
|---|---|---|---|---|---|---|---|---|---|
| joblet, weight 0, normal | **75.0M** | **147M** | **218M** | **288M** | **360M** | **430M** | **497M** | **564M** | 7.53x |
| `signal_set<0>`, 4096 trees, 25% | 66.0M | 130M | 192M | 253M | 312M | 375M | 439M | 499M | **7.57x** |

```
bench/report.py --filter 'bm_wc_signal_chart/' --cols threads \
    --metrics items_per_second,thread_cv,signal_cv
```

**Their claim holds: 7.57x over eight cores, `thread_cv` at most 0.0091, `signal_cv` at most 0.0023, and zero unserved signals.** The joblet row comes from [the steady-state table](scaling.md#m1-max-steady-state). **The two curves have nearly the same shape** (7.57x against 7.53x). joblet is 1.14x faster at one thread (13.3ns against 15.2ns) and 1.13x faster at eight threads (1.77ns against 2.00ns), even though joblet also allocates an entry, carries a work item, and releases it.

**The flatter Work Contracts curve in the scheduler rows is not an M1 effect.** The next table keeps the structure, loop, and machine fixed, and varies one parameter at a time at eight threads:

| trees | fill | starting hint | 8 thread scale |
|---|---|---|---|
| 4096 | 25% | spread per thread | 7.23x |
| 4096 | 25% | default, every thread at tree 0 | 6.87x |
| 4096 | 100% | spread per thread | **7.66x** |
| 128 | 100% | spread per thread | 5.36x |
| 128 | 100% | default, every thread at tree 0 | 5.38x |
| 128 | 25% | spread per thread | 3.89x |

*Measured standalone; `bm_wc_signal_chart` runs the first row only.*

**Footprint causes the whole effect, not fill density or the initial hint.** `work_contract_group::tlsHint_` starts at the invalid sentinel, so every worker starts at tree 0. Threads still drift apart quickly enough that the initial hint does not matter. Their `select` has no index above the trees and scans `signalTrees_[treeId]` one tree at a time. Only the distance between thread hints keeps two threads off the same cache lines, and a larger tree count gives more room. Their benchmark driver runs 8192 contracts, which sits at the small end of this table. Their own published chart shows the same effect: `Signal Tree<4>` (eight trees of 32768) is not monotonic past five threads and reaches 4.3x at sixteen, while `Signal Tree<0>` reaches 12.9x.

### Zen+: published chart
<!-- machine: benchmark_zen_plus.md -->

This machine has the 64-byte cache line that their `alignas(64)` assumes, so it matches their reported conditions more closely than the M1.

| threads | 1 | 2 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|---|
| `bm_wc_signal_chart`, M ops/sec | 75.10 | 149.2 | 296.3 | 515.3 | 782.7 | 842.4 | 692.7 |
| scale against one thread | 1.00x | 1.99x | 3.94x | 6.86x | 10.42x | 11.22x | 9.22x |
| `thread_cv` | 0 | 0.0042 | 0.0078 | 0.0348 | 0.0825 | 0.1771 | 0.0562 |
| `signal_cv` | 0.0017 | 0.0006 | 0.0005 | 0.0013 | 0.0024 | 0.0012 | 0.0009 |

```
bench/report.py --filter 'bm_wc_signal_chart/threads:(1|2|4|8|16|24|32)/' --cols threads --metrics items_per_second,thread_cv,signal_cv
```

**Their claim holds over the physical cores and stops at the SMT boundary.** The curve reaches 3.94x at four threads and 6.86x at eight threads. At 16 physical cores it reaches 10.42x, which is 65% efficiency across four separate L3 caches. Beyond 16 threads it gains 7.6% at 24 threads (the peak) and drops 18% by 32 threads. `signal_cv` stays under 0.004, so the drop is in throughput, not coverage. **This row is a control on unchanged rival code**: the command runs one round, so no cell has a `~` flag.

**Compare the curve shape against [How it scales](scaling.md#zen-steady-state).** `signal_set<0>` starts 1.2x ahead of joblet at one thread, then finishes behind it. joblet continues to gain throughput through SMT, while `signal_set<0>` peaks at 24 threads. `signal_set<0>` uses one atomic on publish, which makes it the fastest arm at one thread. At 32 threads, the search across 4096 independent trees stops the gain.

### Both machines: published chart

- **Their chart reproduces on both machines**: [7.57x over 8 cores](#m1-max-published-chart) and
  [10.42x over 16 physical cores](#zen-published-chart), with `signal_cv` under 0.004 on both.
- **joblet matches the shape on the M1 and beats it on Zen+**: [7.53x against 7.57x](#m1-max-published-chart)
  on the M1, and [higher throughput through SMT on Zen+](#zen-published-chart), while each joblet
  operation does more work.
- **The chart shows their best case on both machines**, because the workload never drains.

## The oneTBB queue arm is calibrated

**Result: on the M1, a standalone program agrees with the shared queue row within 2.6% and 6.5%. On Zen+, only an internal consistency check exists, which verifies the harness against itself rather than against an external driver.**

### M1 Max: oneTBB calibration
<!-- machine: benchmark_m1_max.md -->

Work Contracts' `signal_tree_benchmark` includes `bench_adapter<algorithm::tbb>`, where each thread pops and pushes on one shared `tbb::concurrent_queue` (the same policy as our shared arm). Their driver does not build on this Mac because its `FetchContent` pulls `boostorg/lockfree` without the rest of Boost, so `main.cpp` fails on `<boost/config.hpp>`. We extracted that adapter and built it standalone. It keeps their population of 65536 signals over 262144 slots, their continuous window, and their pop spin loop. It measures **80.2M ops/sec at one thread and 3.37M at eight**, against `bm_tbb_q_scaling_local` (shared policy) at **82.3M and 3.59M** -- a 2.6% and 6.5% difference. Their figure comes from an earlier sitting, so interpret that gap against normal inter-sitting drift.

*This tree cannot regenerate this check because it does not include the standalone program.*

**The shared queue's cost depends on its two end cache lines, not its depth.** Their loop holds 65536 items while ours holds 64 per thread, yet both report the same throughput. This behavior is the opposite of `signal_set` in the occupancy sweep.

### Zen+: oneTBB calibration
<!-- machine: benchmark_zen_plus.md -->

We did not build the standalone program on Zen+. Instead, we check internal consistency across three separate benchmarks that share only `tbb::concurrent_queue`. All three rows come from one pass to avoid inter-pass drift.

| the shared queue, one thread | ns |
|---|---|
| `bm_tbb_q_scaling_local`, 41.41M ops/sec | 24.15 |
| `bm_tbb_q_pair`, `resident` 63 | 26.03 |
| `bm_tbb_q_push` + `bm_tbb_q_pop_hit` + `bm_dispatch`, summed | 24.32 |

*No separate command: the three rows come from [How it scales](scaling.md#zen-steady-state), [the pair rows](one_operation.md#zen-caller-pays), and [What one operation costs](one_operation.md#zen-structure).*

**All three figures agree within 7.8%.** The pair row is highest: 7.8% above the steady-state loop and 7.0% above the sum of parts. `bm_tbb_q_push` drives the sum, and both `bm_tbb_q_push` and `bm_tbb_q_pop_hit` carry spread flags in their source tables.

### Both machines: oneTBB calibration

- **Only the M1 has an external calibration** of the oneTBB arm, within [2.6% and 6.5%](#m1-max-onetbb-calibration). The [Zen+ check](#zen-onetbb-calibration) is internal only, so read the Zen+ oneTBB columns with that caveat.
- **The shared queue's cost sits on its two ends, not its depth, on both machines.** From one thread to full width, throughput drops from [80.2M to 3.37M on the M1](#m1-max-onetbb-calibration) and from [41.4M to 2.5M on Zen+ (or 0.075M in its bad state)](scaling.md#zen-steady-state).

## TBB's threads do not perturb the joblet rows

**Result: when the binary links oneTBB, joblet rows shift by a median of -0.24% on the M1 and 0.0% on Zen+.** This result lets us run joblet and oneTBB in the same binary and pass so their tables are directly comparable.

[benchmark.md](../benchmark.md#tbbs-threads-outlive-its-arena) states the policy. On each machine, we measured the joblet rows in a `-compare_tbb` build and in a plain build, filtered to joblet only in both runs so the row order matches. *This table is not regenerable from one run because it needs two builds.*

### M1 Max: TBB threads
<!-- machine: benchmark_m1_max.md -->

We compared 72 rows. **The median shift is -0.24% and the mean is -1.6%**, with mixed signs -- normal noise rather than background-thread interference. The only rows that move by more than 3% are already flagged as unstable: `bm_fairness` at `inflight` 64 and `bm_scaling_aliased` at two subtrees. `bm_scaling_local` at eight threads, which anchors most conclusions, moves by 0.5%.

### Zen+: TBB threads
<!-- machine: benchmark_zen_plus.md -->

We compared 45 cells: every single-thread cost row, both pair columns, all four overflow paths, and all four priority rows across all seven thread counts. **This check ran on an earlier build and has not been repeated**, so its cells do not match the current tables. It still establishes the median shift and direction.

| | |
|---|---|
| median difference | 0.0% |
| mean difference | +0.4% |
| cells that move more than 3% | 6 of 45 |
| `bm_scaling_local` at 32 threads, all four priorities | 0.0% |

The signs are mixed: 18 cells move up, 12 move down, and 15 stay unchanged.

**One cell is an exception.** On that older build, `bm_add_remove_pair` at `resident` 63 read **37.40ns without oneTBB and 42.14ns with oneTBB** (12.7% apart), and 42.14ns repeated to the hundredth across two `-compare_tbb` runs. Neither build flagged the cell. Two builds alone cannot separate TBB's threads from binary layout differences. The gap favors joblet because the build without oneTBB is faster. Both numbers predate the free-entry cache; the same row now reads 14.40ns with oneTBB linked. **Because the cache changed this row most, this check should run again.**

Two of the other five cells that moved more than 3% come from `bm_add`.

### Both machines: TBB threads

- **The median shift is near zero on both machines**: [-0.24% on the M1](#m1-max-tbb-threads) and [0.0% on Zen+](#zen-tbb-threads), with mixed signs on both.
- **Zen+ has one exception**, [the pair row at `resident` 63](#zen-tbb-threads) on an older build. The M1 has none outside rows already flagged as unstable.
