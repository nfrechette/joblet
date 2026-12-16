# Benchmarks: scaling

This document measures how each structure behaves as thread count grows: the steady-state loop,
resident population size, threads that share one structure, one producer that feeds many consumers,
and a burst that drains to empty. Each question has one subsection per machine and one subsection
that compares the conclusions of both machines.

Read [benchmark.md](../benchmark.md) for how to interpret a cell. The platform documents describe
the hardware: [the M1 Max](../benchmark_m1_max.md#the-machine) (8 performance cores) and
[Zen+](../benchmark_zen_plus.md#the-machine) (16 cores, 32 threads). **Because the two sweeps use
different thread counts, do not compare raw numbers across machines.**

| question | M1 Max | Zen+ |
|---|---|---|
| [How it scales](#how-it-scales) | [joblet 7.53x over 8 threads, Work Contracts 4.17x](#m1-max-steady-state) | [21.4x over 32, Work Contracts 4.94x](#zen-steady-state) |
| [Occupancy](#occupancy) | [16x the population costs at most 1.5%](#m1-max-occupancy) | [at most 1.5%](#zen-occupancy) |
| [Oversubscription](#oversubscription) | [8 threads on one: joblet 7.8x, a queue 154x to 169x](#m1-max-oversubscription) | [32 threads on one: 7.29x against 365x to 115981x](#zen-oversubscription) |
| [One producer, N consumers](#one-producer-n-consumers) | [joblet loses 1.4x over 7 consumers, the rest 9.8x to 25x](#m1-max-seeded-handoff) | [joblet leads every column from 2 consumers](#zen-seeded-handoff) |
| [One producer that adds while the consumers drain](#one-producer-that-adds-while-the-consumers-drain) | [joblet leads every column at weight 0](#m1-max-streamed-handoff) | [joblet leads only 1 and 2 consumers at weight 0](#zen-streamed-handoff) |
| [When every thread overflows at once](#when-every-thread-overflows-at-once) | [2.88ns aggregate at 8 threads](#m1-max-contended-overflow) | [4.69ns at 24 threads](#zen-contended-overflow) |
| [Bursts](#bursts-and-what-a-structure-costs-on-the-way-down) | [a queue per thread is ahead of joblet at 8 threads](#m1-max-bursts) | [joblet takes every multi threaded cell](#zen-bursts) |

## How it scales

**Result: joblet scales nearly linearly on both machines, and its lead over Work Contracts grows
with thread count: 3.89x at 8 threads on the M1 Max and about 11.8x at 32 threads on Zen+.** A
queue per thread matches joblet on the M1 Max and trails by 1.57x on Zen+. Both unindexed queue
policies collapse as threads increase.

N threads run over N structures, each removing and re-adding 64 work items per thread. Values are
in millions of operations per second at weight 0, with dispatch included on every arm. Weight 0
stresses the data structure most directly; see
[The contention weight](calibration.md#the-contention-weight). Each thread fills one leaf, so each
operation pays the extra release atomic from [Leaf density](../benchmark.md#leaf-density), which
is a per-operation cost rather than contention.

**The priority column matters.** Only three arms support priorities, and each pays for empty higher
priorities: joblet checks four root masks in priority order, the queue per priority scans four
queues in order, and the masked queue reads one mask word per priority. A `normal` row on any of
those three checks past `realtime` and `high` before finding work. `none` means the arm has no
priorities.

**The Work Contracts row marked with a dagger uses their own driver, not this suite.**
`-compare_wc` builds their `src/executable/benchmark` as `wc_ref` beside `joblet_bench` with the
platform shim; see [benchmark.md](../benchmark.md#the-work-contracts-arm).
`bench/regen.py --section '^How it scales$'` runs joblet's three interleaved rounds and then
`wc_ref` in the same session. `bm_wc_scaling_local` runs at one thread only as
[a calibration anchor](calibration.md#the-work-contracts-arm-is-calibrated) because in this harness
their per-thread counts diverge (`thread_cv` 0.3 to 1.3). **That divergence does not come from this
harness**: a standalone reproduction of their loop with one continuous window and no Google
Benchmark diverges the same way (`thread_cv` up to 1.9, without their per-task counter array and
unpinned). Treat their row as accurate to about 10%. **It is also a floor**, because
[their padding](calibration.md#what-their-padding-costs-them) penalizes them on this row.

### M1 Max: steady state
<!-- machine: benchmark_m1_max.md -->

| threads | priority | 1 | 2 | 4 | 6 | 8 | scale |
|---|---|---|---|---|---|---|---|
| joblet | realtime | 75.5 | 149.1 | 293.5 | 435.9 | 573.5 | 7.60x |
| joblet | normal | 75.0 | 146.7 | 288.4 | 429.6 | **564.5** | 7.53x |
| joblet | low | 83.9 | 166.6 | 326.2 | 486.9 | **640.5** | **7.63x** |
| tbb, one shared queue | none | **81.4** | 11.8~[9.2] | 8.8~[7.7] | 5.3 | 3.5 | 0.04x |
| tbb, queue per thread | none | 80.0 | **157.4** | **304.8** | **445.1** | 543.0~[494.2] | 6.18x to 6.79x |
| tbb, queue per thread per priority | normal | 64.0 | 114.9 | 172.4 | 192.1 | 221.3 | 3.46x |
| tbb, queue per priority, masked | normal | 48.9 | 97.2 | 189.1 | 279.9 | 360.2 | 7.37x |
| tbb, tasks | none | 33.6 | 66.8 | 130.2 | 192.2 | 252.6 | 7.52x |
| work contracts, subtree 64 † | none | 34.8 | 66.5 | 114.2 | 137.9 | 145.1 | 4.17x |

```
bench/report.py --filter '(bm_scaling_local|bm_tbb_q_scaling_local|bm_tbb_task_scaling_local)/.*weight:0/' \
    --cols threads --metrics items_per_second,thread_cv --rounds 3

# the Work Contracts row, which is their own driver rather than this suite. -compare_wc builds it
./build/bin/wc_ref 300 "1,2,4,6,8"      # read the subtree=64 maximum contention table
```

Because macOS exposes no `/sys` topology, `detect_cores` falls back to logical CPUs and runs
unpinned, matching this suite.

**joblet scales nearly linearly**: 7.53x at `normal`, 7.60x at `realtime`, and 7.63x at `low` over
eight threads, with `thread_cv` at or below 0.012 in the most even round and no flagged cells. Four
of twenty oneTBB queue cells carry a flag (one on per-thread, three on shared), showing higher
sensitivity to background OS activity.

**joblet leads Work Contracts by 2.16x at one thread and 3.89x at eight threads.** Their per-thread
throughput drops from 34.8M to 18.1M ops/s across the sweep. Applying their measured 1.40x padding
correction would reduce joblet's lead at eight threads to about 2.78x without changing the slope:
they still scale 4.17x versus joblet's 7.53x.

**`realtime` and `normal` stay within 1.6%** (75.5M versus 75.0M at one thread, 573.5M versus
564.5M at eight). **`low` leads both by 11.1% to 13.5% at every thread count** (83.9M and 640.5M);
see [One priority at a time, under load](priorities.md#m1-max-under-load).

**A queue per thread leads joblet at `normal` by 1.07x at one thread, and reads 0.88x to 0.96x of
joblet at eight threads.** joblet at `low` leads the queue at four, six, and eight threads (326.2M
versus 304.8M, 486.9M versus 445.1M, and 640.5M versus 543.0~[494.2]M). Because no work migrates,
this compares a thread-local FIFO against a mask descent. The queue's scale factor has varied from
6.02x to 7.48x across sessions. **Adding priorities drops it to 2.55x behind joblet** (3.46x
scale) because it scans each empty priority queue. **Adding the mask restores linear scale**
(7.37x), though it still trails joblet by 34.8% to 36.2%. The plain arm's slowdown comes entirely
from linear scans, not from priority order.

**The shared queue collapses** from 81.4M at one thread to 3.5M at eight (a 23x drop) because all
eight threads contend on its two endpoint cache lines. A standalone build of Work Contracts' own
TBB loop reads 80.2M and 3.37M on this machine; see
[the oneTBB calibration](calibration.md#m1-max-onetbb-calibration). Their published 16-core figures
drop from 38.7M to 2.6M with the same collapse.

**TBB's task scheduler scales 7.52x versus Work Contracts' 4.17x** on the same eight cores,
showing that Work Contracts flattens from `signal_set` spread rather than core limits. TBB tasks
still trail joblet by 55% at one and eight threads and have no priorities.

### Zen+: steady state
<!-- machine: benchmark_zen_plus.md -->

**Columns 1 through 16 match physical cores; 24 and 32 add SMT threads.**

| threads | priority | 1 | 2 | 4 | 8 | 16 | 24 | 32 | scale |
|---|---|---|---|---|---|---|---|---|---|
| joblet | realtime | **65.3** | 130.7 | **260.2** | **522.1** | **1032.1** | **1211.6** | **1399.3~[1251.4]** | 21.4x |
| joblet | normal | 63.0 | **130.8** | 252.4 | 504.0 | 994.3 | 1167.6 | 1344.9~[1257.5] | 21.3x |
| tbb, one shared queue | none | 41.5 | 11.8 | 10.7 | 4.07 | 2.41 | 2.60~[2.37] | 0.099~[0.012] | 0.002x |
| tbb, queue per thread | none | 41.1 | 81.9~[71.2] | 163.0~[139.9] | 318.9 | 586.3 | 757.1~[714.3] | 891.9~[753.4] | **21.7x** |
| tbb, queue per thread per priority | normal | 38.7~[33.0] | 71.7 | 106.3 | 163.5 | 212.3 | 163.6~[122.3] | 17.8~[15.9] | 0.46x |
| tbb, queue masked | normal | 26.4 | 52.7 | 104.7 | 205.3 | 390.7~[353.8] | 463.9~[418.3] | 538.2~[510.5] | 20.4x |
| tbb, tasks | none | 16.4 | 32.8 | 65.4 | 130.8 | 255.7 | 283.1 | 313.3 | 19.1x |
| work contracts, subtree 64 † | none | 24.0 | 46.6 | 86.1 | 85.1 | 106.9 | 118.5 | 118.5 | 4.94x |

```
bench/report.py --filter '(bm_scaling_local|bm_tbb_q_scaling_local|bm_tbb_task_scaling_local)/.*threads:(1|2|4|8|16|24|32)/weight:0/' --cols threads --metrics items_per_second,thread_cv --rounds 3
```

```
# the Work Contracts row, which is their own driver rather than this suite. -compare_wc builds it
./build/bin/wc_ref 300 1,2,4,8,16,24,32
```

**Both joblet rows lead every column.** From four threads up, `realtime` leads `normal` by 3.1% to
4.0%, matching [One priority at a time, under load](priorities.md#zen-under-load).

**The scale column does not separate the fast arms.** joblet, the per-thread queue, and `masked`
all scale within 6% of 21.7x, so absolute throughput separates them. At 16 physical cores, 1032.1M
is 15.8x of one thread; the first eight SMT threads add 17% and the last eight add 15%. A 16ns
operation nearly saturates each core at 16 threads, leaving little headroom for SMT siblings.

**joblet leads the per-thread queue by 1.57x at 32 threads** (1399.3M versus 891.9M) and by 1.57x
to 1.76x across all columns. That queue has no priorities, no shared home for work, and no bound,
yet joblet exceeds it while enforcing four strict priority levels across the whole tree.

**The queue per priority drops 9x between 24 and 32 threads** (163.6M to 17.8M) because four
priorities across 32 queues require 128 checks. **`masked` avoids that collapse**: 538.2M at 32
threads (30.2x ahead), yet it still trails joblet by 59.6% at one thread and 61.5% at 32 because
its per-queue counter is a shared atomic word.

**The shared queue collapses at 32 threads** to 0.099M~[0.012M], more than 14,000x behind joblet.
Even at one thread, joblet leads it (65.3M versus 41.5M).

**Work Contracts dips at eight threads**: 86.1M at four, 85.1M at eight, and 106.9M at 16. Eight
threads span two four-core CCXs on one die, which is the likely point where nodes first cross an
Infinity Fabric hop. **Their last three columns vary across runs** and stay roughly flat from 16
threads up.

### Both machines: steady state

- **joblet scales nearly linearly on both machines**: [7.53x over 8 threads](#m1-max-steady-state)
  and [21.4x over 32](#zen-steady-state). **It outscales Work Contracts on both**:
  [4.17x](#m1-max-steady-state) and [4.94x](#zen-steady-state).
- **The per-thread queue matches joblet on the M1 Max and trails on Zen+**:
  [0.88x to 0.96x at 8 threads](#m1-max-steady-state) versus
  [1.57x behind at 32](#zen-steady-state).
- **A priority index is required for strict priority queues to scale on both machines**: `masked`
  scales [7.37x](#m1-max-steady-state) and [20.4x](#zen-steady-state), whereas the unindexed queue
  gives [3.46x](#m1-max-steady-state) and [0.46x](#zen-steady-state).
- **The shared queue collapses from endpoint contention on both machines**:
  [81.4M to 3.5M](#m1-max-steady-state) and [41.5M to 0.099M~[0.012M]](#zen-steady-state).
- **Priority order differs by machine**: `low` is fastest on the M1 Max and `realtime` is fastest
  on Zen+. See
  [One priority at a time, under load](priorities.md#one-priority-at-a-time-under-load).

## Occupancy

**Result: a 16x larger population costs joblet at most 1.5% on the M1 Max and 1.5% on Zen+.** A
root mask is a bit summary, not a searchable list, so descent cost depends on tree depth rather
than item count.

This test runs the same loop at 64 joblets per thread (one full leaf) and 1024 per thread (16 full
leaves, or 25% of a subtree -- the fill of Work Contracts' published chart, and 8192 total joblets
at eight threads). Each add reuses the entry freed by the previous removal, so 64 joblets stay in
one leaf. The test measures `normal` only at weight 0 (`best_ns_per_op`). **`--rounds 3` is
required** because the two rows differ by less than machine noise. The filter pins `priority:2` so
other priority rows do not alter the interleave.

**Both rows keep full leaf density** ([Leaf density](../benchmark.md#leaf-density)), so their
agreement shows that release cost tracks density rather than footprint. Unlike Work Contracts'
`chart` arm (which falls back to a linear scan when active signals drop below tree count; see
[one_operation.md](one_operation.md#the-structure-on-its-own)), joblet has no second regime.

### M1 Max: occupancy
<!-- machine: benchmark_m1_max.md -->

| threads | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| 1 a thread, drains its leaf | 19.37 | 9.75 | 6.57 | 4.96 | 3.98 | 3.33 | 2.88 | 2.54 |
| 64 a thread, 1.6% full | 13.48 | 6.80 | 4.58 | 3.46 | 2.78 | 2.32 | 2.01 | 1.76 |
| 1024 a thread, 25% full | 13.63 | 6.90 | 4.64 | 3.50 | 2.81 | 2.35 | 2.03 | 1.78 |

```
bench/report.py --filter 'bm_scaling_local/.*weight:0/.*priority:2/' --cols threads \
    --metrics best_ns_per_op,thread_cv --rounds 3
```

**Every point stays within 1.5%, and both rows scale 7.66x**, with `thread_cv` below 0.010 in the
most even round. The 1024 row is 1.1% to 1.5% slower at every point.

**One joblet per thread is the only row that empties a leaf**, and it costs +44% at one thread
(19.37ns versus 13.48ns for 64). It scales 7.63x over eight threads versus 7.66x for 64, with
`thread_cv` below 0.006 in the most even round.

### Zen+: occupancy
<!-- machine: benchmark_zen_plus.md -->

This table includes one joblet per thread to measure the empty-leaf regime.
`best_ns_per_op` / `thread_cv`:

| threads | 1 | 2 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|---|
| 1 a thread | 24.42 / 0 | 12.22 / 0.0003~[0.0089] | 6.11 / 0.0002~[0.0047] | 3.05 / 0.0028~[0.0472] | 1.52 / 0.0279~[0.0794] | 1.17 / 0.0901~[0.1221] | 0.9600 / 0.0168~[0.0417] |
| 64 a thread | 15.84 / 0 | 7.77 / 0.0027~[0.0190] | 3.92 / 0.0010~[0.0165] | 1.96~[2.06] / 0.0030~[0.0981] | 0.9978 / 0.0479~[0.0764] | 0.8547 / 0.1791~[0.1925] | 0.7402 / 0.0306~[0.0391] |
| 1024 a thread | 15.60 / 0 | 7.78 / 0.0001~[0.0186] | 3.90 / 0.0027~[0.0033] | 1.96 / 0.0067~[0.1000] | 0.9900 / 0.0477~[0.0525] | 0.8548 / 0.1882~[0.2003] | 0.7470~[0.8258] / 0.0298~[0.0481] |

```
bench/report.py --filter 'bm_scaling_local/threads:(1|2|4|8|16|24|32)/weight:0/.*priority:2/' --cols threads --metrics best_ns_per_op,thread_cv --rounds 3
```

**A 16x larger population costs at most 0.9% at any thread count.** The 1024 row stays within 1.5%
of the 64 row at every point, inside Zen+
[reproducibility between commands](../benchmark_zen_plus.md#what-this-machine-does-to-a-number)
with no consistent order.

**One joblet per thread empties its leaf on every removal and costs +54% at one thread** (24.42ns
versus 15.84ns, a +8.58ns delta). [The empty pair](one_operation.md#zen-caller-pays) measures a
similar +7.03ns step. Deferred leaf clear keeps this cost bounded: because the emptied leaf matches the
context's add cache and no lower priority holds work, the clear is skipped and the next add sees
the subtree bit already set.

**The empty-leaf population scales cleanly.** It drops from 24.42ns to 1.52ns over 16 threads
(16.1x versus 15.9x for 64), with `thread_cv` at `0.0279~[0.0794]` at 16 threads, because threads
no longer contend on one root mask word per operation. Columns 24 and 32 show the same SMT behavior
as other rows, with the usual `thread_cv` peak at 24 threads
([the column that does that on each sweep](../benchmark_zen_plus.md#what-this-machine-does-to-a-number)).

### Zen+: empty leaf
<!-- machine: benchmark_zen_plus.md -->

**Result: at one joblet per thread, joblet stays within 2% of a queue per thread at 16 threads on
Zen+, and leads by 1.77x at 64 joblets per thread.** The M1 Max does not measure this row.
The empty-leaf row in [Occupancy](#occupancy) measures the cascade cost but cannot separate tree
cost from population cost. `per_thread_queue_t` runs the same loop at both populations as the
control: **an empty FIFO has no index to clear**, so its cost should stay flat across populations.
`masked`, the only other indexed arm, already measures +16% in
[the pair rows](one_operation.md#zen-caller-pays).


`items_per_second` / `best_ns_per_op`, weight 0, `normal`, one interleaved run:

| | joblets 1 | joblets 64 |
|---|---|---|
| joblet, threads 1 | 40.9M / 24.44 | 63.0M / 15.85 |
| joblet, threads 2 | 83.6M / 11.94 | 131.4M / 7.61 |
| joblet, threads 4 | 163.5M / 6.11 | 252.0M / 3.97 |
| joblet, threads 8 | 335.1M / 2.98 | 510.0M / 1.96 |
| joblet, threads 16 | 649.0M / 1.54 | **999.1M / 0.9990** |
| tbb queue, per_thread, threads 1 | 41.7M / 24.00 | 41.8M / 23.89 |
| tbb queue, per_thread, threads 2 | 83.0M / 12.03 | 82.3M / 12.11 |
| tbb queue, per_thread, threads 4 | 166.6M / 6.00 | 164.5M / 6.08 |
| tbb queue, per_thread, threads 8 | 335.7M / 2.98 | 318.3M / 3.14 |
| tbb queue, per_thread, threads 16 | **657.6M / 1.52** | 563.4~[517.9]M / 1.77~[1.92] |

```
bench/report.py --filter '(bm_scaling_local/threads:(1|2|4|8|16)/weight:0/joblets:(1|64)/priority:2/|bm_tbb_q_scaling_local/queues:per_thread/threads:(1|2|4|8|16)/weight:0/joblets:(1|64)/)' \
    --cols joblets --metrics items_per_second,best_ns_per_op --rounds 3
```

**The control behaves as expected.** The queue changes by at most 13% across populations and is
slightly *faster* at one item at four of five thread counts because a single-item queue fits in L1.
It scales 15.8x at one item and 13.5x at 64 items.

**joblet stays within 2% of the control at one joblet per thread.** At 64 joblets per thread,
joblet leads at every thread count and reaches **1.77x at 16 threads** (0.9990ns versus 1.77ns). At
one joblet per thread, it trails by 1.3% at 16 threads (649.0M versus 657.6M ops/s), 1.8% at one,
and 0.2% at eight, and leads at two. Deferred leaf clear targets this workload and provides its
largest gain here.

**The two regimes remain distinct.** At one thread, one joblet per thread still costs joblet +54%
with no contention, showing the real instruction cost of an empty leaf even when deferred. At 16
threads, however, joblet matches an unindexed queue within 2%, so the empty-leaf deficit vanishes
at width. Consequently, the
[task graph's shape gap](task_graph.md#a-task-graph-and-what-its-shape-costs) does not come from
this axis.

### Both machines: occupancy

- **Population size adds almost no cost on both machines**: [1.5%](#m1-max-occupancy) and
  [0.9%](#zen-occupancy) for 16x more items at full leaf density.
- **Emptying a leaf on every removal costs [+44% at one thread on the M1 Max](#m1-max-occupancy)
  and [+54% on Zen+](#zen-occupancy)**, while still scaling at the same rate as the packed row.

## Oversubscription

**Result: when all threads share one structure, joblet slows by 7.8x on the M1 Max and 7.29x on
Zen+, versus 154x to 169x and 365x to 115981x for a queue per thread.** Masks do not win the
uncontended case; they keep contention bounded instead of collapsing. Deferred leaf clear costs
most here, making a single-leaf resident set the slowest case.

`bm_scaling_aliased` fixes the thread count and reduces the number of structures down to one shared
by all threads. It also sweeps resident items per thread because leaf occupancy controls how often
threads collide in the tree. joblet labels the axis `subtrees` and the queue labels it `queues`.
Work Contracts has no row because each thread holds a cursor into a flat tree vector rather than an
assigned structure; its tree count comes from capacity rather than configuration.

**Resident count determines collision rate in joblet, whereas queues ignore it.** One leaf holds 64
entries. With fewer than 64 items, a thread stays inside its starting leaf. With 64 or more, its
bias advances into neighboring leaves owned by other threads. **Deferred leaf clear reverses which
size is slowest**: a sub-leaf resident set empties its leaf on nearly every removal, deferring a
clear so another thread on the same subtree reads a stale bit, descends into an empty leaf, and
falls back to a root scan. Set `k_defer_cached_leaf_clear` to disable deferral when subtrees are
intentionally shared. See
[free_entry_cache.md](../details/free_entry_cache.md#aliased-subtrees-and-working-set-co-residency).

**Both arms contend on shared cache lines, but joblet spreads threads across leaves.** A
`tbb::concurrent_queue` funnels every push and pop through two endpoint cache lines. A shared
joblet subtree contains 64 leaves on separate cache lines, and each thread's bias starts it at a
different leaf. **This row measures those bias lanes**: each thread starts allocation at its last
freed entry instead of a shared head. Pinning allocation to leaf zero creates severe convoys that
trigger spills while thousands of entries remain free.

**Treat joblet's aliased rows as a range, not a smooth curve.** At 68 joblets per thread on the M1
Max, the sweep reached 21.4x and one structure beat two structures. Above the leaf boundary, cost
is non-monotonic; see
[free_entry_cache.md](../details/free_entry_cache.md#aliased-subtrees-and-working-set-co-residency).

### M1 Max: oversubscription
<!-- machine: benchmark_m1_max.md -->

| structures | 8 | 4 | 2 | 1 | 8 to 1 |
|---|---|---|---|---|---|
| joblet, `resident` 48, ns/op | 1.77 | **8.34~[12.09]** | **12.29** | **15.70** | 8.9x |
| joblet, `resident` 64, ns/op | 1.76 | **3.67~[7.60]** | **12.27** | **13.70** | 7.8x |
| joblet, `resident` 256, ns/op | 1.78 | **2.79~[3.59]** | **7.57~[9.50]** | **6.93~[7.76]** | **3.9x to 4.4x** |
| tbb, queue per thread, `resident` 48 | **1.74~[1.84]** | 20.90~[22.06] | 56.70~[80.89] | 283.0 | 154x to 163x |
| tbb, queue per thread, `resident` 64 | **1.68~[1.78]** | 20.32~[22.82] | 51.22~[59.84] | 284.1 | 160x to 169x |
| tbb, queue per thread, `resident` 256 | **1.71~[1.81]** | 21.01~[23.44] | 57.61~[63.66] | 282.4 | 156x to 165x |
| work contracts | n/a | n/a | n/a | n/a | n/a |

```
bench/report.py --filter '(bm_scaling_aliased|bm_tbb_q_scaling_aliased)/' --cols subtrees,queues --rounds 3
```

**A queue per thread starts level with joblet or up to 5% faster, then ends 18.0x to 41x slower at
one structure** (20.7x at 64 items, 36x to 41x at 256, 18.0x at 48). The queue slows 154x to 169x
regardless of resident count (within 0.6% at one queue and 5% at eight), while joblet slows 3.9x to
8.9x depending on resident count.

**`resident` 48 is the slowest joblet row (8.9x), followed by 64 (7.8x)**, matching the expected
cost of deferred leaf clear. At `resident` 256, one structure (`6.93~[7.76]`) is faster than two
(`7.57~[9.50]`).

**Treat the middle two columns as order-of-magnitude readings.** Eight threads sharing two or four
structures vary widely across runs: at `resident` 64, five rounds ranged from 32.5M to 55.3M ops/s
at four structures and 8.3M to 11.2M at two, and two sessions on the same day differed by 23% and
51%. By contrast, 8 and 1 structures agreed within 0.5% and 2%.

**The one-structure column also validates cross-benchmark consistency.** At `resident` 64, the
queue matches the shared queue at eight threads in [How it scales](#m1-max-steady-state) within
0.6% (284.1ns versus 285.7ns). Work Contracts' standalone TBB adapter reads 296.6ns at 128x the
population, within 7.2%.

### Zen+: oversubscription
<!-- machine: benchmark_zen_plus.md -->

All 32 threads run over a decreasing number of structures, from 1 thread per structure to 32 on
one (`best_ns_per_op`, weight 0):

| structures for 32 threads | 32 | 16 | 8 | 1 |
|---|---|---|---|---|
| threads per structure | 1 | 2 | 4 | 32 |
| joblet, 48 a thread | **0.7401** | **1.36** | **4.13** | **6.75** |
| joblet, 64 a thread | **0.7391** | **1.25** | **4.36** | **5.39** |
| joblet, 256 a thread | **0.7462** | **0.9600~[1.03]** | **2.28** | n/a, it spills |
| tbb queue per thread, 48 a thread | 1.10 | 2.02~[2.35] | 42.34~[54.79] | 401.8~[113505] |
| tbb queue per thread, 64 a thread | 1.08 | 2.08~[2.40] | 41.93~[54.63] | 397.9~[125260] |
| tbb queue per thread, 256 a thread | 1.04 | 2.29~[2.79] | 41.21~[49.17] | 398.2~[11731] |

```
bench/report.py --filter '(bm_scaling_aliased|bm_tbb_q_scaling_aliased)/' --cols subtrees,queues --rounds 3
```

**joblet leads every column of every row.** At 64 items per thread, it leads by 46% at 1 thread per
structure, 66% to 92% at 2 threads, **9.6x to 12.5x** at 4 threads, and **73.8x to 23239x** at 32
threads on one structure. **At one structure, all three queue rows enter Zen+'s collapsed state**
(11731ns to 125260ns, matching [the shared queue's 32 thread cell](#zen-steady-state)), so the exact
ratio is not quotable. The 256-item row omits one structure because 8192 items overflow one subtree
and trigger the spill path.

**48 items per thread is the slowest joblet row at one structure** (9.12x versus 7.29x at 64) and
at two threads per subtree. At four threads per subtree, 64 is slowest: 5.58x at 48, 5.90x at 64,
and 3.06x at 256.

**Two threads per subtree is functional but not free.** At 64 items per thread, 2 threads per
subtree cost 69%, 4 cost 5.90x, and 32 cost 7.29x. At 48 items, those columns cost 84%, 5.58x, and
9.12x; at 256 items, they cost 29% and 3.06x. Round-robin placement lets a wide pool share a small
tree safely, at this cost.

### Both machines: oversubscription

- **joblet degrades by single digits, whereas a queue per thread degrades by orders of magnitude**:
  [7.8x versus 154x to 169x on the M1 Max](#m1-max-oversubscription) and
  [7.29x versus 365x to 115981x on Zen+](#zen-oversubscription).
- **A sub-leaf resident set is the slowest joblet case on both machines**
  ([8.9x at 48 versus 7.8x at 64](#m1-max-oversubscription) and
  [9.12x versus 7.29x](#zen-oversubscription)), because deferred leaf clear amplifies single-leaf
  aliasing regardless of cache-line size or thread count.
- **256 items per thread is the mildest case on both machines**:
  [3.9x to 4.4x](#m1-max-oversubscription) and
  [3.06x at four threads per subtree](#zen-oversubscription).

## One producer, N consumers

**Result: joblet is the only arm that holds steady when N consumers drain one producer's batch**:
it slows by 1.4x over 7 consumers on the M1 Max and 4.18x from peak to 31 consumers on Zen+, whereas queues lose an
order of magnitude or more, as does Work Contracts on the M1 Max. Bulk steal produces this flat
curve.

One producer fills a batch outside the timer, then all consumers drain it together inside the
timer. See [N producers, one consumer](topology.md#n-producers-one-consumer) for the reverse
asymmetry (NP:1C). Values are in millions of operations per second.

**The TBB task arm uses two rows** because `batch` appears in the label; compare the larger batch
against the other arms. Its producer spawns tasks from an enqueued worker task so tasks do not
strand on the producer's arena deque.

**Bulk steal breaks the consumer convoy.** A thief that loses a reservation steals up to 32 joblets
from the victim's leaf in one read-modify-write, returns one to its caller, and seats the rest in
its own subtree. See
[bulk_steal.md](../details/bulk_steal.md)
and [the graveyard](../graveyard/bulk_steal_tuning_variants.md).

**Every miss in this row comes from the end-of-batch tail.** `miss_pct` is the fraction of empty
`try_remove` calls. Each consumer receives `2048 / N` items and runs 64 confirm-empty checks at the
end, giving `64 / (64 + 2048 / N) = N / (N + 32)`. **Convoy retries do not add misses** because a
thief retries inside `try_remove` instead of returning null. Tail share therefore depends only on
consumer count: 17.9% at 7, 33% at 16, and 49% at 31. Above ~16 consumers, the tail dominates; the
[streamed row](#one-producer-that-adds-while-the-consumers-drain) removes this fixed-batch limit.

### M1 Max: seeded handoff
<!-- machine: benchmark_m1_max.md -->

| consumers | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|
| joblet | 62.3 | **56.6** | **50.9** | **47.5** | **45.9** | **46.6** | **44.6** |
| tbb, one shared queue | **97.8** | 15.6~[14.4] | 12.3~[11.6] | 8.4~[8.0] | 5.8~[5.3] | 5.0 | 3.9~[3.3] |
| tbb, queue per thread | 94.8 | 15.0~[13.5] | 11.5~[10.8] | 7.4~[6.9] | 5.2 | 4.9~[4.0] | 4.0~[3.3] |
| tbb, tasks, batch 2048 | 18.4 | 13.8~[13.0] | 10.7 | 10.7~[9.8] | 9.5 | 9.1 | 9.0 |
| tbb, tasks, batch 131072 | 17.8 | 15.0 | 14.0~[13.2] | 13.4 | 12.9 | 12.8 | 13.1 |
| wc, subtree 64 | 64.6 | 13.0 | 8.7 | 6.2 | 4.9 | 4.3 | 3.1 |
| wc, subtree 512 | 47.8 | 12.4~[11.2] | 11.4 | 7.5 | 5.5 | 5.4 | 4.8 |
| wc, subtree 2048 | 42.2 | 10.8 | 8.7 | 7.5 | 6.4~[6.0] | 4.9 | 4.3 |
| wc, chart | 4.4 | 3.4 | 3.0 | 2.6~[2.4] | 2.3 | 2.1 | 1.8 |

```
bench/report.py --filter '(bm_scaling_steal|bm_tbb_q_scaling_steal|bm_wc_scaling_steal|bm_tbb_task_scaling_steal)/' \
    --cols consumers --metrics items_per_second,thread_cv --rounds 3
```

Absolute numbers vary by about 15% across sessions; compare ratios.

**joblet drops from 62.3M to 44.6M over seven consumers (1.4x)**, whereas Work Contracts loses 9.8x
to 20.8x, the shared queue 25.1x, and the per-thread queue 23.7x. joblet leads every column from
two consumers up, reaching 4.14x at three and 11.15x at seven over the best queue.

**The queue rows isolate the bottleneck.** Both shared and per-thread queues collapse identically
(3.9M versus 4.0M at seven consumers) because every consumer's own queue is empty and every pop
contends on the producer's two cache lines.

**TBB tasks also avoid collapse** (17.8M to 13.1M, 1.36x) yet trail joblet by 3.40x at seven
consumers. Thieves serialize on the locked victim task pool (49.8ns per task at one consumer, 116ns
at seven -- 2.3x). Raising batch size from 2048 to 131072 adds 46% at seven consumers (13.1M versus
9.0M) by amortizing worker wakeups. Replacing the shared completion counter with per-slot counters
changed seven consumers by only 2%.

**The `chart` arm stays flat only because it starts slow**: 4.4M at one consumer versus 64.6M for
`subtree:64` (15x slower), then 2.44x across the sweep, ending 24.8x behind joblet because
consumers scan mostly empty trees across 262,144 slots.

**joblet distributes work more evenly than other arms**: `thread_cv` stays under 0.064 versus 0.29
(Work Contracts), 0.44 (per-thread queue), 0.30 (shared queue), and 0.21 (TBB tasks) in the most
even round.

**At one consumer, joblet is within 4% of Work Contracts `subtree:64`** (62.3M versus 64.6M). For
local steady-state drains, see [the steady state table](#m1-max-steady-state).

```
bench/report.py --filter 'bm_scaling_steal/' --cols consumers --metrics miss_pct,thread_cv --rounds 3
```

**`miss_pct` reads 3.03, 5.88, 8.57, 11.11, 13.51, 15.79, and 17.95 percent**, matching
`N / (N + 32)` to every digit across all seven points.

### Zen+: seeded handoff
<!-- machine: benchmark_zen_plus.md -->

| consumers | 1 | 2 | 4 | 8 | 16 | 24 | 31 |
|---|---|---|---|---|---|---|---|
| joblet | 64.6 | **71.5** | **37.4** | **27.5** | **21.6** | **20.0** | **17.1~[12.6]** |
| tbb, one shared queue | **97.2** | 24.7 | 9.79~[8.55] | 8.25 | 9.65 | 8.01 | 7.64~[0.029] |
| tbb, queue per thread | 78.8 | 24.8 | 10.5 | 9.22~[8.64] | 9.34 | 8.16 | 7.56~[0.004] |
| tbb, tasks, batch 2048 | 8.74~[4.08] | 1.95~[1.71] | 1.60 | 1.37 | 1.27~[1.18] | 0.807 | 0.718~[0.628] |
| tbb, tasks, batch 131072 | 4.58~[2.99] | 2.57~[1.99] | 1.73~[1.62] | 1.52~[1.38] | 1.29~[1.10] | 0.998~[0.779] | 0.813~[0.639] |
| work contracts, subtree 64 | 32.9 | 22.4 | 10.5 | 7.92 | 9.51~[9.02] | 6.89 | 4.37~[2.02] |
| work contracts, subtree 512 | 27.4 | 27.2 | 13.7~[11.6] | 11.0 | 12.7 | 8.82 | 7.35~[2.91] |
| work contracts, subtree 2048 | 22.1 | 22.8 | 10.2~[8.80] | 7.64~[7.24] | 8.02 | 7.69 | 7.05~[1.52] |
| work contracts, chart | 4.41 | 4.10 | 3.41~[3.24] | 3.01~[2.83] | 3.03~[1.80] | 1.85~[1.69] | 1.61~[0.449] |

```
bench/report.py --filter '(bm_scaling_steal|bm_tbb_q_scaling_steal|bm_wc_scaling_steal|bm_tbb_task_scaling_steal)/.*consumers:(1|2|4|8|16|24|31)/' --cols consumers --metrics items_per_second,thread_cv --rounds 3
```

**joblet leads every column from two consumers to 31, by up to 2.73x.** Throughput rises 11% from
one consumer to two as bulk steal spreads work from the producer's subtree, then drops at higher
consumer counts.

**At 31 consumers, both queues enter Zen+'s collapsed state.** joblet reads `17.1~[12.6]`M, while
both queues read `7.64~[0.029]`M and `7.56~[0.004]`M (matching their
[32 thread scaling cell](#zen-steady-state) and [one structure column](#zen-oversubscription)).
The two deeper Work Contracts sizes read `7.35~[2.91]`M and `7.05~[1.52]`M.

**Every arm loses throughput at high consumer counts.** From peak to 31 consumers, joblet loses
4.18x, the shared queue 12.7x (3352x in the collapsed round), Work Contracts default 3.73x,
deepest 3.23x, and `chart` 2.74x (from a much lower baseline).

**`thread_cv` grows large at high consumer counts.** joblet reaches 0.44 at 24 consumers, while
Work Contracts reaches 1.01 at 31 (1.08 on `chart`), meaning some consumers do far less work than
others.

| consumers | 1 | 2 | 4 | 8 | 16 | 24 | 31 |
|---|---|---|---|---|---|---|---|
| measured `miss_pct` | 3.03 | 5.88 | 11.11 | 20.00 | 33.33 | 42.86 | 49.21 |
| `thread_cv` | 0 | 0.0079~[0.0133] | 0.0817 | 0.0822~[0.1016] | 0.0772~[0.0867] | 0.4230 | 0.1847~[0.2973] |

```
bench/report.py --filter 'bm_scaling_steal/.*consumers:(1|2|4|8|16|24|31)/' --cols consumers --metrics miss_pct,thread_cv --rounds 3
```

**`N / (N + 32)` matches every digit at all seven points**, including 24 and 31 consumers on 32
hardware threads (`31 / 63`). Neither contention nor bulk steal introduces extra misses.

Because `miss_pct` is descriptive, `--rounds` reports the minimum. **The `thread_cv` row comes from
a separate command** and differs from the throughput pass by 3.7% at 24 consumers and 9% to 13% at
4, 16, and 31 consumers; treat either as a magnitude.

### Both machines: seeded handoff

- **joblet holds up best on both machines**: it leads every column from two consumers up
  ([M1 Max](#m1-max-seeded-handoff), [Zen+](#zen-seeded-handoff)), losing 1.4x over 7 consumers and
  4.18x over 31, versus order-of-magnitude drops for queues and Work Contracts.
- **The tail formula `N / (N + 32)` holds to every digit on both machines**, including 31 consumers
  on [Zen+](#zen-seeded-handoff). Contention adds zero misses on either machine.
- **TBB tasks diverge across machines.** On the M1 Max they stay flat
  ([17.8M to 13.1M](#m1-max-seeded-handoff)); on Zen+ they are the slowest arm
  ([8.74M to 0.718M](#zen-seeded-handoff)) with most cells flagged.
- **Bulk steal leaves `thread_cv` coarser on both machines**: it improves throughput without
  improving balance.

## One producer that adds while the consumers drain

**Result: when the producer cannot keep up, joblet's fast consumers empty the tree faster than one
thread fills it, and fast empty scans become a contention cost.** At weight 0, joblet leads every
column on the M1 Max, and leads only 1 and 2 consumers on Zen+. When payload keeps the producer
ahead, all arms converge within a few percent and joblet leads.

Producer and consumers run concurrently under the shared 2048-item flow-control cap; see
[benchmark.md](../benchmark.md#the-streamed-producer-rows) for how `stall_pct`, `miss_pct`, and the
weight sweep separate producer-starved and loaded regimes. The oneTBB task arm reports no `miss_pct`
because oneTBB manages its own workers.

**Because producer and consumers use different threads on one subtree, deferred leaf clear never
repairs its own stale bits here.** Consumers descend into empty leaves left by other threads and
fall back to root scans. Weight 4096 acts as the control where all arms must converge.

### M1 Max: streamed handoff
<!-- machine: benchmark_m1_max.md -->

**Weight 0, where no producer can keep up.** Millions of ops per second:

| consumers | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|
| joblet | **42.7** | **40.0** | **32.0~[30.4]** | **29.0** | **24.6** | **23.2** | **21.6** |
| tbb, one shared queue | 10.5~[9.5] | 9.2~[8.1] | 6.4 | 4.2 | 3.9 | 3.5 | 3.3 |
| tbb, queue per thread | 10.3 | 9.1~[8.1] | 7.6~[7.0] | 4.1 | 3.8 | 3.5 | 3.2 |
| tbb, tasks | 6.3 | 4.9~[4.4] | 3.5 | 3.4~[3.2] | 3.1 | 3.0 | 2.9 |
| wc, subtree 64 | 37.0~[32.9] | 12.1 | 8.7~[7.9] | 6.1~[5.1] | 4.7~[4.5] | 3.9 | 3.1~[2.9] |
| wc, subtree 512 | 24.5~[22.6] | 10.7~[10.0] | 7.5~[6.3] | 3.9~[3.7] | 4.0 | 3.9 | 4.1 |
| wc, subtree 2048 | 12.1~[10.7] | 6.3~[5.9] | 5.0~[4.3] | 3.0 | 2.9 | 2.5 | 2.3 |
| wc, chart | 4.5 | 5.3 | 5.3 | 4.8~[4.2] | 3.9 | 3.6 | 2.8 |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*weight:0/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

**joblet leads every column from one to seven consumers.** At one consumer, it reads 42.7M versus
Work Contracts' 37.0M. From two consumers up, `stall_pct` is 0.05% and `miss_pct` climbs to ~20%
(up to 32% in some rounds) because joblet's fast consumers empty the tree. Work Contracts
`subtree:64` stays 82% stalled with 3.7% misses at seven consumers because its slower consumers let
the producer stay ahead (3.1M~[2.9M] versus joblet's 21.6M).

**Deferred leaf clear costs this row about 13% from three consumers up**, and more at two, when
consumers poll a nearly empty tree; disable `k_defer_cached_leaf_clear` for that pattern.

**Polling hurts producer add cost.** joblet runs 42.7M ops/s with one consumer (23.4ns/item) and
21.6M with seven (46.3ns/item). Because the producer does the same adds, the 2x slowdown comes from
seven thieves scanning root masks against the producer. **Fast misses amplify contention when work
is scarce**, which is why callers must retry briefly and park rather than spin.

**Weight 256, where some producers run out during the sweep.** Millions of ops per second:

| consumers | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|
| joblet | **1.96** | **3.75** | **5.50** | **7.21** | **8.86** | **10.5** | **12.0** |
| tbb, one shared queue | 1.91 | 3.34 | 4.66 | 4.92 | 4.15 | 3.84 | 3.65 |
| tbb, queue per thread | 1.91 | 3.30 | 4.66 | 5.02 | 4.15 | 3.85 | 3.67 |
| tbb, tasks | 1.69 | 2.69 | 3.18~[3.00] | 3.29~[3.09] | 2.80 | 2.75~[2.61] | 2.71 |
| wc, subtree 64 | 1.89 | 3.25~[3.06] | 4.49 | 5.47~[5.17] | 6.60~[6.16] | 7.11 | 6.51~[6.07] |
| wc, subtree 512 | 1.91 | 3.29 | 4.52~[4.30] | 4.95 | 5.43 | 4.32 | 3.06 |
| wc, subtree 2048 | 1.88 | 3.21 | 4.03 | 4.48~[4.26] | 3.57 | 3.01 | 2.69 |
| wc, chart | 1.37 | 2.44~[2.32] | 3.56~[3.31] | 4.32 | 5.16~[4.90] | 5.71 | 5.46 |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*weight:256/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

**joblet leads every column without peaking**, reaching 12.0M at seven consumers (84% ahead of the
next arm). `stall_pct` stays at 47% to 62% from three consumers and `miss_pct` at 4.9% to 23%, so
the producer stays ahead. **Work Contracts `subtree:64` nearly holds** (7.11M at
six, `6.51~[6.07]`M at seven, ~64% stalled), while deeper Work Contracts sizes and both queues peak
at three or four consumers. Use `stall_pct` to tell whether a producer keeps up.

**Weight 1024, where each producer keeps up.** Millions of ops per second:

| consumers | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|
| joblet | **0.483** | **0.938** | **1.390** | **1.839** | **2.282** | **2.712** | **3.147** |
| tbb, one shared queue | 0.479 | 0.917 | 1.334 | 1.761 | 2.171 | 2.579 | 2.955 |
| tbb, queue per thread | 0.482 | 0.913 | 1.334 | 1.765 | 2.160 | 2.567 | 2.956 |
| tbb, tasks | 0.452 | 0.822 | 1.203 | 1.581 | 1.943 | 2.292 | 2.628 |
| wc, subtree 64 | 0.478 | 0.908 | 1.328 | 1.728 | 2.136 | 2.520 | 2.927 |
| wc, subtree 512 | 0.479 | 0.910 | 1.309 | 1.679 | 2.076 | 2.439 | 2.828 |
| wc, subtree 2048 | 0.478 | 0.895 | 1.294 | 1.656 | 2.027 | 2.382 | 2.753 |
| wc, chart | 0.435 | 0.831 | 1.217 | 1.603 | 1.967 | 2.318 | 2.677 |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*weight:1024/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

Every arm stays producer-fed (`stall_pct` 41% to 72% from two consumers) and scales about 6x over
seven consumers. joblet leads every column, ahead by 6.5% over the shared queue and 7.5% over Work
Contracts' best size at seven consumers.

**Weight 4096, the control.** Thousands of ops per second:

| consumers | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|
| joblet | **120.6** | **234.8** | **348.4** | **461.3** | **574.0** | **682.0** | **789.1** |
| tbb, one shared queue | 120.3 | 233.7 | 344.6 | 457.6 | 567.6 | 676.5 | 783.0 |
| tbb, queue per thread | 120.1 | 233.2 | 344.6 | 457.2 | 567.3 | 674.9 | 781.9 |
| tbb, tasks | 117.0 | 223.3 | 332.6 | 442.3 | 549.5 | 652.0 | 759.5 |
| wc, subtree 64 | 119.8 | 232.6 | 343.7 | 456.4 | 565.7 | 673.5 | 779.4 |
| wc, subtree 512 | 120.2 | 233.0 | 343.1 | 453.7 | 561.8 | 665.2 | 772.3 |
| wc, subtree 2048 | 120.2 | 231.7 | 342.4 | 450.4 | 555.6 | 662.3 | 769.0 |
| wc, chart | 116.9 | 227.9 | 336.1 | 446.5 | 553.4 | 658.3 | 763.1 |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*weight:4096/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

**All arms fall between 759.5k and 789.1k ops/s at seven consumers** (a 3.9% spread) and scale 6.2x
to 6.5x. joblet and the shared queue tie at 1 and 2 consumers. `thread_cv` stays under 0.010 at
weight 1024 and under 0.007 at weight 4096 for all arms, and under 0.105 for joblet at weight 0
versus 0.22 for Work Contracts' worst size in the most even round.

### Zen+: streamed handoff
<!-- machine: benchmark_zen_plus.md -->

**Zen+ sweeps up to 31 consumers behind one producer (versus 7 on the M1 Max)**, so starvation is
four times stronger at the wide end.

**Weight 0, where no producer can keep up.** Millions of ops per second:

| consumers | 1 | 2 | 4 | 8 | 16 | 24 | 31 |
|---|---|---|---|---|---|---|---|
| joblet | **48.4** | **42.8** | 6.40~[5.96] | 4.03~[3.79] | 1.75 | 1.54~[1.46] | 1.27~[1.16] |
| tbb, one shared queue | 9.91~[8.42] | 6.55 | 2.48 | 1.71~[1.52] | 1.56~[1.28] | 1.54~[1.17] | 1.19~[0.012] |
| tbb, queue per thread | 9.61~[8.02] | 6.80 | 2.58~[2.45] | 1.71~[1.55] | 1.48~[1.33] | 1.56 | 1.26~[0.013] |
| tbb, tasks | 1.02~[0.761] | 1.36~[0.632] | 0.836~[0.665] | 0.732~[0.625] | 0.755~[0.699] | 0.322~[0.279] | 0.303~[0.262] |
| wc, subtree 64 | 33.2 | 20.0 | **9.30~[7.91]** | **6.77~[5.91]** | 4.76 | 4.56 | **4.13~[2.07]** |
| wc, subtree 512 | 20.9 | 19.4~[16.7] | 6.03 | 2.82 | 2.19 | 2.36 | 2.50~[1.29] |
| wc, subtree 2048 | 13.4 | 15.2 | 4.82~[4.25] | 2.48 | 2.19 | 1.77 | 1.80~[1.36] |
| wc, chart | 4.32 | 6.57 | 6.32~[5.63] | 5.84~[5.16] | **7.72~[7.10]** | **6.30** | 3.73~[1.86] |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*consumers:(1|2|4|8|16|24|31)/weight:0/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

**joblet leads the two narrow columns**: 48.4M versus 33.2M at one consumer, and 42.8M versus 20.0M
(2.14x) at two.

**Above two consumers, fast empty drains cost joblet the lead.** Work Contracts `subtree:64` has
7.03ns `set` and 6.35ns `select_hit` versus joblet's 8.84ns and 9.81ns. On joblet, `stall_pct`
drops to 0.05% from two consumers and `miss_pct` jumps from 91% at four consumers to 99.8% at 31,
meaning the tree stays nearly empty. Work Contracts `subtree:64` stays 32% stalled with 3.7% and
6.0% misses at four and eight consumers. Because misses dominate here, this row benefits most from
a fast miss path ([the priority walk shortened](priorities.md#zen-at-rest)).

**Polling slows the producer by 38x.** joblet runs 48.4M ops/s with one consumer (20.7ns/item) and
1.27M with 31 (787ns/item), reflecting the cost of producer adds against 31 threads scanning root
masks.

**Both oneTBB queues collapse at 31 consumers**, dropping to **0.012M and 0.013M** (more than 100x
below 24 consumers) with rising `stall_pct`, matching their collapse in
[their scaling row](#zen-steady-state) and [their one structure column](#zen-oversubscription).

**Weight 256, where the producer runs out during the sweep.** Millions of ops per second:

| consumers | 1 | 2 | 4 | 8 | 16 | 24 | 31 |
|---|---|---|---|---|---|---|---|
| joblet | 1.21 | 2.40 | **4.27** | **7.37** | 2.13 | 1.70 | 1.34~[1.24] |
| tbb, one shared queue | **1.27** | **2.49** | 3.94~[3.46] | 1.79~[1.66] | 1.63~[1.36] | 1.65 | 1.68~[0.010] |
| tbb, queue per thread | 1.26 | 2.44 | 3.88~[3.46] | 1.81 | 1.44~[1.36] | 1.57~[1.36] | 0.999~[0.028] |
| tbb, tasks | 1.10~[0.655] | 1.52~[0.737] | 0.940~[0.736] | 0.921 | 0.851~[0.742] | 0.552~[0.332] | 0.295~[0.273] |
| wc, subtree 64 | 1.21 | 2.42 | 3.79~[3.40] | 5.40 | **7.41** | **7.14** | **6.43~[3.36]** |
| wc, subtree 512 | 1.18 | 2.33 | 3.52 | 5.04 | 2.42 | 2.42 | 2.42~[2.25] |
| wc, subtree 2048 | 1.16 | 2.27 | 3.50~[3.11] | 3.31 | 2.64~[2.50] | 1.88 | 1.88~[1.75] |
| wc, chart | 0.973 | 1.95 | 2.96 | 4.82~[4.58] | 6.72~[5.97] | 6.52 | 6.13~[2.52] |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*consumers:(1|2|4|8|16|24|31)/weight:256/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

**joblet leads at four and eight consumers** (4.27M versus 3.79M and **7.37M versus 5.40M**), then
drops 82% by 31 consumers. `stall_pct` falls from 46.8% to 38.3%, 21.6%, and 0.05% across 2, 4, 8,
and 16 consumers while `miss_pct` rises from 55.9% at four to 99.8% at 31, marking where one
producer runs out of capacity.

**Work Contracts `subtree:64` peaks one column later** at 7.41M (16 consumers, 9.2% `stall_pct`
versus joblet's 0.05%), so the two curves cross where each producer saturates.

**Weight 1024, where each producer keeps up to eight consumers.** Millions of ops per second:

| consumers | 1 | 2 | 4 | 8 | 16 | 24 | 31 |
|---|---|---|---|---|---|---|---|
| joblet | 0.308 | 0.614 | **1.19** | **2.29** | **4.43** | **6.14** | 1.81~[1.62] |
| tbb, one shared queue | **0.312** | **0.621** | 1.17 | 2.14 | 1.42~[1.32] | 1.45~[1.37] | 1.59~[0.027] |
| tbb, queue per thread | 0.311 | 0.618 | 1.17 | 2.14 | 1.40~[1.29] | 1.52~[1.38] | 1.50~[0.012] |
| tbb, tasks | 0.301~[0.259] | 0.527~[0.484] | 0.983 | 0.850~[0.766] | 0.815~[0.771] | 0.645~[0.485] | 0.437~[0.305] |
| wc, subtree 64 | 0.308 | 0.613 | 1.17 | 2.16 | 3.98 | 5.20 | **5.65~[2.46]** |
| wc, subtree 512 | 0.306 | 0.608 | 1.14 | 2.08 | 3.71 | 3.15 | 2.88~[2.61] |
| wc, subtree 2048 | 0.305 | 0.605 | 1.13 | 2.04 | 3.01 | 2.13 | 2.00 |
| wc, chart | 0.290 | 0.580 | 1.10 | 2.04 | 3.78~[3.51] | 4.78 | 5.30~[2.30] |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*consumers:(1|2|4|8|16|24|31)/weight:1024/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

**Every arm except TBB tasks stays within 10% up to eight consumers** (`stall_pct` 38% to 56%).
joblet leads by 1.7% at four consumers, 6.0% at eight, 11.3% at 16, and 18.1% at 24. **At 31
consumers, joblet's producer saturates** (`stall_pct` drops from 50.7% at 8, 16.6% at 16, and
13.6% at 24 to 0.63% at 31) and throughput falls, while Work Contracts `subtree:64` still stalls
17% and reaches 5.65M.

**Weight 4096, the control.** Thousands of ops per second:

| consumers | 1 | 2 | 4 | 8 | 16 | 24 | 31 |
|---|---|---|---|---|---|---|---|
| joblet | 77.4 | 154.7 | **307.4** | **608.7** | **1206.4** | **1772.9** | **2235.3~[1367.3]** |
| tbb, one shared queue | **77.7** | **155.0** | 306.2 | 602.2 | 1174.6 | 1700.1 | 1949.0~[11.4] |
| tbb, queue per thread | 77.6 | 154.9 | 304.4 | 600.7 | 1176.5 | 1718.4 | 1972.7~[11.0] |
| tbb, tasks | 77.0 | 148.7 | 291.5 | 582.7 | 851.4~[770.9] | 737.2~[671.4] | 710.5~[495.0] |
| wc, subtree 64 | 77.4 | 154.7 | 305.4 | 602.4 | 1191.1 | 1743.0 | 2193.1~[2063.1] |
| wc, subtree 512 | 77.3 | 154.3 | 303.0 | 595.1 | 1174.5 | 1709.4 | 2129.0~[1981.3] |
| wc, subtree 2048 | 77.3 | 154.1 | 301.5 | 590.7 | 1162.9 | 1690.4 | 2104.4~[2003.6] |
| wc, chart | 76.2 | 152.4 | 300.8 | 594.0 | 1174.4 | 1700.2 | 2147.5~[1993.5] |

```
bench/report.py --filter '(bm_scaling_stream|bm_tbb_q_scaling_stream|bm_wc_scaling_stream|bm_tbb_task_scaling_stream)/.*consumers:(1|2|4|8|16|24|31)/weight:4096/' \
    --cols consumers --metrics items_per_second,thread_cv,stall_pct,miss_pct --rounds 3
```

**Seven of eight arms agree within 5.5% up to 24 consumers.** At 31, both queues hit their
collapsed state while the other five stay within 7.7% and scale 26x to 28.9x (ideal 31x). joblet
scales 28.9x and leads the last five columns. **The oneTBB task arm degrades past 8 consumers**
(851.4k at 16, 737.2k at 24, 710.5k at 31) with `stall_pct` at 0.05%, bottlenecked by
`task_arena::enqueue` ([the contract](../benchmark.md#the-streamed-producer-rows)).

**`thread_cv` tracks the regime rather than the arm.** At weight 4096, every arm except TBB tasks
stays under 0.06 in its best round (joblet 0.005 at 8 consumers, 0.015 at 31). At weight 0, joblet
reads 0.50 to 0.58 from 16 consumers and Work Contracts `subtree:2048` reaches 1.31; every arm
loses balance once `miss_pct` exceeds 90%.

### Both machines: streamed handoff

- **At weight 0, fast empty drains decide the row on both machines.** joblet
  [leads every column on the M1 Max](#m1-max-streamed-handoff), whereas on Zen+ it
  [leads only 1 and 2 consumers](#zen-streamed-handoff) once `miss_pct` exceeds 91%. Producer add
  cost grows with thief count on both: [2.0x over 7 consumers](#m1-max-streamed-handoff) and
  [38x over 31](#zen-streamed-handoff).
- **At weight 256, throughput peaks where the producer saturates**:
  [above 7 consumers on the M1 Max](#m1-max-streamed-handoff) and
  [at 8 on Zen+](#zen-streamed-handoff) (Work Contracts `subtree:64` peaks at 16).
- **At weight 4096, all arms converge on both machines** except TBB tasks on Zen+, which
  [degrades past 16 consumers](#zen-streamed-handoff). joblet leads the wide columns on both.
- **Even weight 1024 saturates one producer at 31 consumers on Zen+**, tightening the single-producer
  limit there.

## Bursts, and what a structure costs on the way down

**Result: draining a burst to empty exposes Work Contracts' empty-scan floor**: their `chart`
configuration takes about 0.4ms for any burst size on both machines, versus 0.4us to 0.5us for
joblet. At full width, joblet leads every cell on Zen+, while a queue per thread slightly leads
joblet on the M1 Max.

All earlier benchmarks re-add every removed item, so the structure never empties. Burst rows fill a
burst, time the drain to empty, and repeat. Each arm keeps full machine capacity (`num_threads`
subtrees) rather than sizing capacity to the burst, because Work Contracts allocates
`ceil(capacity / signals_per_subtree)` trees and shrinking capacity would hide its scan floor.

**`drain_us` (total wall time per burst) is the primary metric**, rather than per-item time, which
inflates as burst size shrinks. Cells show `drain_us` / `best_ns_per_op` at weight 0 with one
subtree or queue per thread.

**Draining to empty ends in a miss, which joblet's root mask makes cheap.** joblet checks four root
mask words and stops, while Work Contracts walks every tree with no index
([one_operation.md](one_operation.md#the-structure-on-its-own)). Even though Work Contracts pays
that probe only once per drain, its `chart` floor still exceeds joblet's 64-retry confirm-empty
budget by an order of magnitude.

**Most of joblet's floor comes from the harness retry count.** Because a null `try_remove` can mean
a lost race rather than an empty tree, the drain runs `k_max_drain_attempts = 64` retries before
stopping. Queues and `execute_next_contract` do not require retries, yet keep the same loop so arms
differ only by structure. Treat joblet's floor as a conservative upper bound.

**Unlike the steady-state table, Work Contracts runs in this harness here** because per-thread
counts stay balanced on bounded drains (`thread_cv` appears in each subsection).

### M1 Max: bursts
<!-- machine: benchmark_m1_max.md -->

| | burst 8 | 64 | 512 | 2048 |
|---|---|---|---|---|
| **1 thread** | | | | |
| joblet | 0.50us~[0.54] / 62.5ns~[67.6] | 1.04 / 16.3 | 5.46 / 10.7 | 20.3 / 9.9 |
| tbb, shared | **0.125 / 15.6** | **0.54 / 8.5** | **4.21 / 8.2** | **16.4 / 8.0** |
| tbb, per thread | 0.13~[0.17] / 15.6~[20.8] | 0.58 / 9.1 | 4.29 / 8.4 | 16.6 / 8.1 |
| tbb, per priority | 0.42 / 52.0 | 0.92 / 14.3 | 5.25 / 10.3 | 19.6 / 9.6 |
| tbb, per priority, masked | 0.71 / 88.5 | 1.46 / 22.8 | 7.29 / 14.2 | 27.0 / 13.2 |
| wc, subtree 64 | 5.96 / 744.8 | 6.71 / 104.8 | 12.7 / 24.7 | 33.2 / 16.2 |
| wc, subtree 512 | 1.62 / 203.1 | 2.75 / 43.0 | 11.5 / 22.4 | 41.0 / 20.0 |
| wc, subtree 2048 | 0.67~[0.75] / 83.4~[93.8] | 2.00 / 31.3 | 12.3 / 24.1 | 46.3 / 22.6 |
| wc, subtree 8192 | 0.46 / 57.3 | 2.08 / 32.6 | 14.6 / 28.6 | 53.9 / 26.3 |
| wc, chart | 423 / 52870 | 422 / 6591 | 430 / 839.8 | 451 / 220.3 |
| **8 threads** | | | | |
| joblet | 1.67 / 26.1 | 2.21 / 4.3 | 7.67 / 1.9 | 24.2 / 1.5 |
| tbb, shared | 11.6~[13.1] / 181.6~[204.4] | 19.8~[47.0] / 38.7~[91.8] | 176~[849] / 43.0~[207.2] | 4197 / 256.2 |
| tbb, per thread | **1.54~[1.71] / 24.1~[26.7]** | **1.92~[2.04] / 3.7~[4.0]** | **5.96~[7.42] / 1.5~[1.8]** | **21.0~[22.3] / 1.3~[1.4]** |
| tbb, per priority | 3.33 / 52.1 | 4.75 / 9.3 | 16.7~[18.2] / 4.1~[4.5] | 58.6 / 3.6 |
| tbb, per priority, masked | 2.67~[2.83] / 41.7~[44.3] | 3.33~[3.62] / 6.5~[7.1] | 9.62 / 2.4 | 32.0 / 2.0 |
| wc, subtree 64 | 70.3 / 1098 | 97.9~[182] / 191.2~[355.4] | 1287~[1363] / 314.2~[332.9] | 5723 / 349.3 |
| wc, subtree 512 | 23.4~[26.7] / 365.2~[416.7] | 59.8~[82.8] / 116.9~[161.8] | 359~[400] / 87.6~[97.6] | 1650~[2036] / 100.7~[124.3] |
| wc, subtree 2048 | 11.6~[13.5] / 181.0~[211.6] | 36.4~[50.8] / 71.1~[99.3] | 537~[710] / 131.0~[173.3] | 2571~[2913] / 156.9~[177.8] |
| wc, subtree 8192 | 11.0~[12.2] / 172.5~[190.1] | 48.3~[107] / 94.3~[208.3] | 941~[1038] / 229.6~[253.3] | 2559~[3549] / 156.2~[216.6] |
| wc, chart | 472 / 7372 | 498~[601] / 971.8~[1174] | 1609~[1747] / 392.7~[426.5] | 5934 / 362.2 |

```
bench/report.py --filter 'burst/.*threads:(1|8)/' --cols burst \
    --metrics drain_us,best_ns_per_op --rounds 3 --markdown
```

```
bench/report.py --filter 'burst/.*threads:8/' --cols burst --metrics thread_cv --rounds 1
```

**Fifteen of twenty multi-thread Work Contracts cells are flagged, versus one single-thread cell.**
At burst 64, `subtree:512` and `subtree:2048` varied by 283% and 197% across rounds. Only one of
eight joblet cells carries a flag (`burst 8` at one thread).
At eight threads, Work Contracts `thread_cv` runs 0.028 to 0.431 versus joblet's 0.001 to 0.011
(larger sizes stay under 0.15; `subtree:64` and `chart` reach 0.40 to 0.43). **The fastest Work
Contracts size at eight threads changes across runs** (1650us to 5934us at burst 2048), so treat
their multi-thread rows as an order-of-magnitude gap (~100x behind joblet) rather than ranking
their sizes.

**At one thread, Work Contracts' burst-8 floor tracks tree count**: 423us at 4096 trees, 5.96us at
64, 1.62us at 8, 0.67~[0.75]us at 2, and 0.46us at 1 (64x more trees raises the floor 71x, reversing
`bm_wc_select_hit` and [their tree size under load](one_operation.md#their-tree-size-under-load)). **`chart` reads
423, 422, 430, and 451us across bursts of 8, 64, 512, and 2048**: 256x more work adds only 6.6% to
wall time. Eight items cost 52.9us each on `chart` versus 62.5ns to 67.6ns on joblet.

**At eight threads, Work Contracts drains do not scale**: 16,384 items take 1.65ms to 5.93ms
versus 33us to 54us at one thread, while joblet finishes in 24.2us.

**Per-thread queues lead joblet here**: `1.3~[1.4]`ns versus 1.5ns at eight threads and burst 2048,
with a 7.8% lower floor (`1.54~[1.71]`us versus 1.67us), since checking eight empty queues takes
only eight loads. **Four priorities cost joblet nothing and cost a queue 2.4x** (`per_priority`
reads 3.6ns versus joblet's 1.5ns). **`masked` improves to 2.0ns** (floor `2.67~[2.83]`us) but
still trails joblet in every column because each emptied queue executes a shared read-modify-write
to clear its bit, whereas joblet absorbs clears at the leaf and subtree levels.

At 5.49ns per miss, joblet's 64 retries account for ~0.35us of its 0.50us single-thread floor.

### Zen+: bursts
<!-- machine: benchmark_zen_plus.md -->

At one thread, at each physical core, and at the top of the sweep:

| | burst 8 | 64 | 512 | 2048 |
|---|---|---|---|---|
| **1 thread** |  |  |  |  |
| joblet | 0.4000 / 50.00 | 0.9000~[1.00] / 14.06~[15.62] | 5.40 / 10.55 | 20.40 / 9.96 |
| tbb, one shared queue | **0.2000 / 25.00** | **0.7000 / 10.94** | **4.80~[5.30] / 9.38~[10.35]** | **19.10 / 9.33** |
| tbb, queue per thread | 0.4000 / 50.00 | 0.9000 / 14.06 | 5.20 / 10.16 | 19.80 / 9.67 |
| tbb, queue per priority | 1.00 / 125.0 | 1.80 / 28.12 | 8.70 / 16.99 | 32.10 / 15.67 |
| tbb, queue masked | 1.00 / 125.0 | 1.90 / 29.69 | 9.70 / 18.95 | 36.30 / 17.72 |
| work contracts, subtree 64 | 6.70 / 837.5 | 8.20 / 128.1 | 20.00 / 39.06 | 60.00 / 29.30 |
| work contracts, subtree 512 | 4.20 / 525.0 | 6.20 / 96.88 | 22.10 / 43.16 | 75.70 / 36.96 |
| work contracts, subtree 2048 | 1.30~[1.40] / 162.5~[175.0] | 4.10 / 64.06 | 24.00 / 46.88 | 91.30 / 44.58 |
| work contracts, subtree 8192 | 1.10~[1.20] / 137.5~[150.0] | 4.10 / 64.06 | 29.80 / 58.20 | 111.5 / 54.44 |
| work contracts, chart | 403.3 / 50412 | 404.8 / 6325 | 416.2 / 812.9 | 457.8 / 223.5 |
| **16 threads** |  |  |  |  |
| joblet | **2.70~[2.90] / 21.09~[22.66]** | **3.50~[3.70] / 3.42~[3.61]** | **10.10~[11.50] / 1.23~[1.40]** | **30.40~[36.40] / 0.9277~[1.11]** |
| tbb, one shared queue | 11.60~[12.40] / 90.62~[96.88] | 94.20 / 91.99 | 782.5 / 95.52 | 3259 / 99.46 |
| tbb, queue per thread | 4.40~[5.10] / 34.38~[39.84] | 5.50~[7.00] / 5.37~[6.84] | 12.30~[13.20] / 1.50~[1.61] | 156.4~[173.8] / 4.77~[5.30] |
| tbb, queue per priority | 14.00~[17.30] / 109.4~[135.2] | 16.60~[23.40] / 16.21~[22.85] | 44.10~[69.30] / 5.38~[8.46] | 222.3~[251.7] / 6.78~[7.68] |
| tbb, queue masked | 6.00~[6.40] / 46.88~[50.00] | 6.90~[7.50] / 6.74~[7.32] | 17.50~[20.50] / 2.14~[2.50] | 181.1 / 5.53 |
| work contracts, subtree 64 | 114.7~[185.9] / 896.1~[1452] | 196.1~[259.8] / 191.5~[253.7] | 912.5~[972.7] / 111.4~[118.7] | 3070~[3464] / 93.70~[105.7] |
| work contracts, subtree 512 | 60.60~[87.90] / 473.4~[686.7] | 142.1~[173.1] / 138.8~[169.0] | 667.7~[724.7] / 81.51~[88.46] | 2873 / 87.66 |
| work contracts, subtree 2048 | 25.80~[32.40] / 201.6~[253.1] | 131.2~[138.2] / 128.1~[135.0] | 758.9 / 92.64 | 3072 / 93.73 |
| work contracts, subtree 8192 | 17.30~[19.00] / 135.2~[148.4] | 128.9 / 125.9 | 971.8 / 118.6 | 3608 / 110.1 |
| work contracts, chart | 419.4~[797.2] / 3277~[6228] | 500.0~[879.2] / 488.3~[858.6] | 1178~[1650] / 143.7~[201.5] | 3653~[4103] / 111.5~[125.2] |
| **32 threads** |  |  |  |  |
| joblet | **5.10 / 19.92** | **8.90~[9.60] / 4.35~[4.69]** | **19.20~[20.70] / 1.17~[1.26]** | **50.90~[53.50] / 0.7767~[0.8163]** |
| tbb, one shared queue | 26.00~[43.10] / 101.6~[168.4] | 230.9~[424305] / 112.7~[207180] | 1992~[3800732] / 121.6~[231978] | 8339~[9152241] / 127.2~[139652] |
| tbb, queue per thread | 10.10 / 39.45 | 14.20~[15.90] / 6.93~[7.76] | 33.40~[58.00] / 2.04~[3.54] | 540.1~[598.0] / 8.24~[9.12] |
| tbb, queue per priority | 47.70 / 186.3 | 131.4~[142.1] / 64.16~[69.38] | 844.9~[928.9] / 51.57~[56.70] | 3088~[3374] / 47.12~[51.48] |
| tbb, queue masked | 9.80~[11.20] / 38.28~[43.75] | 15.10~[17.90] / 7.37~[8.74] | 36.20~[39.40] / 2.21~[2.40] | 605.9~[647.6] / 9.25~[9.88] |
| work contracts, subtree 64 | 418.3 / 1634 | 607.5~[761.1] / 296.6~[371.6] | 4195~[4446] / 256.0~[271.3] | 16038~[45527] / 244.7~[694.7] |
| work contracts, subtree 512 | 222.1 / 867.6 | 418.5 / 204.3 | 2296 / 140.1 | 8733 / 133.3 |
| work contracts, subtree 2048 | 71.80 / 280.5 | 258.7~[279.3] / 126.3~[136.4] | 2018 / 123.2 | 8178 / 124.8 |
| work contracts, subtree 8192 | 41.30 / 161.3 | 255.7 / 124.9 | 1915 / 116.9 | 7916 / 120.8 |
| work contracts, chart | 812.6 / 3174 | 1013~[1098] / 494.8~[536.1] | 4575 / 279.2 | 16167~[35859] / 246.7~[547.2] |

```
bench/report.py --filter 'burst/.*threads:(1|16|32)/' --cols burst --metrics drain_us,best_ns_per_op --rounds 3 --markdown
```

```
bench/report.py --filter 'burst/.*threads:32/' --cols burst --metrics thread_cv --rounds 1
```

**This is joblet's widest lead.** At 32 threads and burst 2048, joblet leads the best oneTBB queue
by **10.6x**, the best Work Contracts size by **155x**, and Work Contracts' `chart` setup by
**318x** (50.90us versus 540.1us, 7916us, and 16167us). **joblet leads all eight multi-thread
cells.** At one thread, it ties the per-thread queue on bursts 8 and 64, trails it by 2% to 4% on
512 and 2048 (and the shared queue by 7% to 100%), and beats every Work Contracts size and both
priority queue arms on all four bursts.

**At one thread, `wc chart` is nearly flat** (403.3us for 8 items versus 457.8us for 2048). At
width, the shared queue collapses from endpoint contention (26us to 8339us, up to 9.15s in the
collapsed state).

**The per-thread queue degrades sharply at burst 2048**: 2.04ns at burst 512 jumps to 8.24ns at
2048 (a 4.0x slowdown versus joblet's 0.78ns). **`masked` degrades at the same point** (2.21ns to
9.25ns) because every queue empties at the end of each burst: here `masked` leads `per_priority` by
5.09x and trails joblet by 11.9x (compared to 61% behind joblet and 30x ahead on
[the scaling loop](#zen-steady-state)).

`thread_cv` at 32 threads (load balance across workers):

| | burst 8 | burst 64 | burst 512 | burst 2048 |
|---|---|---|---|---|
| joblet | 0.1056 | 0.0845 | 0.0371 | 0.0125 |
| tbb, one shared queue | 0.1252 | 0.4319 | 0.1019 | 0.0478 |
| tbb, queue per thread | 0.1469 | 0.1212 | 0.0551 | 0.0720 |
| tbb, queue per priority | 0.0503 | 0.0501 | 0.0325 | 0.0472 |
| tbb, queue masked | 0.1461 | 0.0714 | 0.0454 | 0.1212 |
| work contracts, subtree 64 | 0.2321 | 0.1842 | 0.2019 | 0.1994 |
| work contracts, subtree 8192 | 0.1501 | 0.0710 | 0.0105 | 0.0148 |

**Small bursts are uneven on every arm** because 8 items cannot divide evenly across 32 threads.
Work Contracts `subtree:64` stays at or above 0.184 across all bursts (0.232 at burst 8) because
each thread's start hint over 64 trees decides its share, whereas `subtree:8192` drops to 0.0148
using one shared tree. **Work Contracts' balance and throughput require opposite tree sizes**,
whereas joblet's bias lanes achieve 0.0125 on the same configuration that leads throughput.

### Both machines: bursts

- **The `chart` floor is about 0.4ms on both machines** ([423us](#m1-max-bursts) and
  [403.3us](#zen-bursts) at one thread), and single-thread floors order by tree count on both.
- **At full width, the per-thread queue behaves differently on the two machines.** On the M1 Max it
  [slightly leads joblet](#m1-max-bursts) (1.3ns versus 1.5ns at burst 2048); on Zen+ joblet
  [leads every multi-thread cell](#zen-bursts) and the queue degrades at burst 2048.
- **Four priorities add no cost to joblet on both machines**, whereas `per_priority` pays
  [2.4x on the M1 Max](#m1-max-bursts) and more on Zen+, with `masked` recovering most of it.
- **At full width, Work Contracts trails joblet by two orders of magnitude on both machines**, and
  its tree sizes do not keep a consistent rank across runs.

## When every thread overflows at once

**Result: simultaneous overflow across all threads scales on both machines.** On the M1 Max, 8 threads complete an overflow add every 2.88ns (against 17.92ns at 1 thread), or every 2.35ns when nothing can be displaced. On Zen+, aggregate throughput scales up to 24 threads at 4.69ns (evict) and 4.10ns (spill).

The previous four rows run one thread on one subtree. Because overflow affects the whole tree, a real caller hits it across all threads at once. The two arms test both outcomes: evict lower-priority work, or spill directly when nothing can be displaced. The benchmark flushes each context before the fill so the timed loop does not spend cached entries. An eviction never leaves the caller's own subtree.

**This row reports `ns_per_op` instead of `best_ns_per_op`.** A minimum makes sense when every round does identical work and slow rounds reflect external noise. Here, eviction consumes displaced work, so threads converge on or scatter across subtrees differently in each round; a minimum would pick only the most scattered round. **Read the trend, not individual cells.**

### M1 Max: contended overflow
<!-- machine: benchmark_m1_max.md -->

Aggregate ns per overflowing add, so lower is more work done by the whole team:

| an overflowing add, aggregate ns | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| `bm_add_evict_contended`, displaces work of its own | 17.92 | 9.61 | 6.50 | 5.10 | 4.10 | 3.62 | 3.11 | 2.88 |
| `bm_add_evict_contended`, nothing of its own to displace | 13.70 | 7.16 | 4.85 | 3.72 | 3.02 | 2.57 | 2.29 | 2.35 |

```
bench/report.py --filter 'bm_add_evict_contended/' --cols threads --metrics ns_per_op --rounds 3
```

**Throughput scales to 5.8x to 6.2x the single-thread rate at 8 threads in both arms.** Each thread evicts in its own subtree and spills onto its own lists, so threads write no shared lines: spill counts live in the subtrees ([spill_list.md](../details/spill_list.md#per-subtree-spill-counts-and-masks)) and the borrow scan reads one tree-wide mask that a full tree never writes ([free_mask_invariant.md](../details/free_mask_invariant.md#free-subtree-mask)).

**The spill-only arm is 24% faster at 1 thread and 18% faster at 8 threads.** It spills the new joblet directly, whereas eviction also reserves an entry and publishes into it before it spills the displaced joblet.

### Zen+: contended overflow
<!-- machine: benchmark_zen_plus.md -->

Aggregate ns per overflowing add, so lower is more work done by the whole team:

| an overflowing add, aggregate ns | 1 | 2 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|---|
| `bm_add_evict_contended`, displaces work of its own | 50.06 | 25.69 | 12.85 | 8.27~[9.10] | 5.72~[6.72] | 4.69 | 5.65~[8.28] |
| `bm_add_evict_contended`, nothing of its own to displace | 38.57 | 19.25 | 9.69~[11.08] | 6.25~[6.88] | 4.72~[6.14] | 4.10~[5.63] | 5.26~[8.20] |

```
bench/report.py --filter 'bm_add_evict_contended/threads:(1|2|4|8|16|24|32)/' --cols threads --metrics ns_per_op --rounds 3
```

**Aggregate throughput scales to 8.75x the single-thread rate at 16 threads and 8.86x at 32 threads in the evict arm.** Up to 4 threads, each doubling halves aggregate time (50.06ns, 25.69ns, 12.85ns). Gains taper above 4 threads (6.05x at 8 threads), with the lowest aggregate time at 24 threads (4.69ns).

**The spill-only arm is 23.0% faster at 1 thread** (38.57ns against 50.06ns), 25.1% faster at 2 threads, and 24.6% faster at 4 threads. It spills the new joblet directly, whereas eviction also reserves an entry and publishes into it before it spills the displaced joblet.

**From 8 threads up, the spill-only lead shrinks until both arms meet at 32 threads.** Its best round leads by 24.4% at 8 threads, 17.5% at 16, 12.6% at 24, and 6.9% at 32, where both cells are flagged. **Read the trend, not individual cells.**

### Both machines: contended overflow

- **Aggregate overflow throughput scales with thread count on both machines.** The M1 Max reaches [5.8x to 6.2x the single-thread rate at 8 threads](#m1-max-contended-overflow) in both arms. Zen+ reaches [6.05x at 8, 8.75x at 16, and 8.86x at 32 threads](#zen-contended-overflow) in the evict arm.
- **At low thread counts, spill-only leads evict by the same fraction on both machines**: [24% at 1 thread on the M1 Max](#m1-max-contended-overflow) and [23.0% on Zen+](#zen-contended-overflow). Eviction adds the same relative overhead on both. The M1 Max keeps that lead at 8 threads, while on Zen+ it narrows above 8 threads and disappears at 32.
