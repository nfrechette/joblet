# Benchmarks: priorities

This document answers five questions about priorities. See [starvation.md](starvation.md) for starvation bounds and [steal_policy.md](steal_policy.md) for urgent-work wait under steal masks. Each question has one subsection per
machine and one subsection that compares the conclusions of both machines.

Read [benchmark.md](../benchmark.md) for the statistic, the cell markers, and each arm. The
platform documents describe the hardware:
[the M1 Max](../benchmark_m1_max.md#the-machine) and [Zen+](../benchmark_zen_plus.md#the-machine).
Each machine's tables come from the same `bench/regen.py` pass as that machine's tables in the
other benchmark documents. You can compare numbers within the same machine across documents.

**Do not compare a number from one machine with a number from the other machine.** The two machines
differ in core count, cache-line size, SMT, and memory topology. A ratio across machines does not
isolate any single factor. The "Both machines" subsections compare conclusions, not raw numbers.

| question | M1 Max, 8 threads | Zen+, 32 threads |
|---|---|---|
| [What priorities cost](#what-priorities-cost), one thread at rest | [1.03x from `realtime` to `low`](#m1-max-at-rest), against 3.84x for a queue per priority | [1.00x](#zen-at-rest), against 18.1x |
| [One priority at a time, under load](#one-priority-at-a-time-under-load) | [`low` 9.4% to 11.9% faster than the other three](#m1-max-under-load) | [in the descent's order from four threads, `low` up to 5.2% slower](#zen-under-load) |
| [A mixed workload anti scales](#a-mixed-workload-anti-scales) | [3.4x slower from 1 to 8 threads](#m1-max-mixed-workload) | [4.2x slower from 1 to 32 threads](#zen-mixed-workload) |
| [How long urgent work waits](#how-long-urgent-work-waits), median | [709ns against 7 loaders](#m1-max-latency) | [1.4us against 31 loaders](#zen-latency) |
| [A frame in phases](#a-frame-in-phases), 1 to 8 threads | [2.49x to 3.06x slower at 4 to 14 priorities](#m1-max-phases), so the count adds no anti scaling | not measured |

<!-- Each machine subsection names its platform document in a `machine:` marker. bench/regen.py
     measures a subsection only on the host that the named document's machine-match marker matches,
     and refuses a table command that is not in a machine subsection. -->

## What priorities cost

**Result: a joblet removal costs within 3% across all four priorities on both machines.** A queue
per priority costs 3.84x more at `low` than at `realtime` on the M1 Max, and 18.1x more on Zen+,
because its scan grows with thread count.

One thread removes joblets while only one priority is resident. The descent finds work at that
priority exit and nowhere else. The oneTBB arm uses one queue per priority per thread and scans in
priority order, which matches `try_remove_from_subtree`. The `masked` arm places joblet's root mask
over those queues and skips any priority whose mask is zero. This arm separates the effect of the
bit set from the effect of the queue. Work Contracts and the queue per thread have no priorities.
Columns `priority 0` through `priority 3` map to `realtime` through `low`.

### M1 Max: at rest
<!-- machine: benchmark_m1_max.md -->

| `remove_hit` / `pop_hit` | realtime | high | normal | low | spread |
|---|---|---|---|---|---|
| joblet | 9.87 | **9.70** | **9.58** | **9.68** | **1.03x** |
| tbb, queue per priority | **8.28** | 15.01 | 24.82 | 31.80 | 3.84x |
| tbb, queue per priority, masked | 9.60 | 10.36 | 12.65 | 14.69 | 1.53x |
| tbb, queue shared / per thread | n/a, no priorities | | | | |
| work contracts | n/a, no priorities | | | | |

```
bench/report.py --filter 'bm_(remove_hit|tbb_q_pop_hit)/' --cols priority --rounds 3
```

**The four joblet priorities stay within 0.29ns of each other, with no known cause for the order.**
`normal` is the fastest at 9.58ns, and `realtime` is the slowest at 9.87ns. Treat 1.03x as a 0.29ns
spread rather than a priority order; see
[descent_and_tail_calls.md](../details/descent_and_tail_calls.md#m1-max-drain-split-behavior).

**The queue per priority is 1.59ns faster than joblet at `realtime` and 3.28x slower at `low`.**
Four priorities across eight queues create 32 locations to check. joblet reads one extra mask word
for each lower priority.

**The masked arm reduces the queue spread from 3.84x to 1.53x with one load per priority.** It
remains 1.52x slower than joblet at `low` because a queue probe costs more than a mask test.

### Zen+: at rest
<!-- machine: benchmark_zen_plus.md -->

| `remove_hit` / `pop_hit` | realtime | high | normal | low | spread |
|---|---|---|---|---|---|
| joblet | **9.77** | **9.81** | **9.81** | **9.81** | 1.00x |
| tbb, queue per priority | 10.69 | 55.32 | 120.8~[129.8] | 193.6 | 18.1x |
| tbb, queue masked | 16.94 | 17.04 | 17.33 | 18.36 | 1.08x |
| tbb, queue shared / per thread | n/a, no priorities |  |  |  |  |
| work contracts | n/a, no priorities |  |  |  |  |

```
bench/report.py --filter 'bm_(remove_hit|tbb_q_pop_hit)/' --cols priority --rounds 3
```

**The four joblet priorities stay within 0.04ns of each other.** `realtime` reads 9.77ns, and
`high`, `normal`, and `low` each read 9.81ns. The extra mask loads at lower priorities hit L1 with
no dependent consumers, and a frameless removal hides nearly all of their latency. See
[descent_and_tail_calls.md](../details/descent_and_tail_calls.md#drain-split).

**The queue per priority is 18.1x slower at `low` than at `realtime`, and 19.7x slower than
joblet.** This machine has 32 threads, so a `pop` at `low` checks four priorities across 32 queues,
or 128 locations. joblet is faster in all four columns, with a 0.92ns lead at `realtime`.

**The masked arm reduces the spread from 18.1x to 1.08x at the cost of one atomic per pop.** At
`realtime`, 16.94ns versus 10.69ns is +6.25ns. The model in
[the atomic section](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document)
estimates one read-modify-write on this CPU at 6.37ns, within 1.9% of the measured delta. Each pop
executes `fetch_sub` on the counter beside the queue. This row validates that model against a
benchmark outside its fit. joblet is 8.55ns faster than `masked` at `low` and keeps no counter.

### Both machines: at rest

- **joblet is flat on both machines**: [1.03x](#m1-max-at-rest) and [1.00x](#zen-at-rest).
- **The spread of a queue per priority grows with thread count**: [3.84x](#m1-max-at-rest) across
  8 queues per priority and [18.1x](#zen-at-rest) across 32. joblet reads one extra mask word per
  priority on any machine.
- **An index over the queues flattens them on both machines**: [1.53x](#m1-max-at-rest) and
  [1.08x](#zen-at-rest). The flat profile comes from the index, not from the tree.
- These rows measure the mechanism at rest. The next section measures the choice of priority under
  load.

## One priority at a time, under load

**Result: under load, one priority is at most 11.9% faster than another on the M1 Max and 5.2% on
Zen+.** The direction differs between machines: `low` is the fastest on the M1 Max and the slowest
on Zen+.

This benchmark runs the loop from [How it scales](scaling.md#m1-max-steady-state): N threads over N
subtrees remove, dispatch, and add back joblets. Each row populates only one priority. The metric is
`best_ns_per_op` at weight 0 with 64 joblets per thread.

### M1 Max: under load
<!-- machine: benchmark_m1_max.md -->

| threads | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| realtime | 13.25 | 6.72 | 4.53 | 3.41 | 2.74 | 2.29 | 1.98 | 1.75 |
| high | 13.15 | 6.61 | 4.48 | 3.36 | 2.71 | 2.26 | 1.96 | 1.72 |
| normal | 13.25 | 6.79 | 4.58 | 3.46 | 2.78 | 2.33 | 2.01 | 1.76 |
| low | **11.91** | **6.02** | **4.06** | **3.06** | **2.45** | **2.06** | **1.77** | **1.55** |

```
bench/report.py --filter 'bm_scaling_local/.*weight:0/joblets:64/' --cols threads \
    --metrics best_ns_per_op --rounds 3
```

**The three upper priorities stay within 2.5% of each other at each thread count, while `low` is
9.4% to 11.9% faster than all three.** No cell moved more than 5% across three rounds. The lead is
the same fraction at one thread and at eight threads, so it comes from per-operation cost rather
than contention.

**This order contradicts the mask walk, and its cause is not measured.** A `low` removal tests four
root masks, whereas a `realtime` removal tests one; see
[reservation_memory_order.md](../details/reservation_memory_order.md) and
[descent_and_tail_calls.md](../details/descent_and_tail_calls.md#m1-max-drain-split-behavior).

**The extra mask loads add no cost here.** They use `ldapr`, which the core cannot reorder against
other loads or against the removal atomics, so they extend the single dependency chain of the
removal. One operation takes about 13ns of mostly dependent atomics, and a chain of that length
absorbs six extra ordered loads.
[descent_and_tail_calls.md measures this](../details/descent_and_tail_calls.md#m1-max-drain-split-behavior):
relaxed loads remove the spread, whereas an ALU chain of the same length does not.

### Zen+: under load
<!-- machine: benchmark_zen_plus.md -->

| threads | 1 | 2 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|---|
| realtime | **15.29** | **7.64** | **3.82** | **1.90** | **0.9678** | **0.8211** | **0.7145** |
| high | 15.57 | 7.79 | 3.87 | 1.94 | 0.9848 | 0.8434 | 0.7367 |
| normal | 15.84 | 7.92 | 3.89 | 1.96 | 0.9977 | 0.8505 | 0.7418 |
| low | 15.84 | 7.92 | 3.95 | 1.95 | 0.9999 | 0.8642 | 0.7515~[0.8326] |

```
bench/report.py --filter 'bm_scaling_local/.*threads:(1|2|4|8|16|24|32)/weight:0/joblets:64/' --cols threads \
    --metrics best_ns_per_op --rounds 3
```

**From 16 threads up, `realtime` is the fastest and `low` is the slowest.** The spread is 3.4% at
four threads, 3.3% at 16, and 5.2% at 32. At 32 threads, `low` is flagged at `0.7515~[0.8326]`.
`try_remove_from_subtree` tests `realtime` first, so a tree with only `low` work reads three empty
masks before it finds a joblet.

**From four threads up, each priority below `realtime` costs about 1% to 2% more, in the order that
the descent predicts.** At one thread, `realtime` is fastest and `high` falls between `realtime` and
`normal`.

**The deferred leaf clear does not run in this row.** Its check reads three masks at `realtime` and
none at `low`, which runs in the opposite direction. It also executes only when a removal empties a
leaf. This row keeps 64 joblets per thread in one leaf, so the leaf never empties.

**Open question: why this loop widens the order compared to a single removal.** A single removal
reads 9.81ns to 9.96ns, a 1.5% spread from `realtime` to `low` in the same order. This loop adds a
dispatch and an add to each removal. `bm_add` is flat at 8.94ns across all four priorities, so the
order comes from the descent. At 32 threads, the loop widens the spread to 5.0%.

### Both machines: under load

- **Do not select a priority for throughput on either machine.** All four priorities stay within
  [13.5%](#m1-max-under-load) on the M1 Max and [5.2%](#zen-under-load) on Zen+.
- **The order differs between machines.** On the M1 Max,
  [`low` is the fastest by 9.4% to 11.9%](#m1-max-under-load). On Zen+,
  [the rows follow descent order from four threads up and `low` is the slowest](#zen-under-load).
  The three extra mask loads at `low` appear on Zen+ and not on the M1 Max.
- **Guidance for callers:** `realtime` does not increase tree throughput. Use `realtime` for
  [latency under load](#how-long-urgent-work-waits). Background work at `low` pays no throughput
  penalty on either machine.

## A mixed workload anti scales

**Result: when more than one priority is resident, total throughput drops as threads increase.**
Throughput drops 3.4x from 1 to 8 threads on the M1 Max and 4.2x from 1 to 32 threads on Zen+.
Every arm that enforces strict priority order degrades the same way, whereas the arm without
priority order scales. This is the largest effect in the library.

`bm_priority_mix` is the only steady-state benchmark with more than one priority resident. All
other multi-thread rows hold one priority at a time. Each row runs the same loop and picks the
priority for each operation from a 16-slot table:

- `uniform` holds only `normal`. It serves as the control.
- `mixed` holds 1 `realtime`, 2 `high`, 8 `normal`, and 5 `low`.
- `spread` holds four equal quarters.

One operation is a full cycle: retry `try_remove` until it returns a joblet, call `dispatch`, and
call `add` at a new priority from the table. Retries do not count as operations, so `max_retries`
appears beside throughput rather than inside it.

**This section reports aggregate `ns_per_op` (the mean across windows, reciprocal team throughput)
rather than `best_ns_per_op`**, because contention interference is the quantity under test (see
[benchmark.md](../benchmark.md#how-to-read-this)). Lower is faster, and a row that rises across the
sweep anti-scales.

One run populates both tables for each machine. Each cell outputs `ns_per_op / thread_cv /
max_retries / resident_low_pct`, which the two tables split. The mixes appear as `mix:0`, `mix:1`,
and `mix:2`. All arms share the mix table, priority draw, and resident counts through
`bench_utils.h`, so the rows differ only by data structure. **Each table uses one round**, so a
single cell can be an outlier without a flag.

### M1 Max: mixed workload
<!-- machine: benchmark_m1_max.md -->

| threads | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| **joblet** | | | | | | | | |
| uniform, 64 a thread | 13.6 | 6.8 | 4.6 | 3.5 | 3.0 | 2.4 | 2.0 | 1.8 |
| mixed, 64 a thread | 25.2 | 40.1 | 49.7 | 61.5 | 78.0 | 81.3 | 83.6 | 86.5 |
| mixed, 1024 a thread | 25.4 | 39.6 | 50.5 | 69.0 | 77.8 | 81.6 | 83.3 | 87.4 |
| spread, 64 a thread | 27.2 | 50.0 | 53.9 | 65.7 | 78.6 | 81.3 | 82.5 | 82.9 |
| **tbb, queue per thread per priority** | | | | | | | | |
| uniform, 64 a thread | 16.5 | 10.3 | 7.1 | 6.1 | 6.0 | 5.6 | 5.3 | 5.0 |
| mixed, 64 a thread | 22.4 | 61.8 | 61.6 | 79.7 | 87.2 | 86.4 | 82.5 | 79.6 |
| mixed, 1024 a thread | 22.7 | 57.7 | 70.6 | 73.1 | 86.8 | 84.3 | 81.8 | 80.5 |
| spread, 64 a thread | 26.1 | 66.5 | 82.3 | 86.3 | 102.3 | 96.7 | 89.9 | 85.7 |
| **tbb, queue per thread per priority, masked** | | | | | | | | |
| uniform, 64 a thread | 20.9 | 10.6 | 7.1 | 5.4 | 4.8 | 3.7 | 3.2 | 2.8 |
| mixed, 64 a thread | 27.1 | 79.6 | 72.9 | 90.6 | 106.6 | 112.3 | 113.6 | 114.0 |
| mixed, 1024 a thread | 27.5 | 71.1 | 78.8 | 85.3 | 104.9 | 111.9 | 113.2 | 113.2 |
| spread, 64 a thread | 29.0 | 71.8 | 90.5 | 110.6 | 122.9 | 128.6 | 127.3 | 125.5 |
| **tbb, queue per thread -- the control, no priority ordering** | | | | | | | | |
| uniform, 64 a thread | 12.8 | 6.4 | 4.4 | 3.4 | 2.7 | 2.2 | 2.0 | 1.8 |
| mixed, 64 a thread | 12.8 | 6.4 | 4.4 | 3.3 | 2.7 | 2.2 | 2.0 | 1.7 |
| spread, 64 a thread | 12.8 | 6.5 | 4.4 | 3.4 | 2.7 | 2.3 | 2.0 | 1.8 |

The counters, from the same run, as the range across the eight thread counts:

| | `thread_cv` | `max_retries` | `resident_low_pct` |
|---|---|---|---|
| joblet, uniform, 64 a thread | < 0.096 | **0** | 0, nothing is drawn low |
| joblet, mixed, 64 a thread | < 0.010 | **0** | 98.4 to 99.8 |
| joblet, mixed, 1024 a thread | < 0.010 | **0** | 99.9 to 100 |
| joblet, spread, 64 a thread | < 0.013 | **0** | 99.2 to 100 |
| tbb, queue per priority | < 0.031 | **0** | n/a, a queue keeps no such statistic |
| tbb, queue per priority, masked | < 0.177 | **0** | n/a |
| tbb, queue per thread | < 0.050 | **0** | n/a |

```
bench/report.py --filter 'bm_(priority_mix|tbb_q_mix)/' --cols threads \
    --metrics ns_per_op,thread_cv,max_retries,resident_low_pct --rounds 1
```

**The mixed draw drops from 39.6M to 11.6M operations per second over eight threads (3.4x slower).**
The control rises from 78.3M to 549.5M (7.0x faster). At eight threads, the mixed draw is 48.3x
slower than the control, against 16.0x for `queue per priority` (3.6x slower) and 40.1x for `masked`
(4.2x slower).

**All three strict-priority arms anti-scale.** Their relative order varies from run to run, so
focus on the shared downward trend. joblet and the plain queue trade the lead across thread counts.
The queue is faster at one thread, where joblet pays its fixed per-operation cost, and at eight
threads on both mixed draws. joblet leads on five of eight `mixed` columns and six of eight
`spread` columns, by up to 44% at two threads. Which columns joblet leads also varies across runs.

**The control is unaffected by the mix.** It scales 7.3x. At eight threads it reads 1.71ns
(`uniform`), 1.81ns (`mixed`), and 1.80ns (`spread`), within 6% of each other.

**The masked arm removes the linear scan yet anti-scales more.** It is the slowest of the three
priority arms in every `mixed` column. On the `uniform` control, joblet is the fastest of the three
at every thread count.

**A larger population does not change the result.** On joblet, 1024 joblets per thread stays within
6% of 64 at every thread count and within 1.1% from five threads up: 87.4ns versus 86.5ns at eight
threads, and 25.4ns versus 25.2ns at one. The widest gap is 5.9% at four threads. The plain queue
agrees at one thread (22.7ns versus 22.4ns) and eight threads (80.5ns versus 79.6ns), and stays
within 1.2% in between. The masked arm agrees at both ends (27.5ns versus 27.1ns and 113.2ns versus
114.0ns) and stays within 3.5% in between.

**The resident population converges to 98.4% to 100% `low`** in every mixed row at every thread
count, and to 99.5% to 100% from two threads up.

**`max_retries` is 0 in this run, but that is not an upper bound.** Other runs of `spread` at eight
threads reached four digits, and earlier runs hit the suite's 4096-attempt limit at seven threads.
For this reason, these rows use a separate retry budget and report the count. A worker can fail
thousands of consecutive attempts while work remains in the tree.

### Zen+: mixed workload
<!-- machine: benchmark_zen_plus.md -->

| threads | 1 | 2 | 4 | 8 | 16 | 24 | 32 |
|---|---|---|---|---|---|---|---|
| **joblet** |  |  |  |  |  |  |  |
| uniform, 64 a thread | **16.5** | **8.3** | **4.1** | **2.1** | **1.0** | **0.9** | **0.8** |
| mixed, 64 a thread | 35.6 | 52.6 | 61.4 | 122.3 | 175.0 | 160.2 | 149.0 |
| mixed, 1024 a thread | 35.6 | 52.6 | 61.4 | 122.5 | 173.9 | 156.9 | 136.1 |
| spread, 64 a thread | 37.1 | 59.2 | 69.6 | 131.8 | 181.7 | 160.8 | 139.7 |
| **tbb, queue per thread per priority** |  |  |  |  |  |  |  |
| uniform, 64 a thread | 25.3 | 15.3 | 9.8 | 6.3 | 4.8 | 6.3 | 54.8 |
| mixed, 64 a thread | 33.0 | 67.6 | 59.6 | 132.5 | 160.7 | 131.8 | 141.7 |
| mixed, 1024 a thread | 33.2 | 68.1 | 60.2 | 131.8 | 160.1 | 131.6 | 141.4 |
| spread, 64 a thread | 34.7 | 77.5 | 65.5 | 140.3 | 156.7 | 129.7 | 133.9 |
| **tbb, queue masked** |  |  |  |  |  |  |  |
| uniform, 64 a thread | 40.3 | 19.9 | 10.0 | 5.2 | 2.8 | 2.3 | 1.9 |
| mixed, 64 a thread | 48.8 | 64.9 | 61.2 | 134.0 | 197.3 | 168.4 | 159.9 |
| mixed, 1024 a thread | 50.3 | 65.4 | 61.4 | 134.5 | 194.4 | 166.0 | 157.9 |
| spread, 64 a thread | 52.7 | 73.6 | 71.2 | 149.4 | 213.5 | 182.2 | 167.8 |
| **tbb, queue per thread -- the control, no priority ordering** |  |  |  |  |  |  |  |
| uniform, 64 a thread | 29.5 | 11.8 | 5.9 | 3.0 | 1.6 | 1.4 | 1.1 |
| mixed, 64 a thread | 23.6 | 11.7 | 5.9 | 3.0 | 1.6 | 1.3 | 1.2 |
| spread, 64 a thread | 24.1 | 12.0 | 6.0 | 3.0 | 1.7 | 1.4 | 1.2 |

The counters, from the same run, as the range across the seven thread counts:

| | `thread_cv` | `max_retries` | `resident_low_pct` |
|---|---|---|---|
| joblet, uniform, 64 a thread | < 0.188 | **0** | 0, nothing is drawn low |
| joblet, mixed, 64 a thread | < 0.136 | **0** | 99.2 to 100 |
| joblet, mixed, 1024 a thread | < 0.139 | **0** | 99.9 to 100 |
| joblet, spread, 64 a thread | < 0.069 | **0** | 98.4 to 100 |
| tbb, queue per priority | < 0.289 | **0** | n/a, a queue keeps no such statistic |
| tbb, queue masked | < 0.154 | **0** | n/a |
| tbb, queue per thread | < 0.201 | **0** | n/a |

```
bench/report.py --filter 'bm_(priority_mix|tbb_q_mix)/.*threads:(1|2|4|8|16|24|32)/' --cols threads --metrics ns_per_op,thread_cv,max_retries,resident_low_pct --rounds 1
```

**Every `thread_cv` peak occurs at 24 threads and comes from hardware asymmetry, not from an arm.**
At 24 threads, eight physical cores run two workers each and eight run one. Without the 24-thread
column, no row exceeds 0.11.

**The joblet control improves from 16.5ns to 0.79ns (21.0x faster), while the mixed draw degrades
from 35.6ns to 149.0ns (4.2x slower).** At 32 threads, the mixed draw is 189x slower than the
control, against 84x for `masked` and 33x at 16 threads for `queue per priority`.

**All three strict-priority arms anti-scale, whereas the unordered control scales.** Across the
sweep, joblet slows by 4.2x, `masked` by 3.3x, and the queue per priority by 4.3x. `masked` shares
only the strict priority rule with joblet: it has no tree, no descent, no eviction, no bias, and a
single-level index. The control scales 26.1x and ignores the mix: at 16 threads it reads 1.6ns
(`uniform`), 1.6ns (`mixed`), and 1.7ns (`spread`).

**The `queue per priority` ratio uses 16 threads instead of 32** because its `uniform` control jumps
from 4.8ns at 16 threads to 54.8ns at 32 (the collapse from its [scaling row](scaling.md#zen-steady-state)).
to 1.2ns at 32.

**All three priority arms peak at 16 threads and improve slightly past that point.** The joblet
`mixed` row reads 175.0ns at 16 threads, 160.2ns at 24, and 149.0ns at 32. `masked` follows the
same shape, and the queue per priority dips at 24 before rising at 32. Sixteen is the physical core
count. Above 16, each added thread is an SMT sibling of a thread already in the convoy, so it adds
more throughput than contention. Even at 32 threads, 149.0ns is 4.2x slower than one thread. joblet
leads `masked` by 12.7% at 16 threads and 7.3% at 32.

**At one thread, the mix costs joblet 2.16x, compared to 1.21x and 1.30x for the two priority queue
arms.** joblet clears more masks, and each mask write on this CPU is a 6.5ns atomic operation.

**The deferred leaf clear does not reduce this row, by design.** It removed the cascade from
[an empty pair](one_operation.md#zen-caller-pays). When an add draws a priority higher than the deferred
one, it finds lower-priority work in the subtree and clears the mask instead of deferring.

**A larger population does not change the result.** On joblet, 1024 joblets per thread stays within
2.1% of 64 from 1 to 24 threads and is 8.7% faster at 32 threads (136.1ns versus 149.0ns). Both
priority queue arms stay within 1.3%.

**The resident population converges to 98.4% to 100% `low`** in every mixed row at every thread
count.

**`max_retries` is 0 in this run.** M1 Max runs of this row have reached four digits, so treat zero
as the common case, not an upper bound.

### Why a mixed workload anti scales

The same two mechanisms operate on both machines.

**First, per-operation cost rises even at one thread, with no steal activity.** The mix is
[1.9x](#m1-max-mixed-workload) slower than the control on the M1 Max and
[2.16x](#zen-mixed-workload) slower on Zen+. The descent does more work when all four priority
masks in a leaf are live, and separate priority masks empty independently, which increases
`clear_work_masks` traffic.

**Second, strict priority order creates a structural convoy across threads.** When the local path
finds its own subtree empty at a priority while the root mask shows work at that priority in
*another* subtree, the thread leaves its own subtree and scans the root before it checks its own
lower-priority work. One pending `realtime` joblet pulls all eight threads off their local work to
scan the root: one thread wins it, and seven threads pay a full root scan for no result. Under a
mixed draw, higher-priority work is nearly always present, so the convoy persists in steady state.

**The queue per priority forms the same convoy in a different structure.** Its `try_pop` scans an
entire priority level across all thread queues before it checks the next priority down. A thread
with only `low` work in its own queue still scans every queue at the three higher priorities first.

**The masked arm pays both the convoy and an extra shared atomic.** Under a mixed draw, queues
transition between empty and non-empty at different priorities on nearly every operation. Each
transition executes a read-modify-write on a shared word. joblet pushes that cascade one level
down: an empty leaf updates a subtree mask, and only a subtree that becomes empty at that priority
updates the root. The four priority root masks occupy separate cache lines;
[work_mask_invariant.md](../details/work_mask_invariant.md) shows what that
separation saved on this row.

**Convergence to `low` is expected.** Each cycle removes the highest-priority joblet and adds one
at a random priority, so `low` joblets remain until no higher-priority work exists. The README
promises no fairness across priorities; a strict priority scheduler must starve lower priorities
under sustained higher-priority load.

**To remove this convoy, the library would have to relax strict priority order** -- for example,
bounded unfairness so a thread with local lower-priority work does not abandon it when other
threads already chase higher-priority work. No item in `TODO.md` proposes that change today. These
rows provide the baseline for any future experiment.

### Both machines: mixed workload

- **joblet anti-scales on both machines**: [3.4x over 8 threads](#m1-max-mixed-workload) and
  [4.2x over 32](#zen-mixed-workload). Relative to its control, it is
  [48.3x slower at 8 threads](#m1-max-mixed-workload) and [189x at 32](#zen-mixed-workload). Zen+
  has four times as many threads in the convoy and a faster base operation, so the same stall is a
  larger multiple.
- **Every strict-priority arm anti-scales on both machines, while the unordered control scales.**
  The rank order among the three strict arms differs across machines and varies across runs on the
  same machine.
- **The index does not prevent the slowdown on either machine.** `masked` anti-scales more than the
  plain queue on the M1 Max ([4.2x versus 3.6x](#m1-max-mixed-workload)) and less on Zen+
  ([3.3x versus 4.3x](#zen-mixed-workload)).
- **A larger population changes nothing on either machine**, and the resident set converges to
  nearly 100% `low` on both.

## How long urgent work waits

**Result: against a saturated pool, urgent work waits 709ns at the median against 7 loaders on the
M1 Max and about 1.4us against 31 loaders on Zen+.** All three priorities above `low` wait the same
time. One active probe reduces joblet loader throughput by 3.03x on the M1 Max and 3.19x on Zen+.

`bm_priority_latency` measures why the priority mechanism exists. Priority does not improve
throughput, so no throughput row answers this question.

One submitter thread adds probes and runs no other work. Every other thread is a loader: it removes
and re-adds `low` work in its own subtree, so every loader stays busy and the pool stays saturated.
The submitter adds one probe at the test priority, and the probe records the clock at dispatch.
This row measures **add-to-dispatch latency**: the delay from urgent submission to execution.

**The probe goes into a subtree that no loader drains**, so the test isolates priority preemption
rather than locality. A loader finds the probe only if it leaves its own subtree and scans the
root, which happens only when the root mask shows higher-priority work elsewhere. The `realtime`,
`high`, and `normal` rows measure that root check and steal end to end.

These commands use `--rounds 1` because taking the minimum of maxima across rounds distorts the
maximum. `timed_out` reads 1 on *never picked up* rows and 0 on the rest, so timed-out rows have no
percentiles. `max_ns` is omitted because maxima swap order across runs due to rare-event noise
([benchmark.md](../benchmark.md#how-to-read-this)). Read the p50 and p99 columns instead.

**The `low` probe is the control, and neither priority arm picks it up.** A probe at `low` gives a
busy loader no reason to look outside its own non-empty subtree or queue. This matches the
contract: both structures prioritize higher-priority work first and make no fairness promise for
equal-priority work in another subtree. It also shows what happens when a non-worker thread submits
background work.

**The queue per thread never picks up the probe at any priority.** It drops priority ordering, pops
its own queue first, and stops on a hit, so a busy loader never checks another queue.

### M1 Max: latency
<!-- machine: benchmark_m1_max.md -->

Add to dispatch, as `p50 / p99`:

| loaders | probe priority | joblet | tbb, queue per priority | tbb, q per priority, masked | tbb, queue per thread |
|---|---|---|---|---|---|
| 1 | realtime | 209ns / 1.00us | **125ns** / 750ns | 250ns / 1.04us | *never picked up* |
| 1 | high | 208ns / 1.04us | **125ns** / 709ns | 250ns / 1.08us | *never picked up* |
| 1 | normal | 208ns / 1.04us | **125ns** / 708ns | 250ns / 1.08us | *never picked up* |
| 1 | low | *never picked up* | *never picked up* | *never picked up* | *never picked up* |
| 7 | realtime | 750ns / 1.17us | **458ns** / 875ns | 917ns / 1.38us | *never picked up* |
| 7 | high | 709ns / 1.08us | **458ns** / 834ns | 958ns / 1.38us | *never picked up* |
| 7 | normal | 709ns / 1.25us | **458ns** / 875ns | 917ns / 1.38us | *never picked up* |
| 7 | low | *never picked up* | *never picked up* | *never picked up* | *never picked up* |

What the loaders completed while the probe was in circulation, in millions of operations a second:

| loaders | probe priority | joblet | tbb, queue per priority | tbb, q per priority, masked | tbb, queue per thread |
|---|---|---|---|---|---|
| 1 | realtime | 39.9M | 22.9M | 23.8M | 78.8M |
| 1 | low, no probe circulating | 83.1M | 50.3M | 43.4M | 78.7M |
| 7 | realtime | 183.3M | 62.8M | 103.6M | 518.2M |
| 7 | low, no probe circulating | 555.7M | 152.8M | 282.7M | 516.2M |

```
bench/report.py --filter 'bm_(priority_latency|tbb_q_priority_latency)/' --cols probe_priority \
    --metrics p50_ns,p99_ns,max_ns,background_ops,timed_out --rounds 1
```

The background column is derived from `background_ops`, which totals operations across all windows
in the run (here three 200ms windows). Check the iteration count before you compare this column
with another run.

**Urgent work waits about 209ns against one loader and 709ns to 750ns against seven.** The three
priorities above `low` read 208ns to 209ns at one loader and 709ns to 750ns at seven. Only rank
above the background matters, not the gap between priorities. About 30ns of each value comes from
the two clock reads and timestamp store, which a normal dispatch skips.

**The queue per priority serves the probe 1.7x faster at one loader and 1.5x faster at seven at the
median.** Its `try_pop` scans all queues at `realtime` before anything else, so the next pop finds
the probe. A joblet loader checks the root only after its own subtree is empty at a higher priority
marked in the root, then steals. The p99 order between the two arms varies across runs, whereas the
medians keep their order and magnitude. The second table shows the throughput cost of that speed.

**The masked arm is 2.0x to 2.1x slower than the unmasked queue** (917ns to 958ns versus 458ns at
seven loaders), even though both enforce the same priority rule and search. Because each loader's
own queue is never empty at `low`, the mask never shortens a full scan, yet every pop still pays
one mask load per priority.

**One active probe slows joblet loaders by 2.08x at one loader and 3.03x at seven**, and slows the
queue per priority by 2.20x and 2.43x. The cost comes from every loader that leaves its local work
to chase the single probe. The queue per thread stays at 516.2M to 518.2M at seven loaders because
it never leaves its local queue. **With no active probe, joblet is faster than the queue per
thread** (555.7M versus 516.2M at seven loaders), which matches the `low` lead in
[One priority at a time, under load](#m1-max-under-load).

### Zen+: latency
<!-- machine: benchmark_zen_plus.md -->

Add to dispatch, as `p50 / p99`:

| loaders | probe priority | joblet | tbb, queue per priority | tbb, queue masked | tbb, queue per thread |
|---|---|---|---|---|---|
| 1 | realtime | 300ns / 400ns | 300ns / 400ns | 300ns / 400ns | *never picked up* |
| 1 | high | 300ns / 300ns | 300ns / 400ns | 300ns / 400ns | *never picked up* |
| 1 | normal | 300ns / 400ns | 300ns / 400ns | 300ns / 400ns | *never picked up* |
| 1 | low | *never picked up* | *never picked up* | *never picked up* | *never picked up* |
| 31 | realtime | 1.5us / 3.0us | **1.1us** / 2.1us | 1.6us / 3.7us | *never picked up* |
| 31 | high | 1.3us / 3.1us | **1.2us** / 2.1us | 1.8us / 3.7us | *never picked up* |
| 31 | normal | 1.3us / 3.1us | **1.2us** / 2.1us | 1.6us / 3.7us | *never picked up* |
| 31 | low | *never picked up* | *never picked up* | *never picked up* | *never picked up* |

What the loaders completed while the probe was in circulation. The first two rows divide the raw
`background_ops` totals by the arm's own no-probe control, so they need no window count:

| loaders | joblet | tbb, queue per priority | tbb, queue masked | tbb, queue per thread |
|---|---|---|---|---|
| 1, throughput lost to one probe | 2.19x | 2.55x | 1.63x | 1.00x |
| 31, throughput lost to one probe | 3.19x | 1.08x | 6.02x | 1.01x |
| 31, absolute with a realtime probe live | 246.0M | 10.3M | 45.9M | 522.3M |
| 31, absolute with no probe (the low row) | **784.7M** | 11.1M | 276.5M | 526.6M |

```
bench/report.py --filter 'bm_(priority_latency|tbb_q_priority_latency)/' --cols probe_priority --metrics p50_ns,p99_ns,max_ns,background_ops,timed_out --rounds 1
```

**Every value in the one-loader block is 3 or 4 clock ticks and does not separate the structures.**
`steady_clock` uses QPC with a 100ns tick, so 300ns and 400ns are the smallest measurable values.
That block shows only that all three arms dispatch a probe in under 500ns against one busy thread.
Use the 31-loader block for comparisons.

**Against 31 loaders, the queue per priority has the lowest median latency at a severe throughput
cost.** It dispatches the probe 1.08x to 1.36x sooner than joblet, for the same reason as on the M1
Max, while delivering only 4.2% of joblet's throughput under a probe. **`masked` is slower than
joblet**: it dispatches 7% to 38% later across all three priorities and delivers 18.7% of joblet's
throughput. Only the unindexed queue beats joblet on probe latency.

**One active probe reduces background throughput by 3.19x on joblet and 6.02x on `masked`.** The
queue per priority loses only 1.08x because its baseline is already collapsed. With a live probe,
joblet runs 246.0M ops/s versus 10.3M for the queue per priority (23.9x). Without a probe, joblet
runs 784.7M versus 11.1M (70.7x). Even under convoy, joblet delivers 22.2x the undisturbed
throughput of the queue per priority.

**The two arms with a convoy share only strict priority order and an index.** The index tells every
worker when urgent work exists elsewhere, which draws them into a convoy. Without an index, the
queue already scans every queue on every pop, so a probe changes little.

**The four arms span the full trade-off.** The queue per thread runs 522.3M background ops/s and
never serves urgent work. The queue per priority runs 10.3M and serves the probe in 1.1us. joblet
runs 246.0M in 1.5us. `masked` runs 45.9M in 1.6us.

**Whether joblet or `masked` loses more throughput varies across runs**, and both remain far slower
than the unordered control. The convoy comes from strict priority order, not from one structure.

### Both machines: latency

- **All three priorities above `low` wait the same time on both machines**:
  [709ns to 750ns](#m1-max-latency) and [1.3us to 1.5us](#zen-latency). Rank above the background
  is what matters.
- **The queue per priority has the lowest median latency on both machines**:
  [458ns versus 709ns](#m1-max-latency) and [1.1us versus 1.5us](#zen-latency).
- **One active probe cuts joblet loader throughput by about 3x on both machines**:
  [3.03x](#m1-max-latency) and [3.19x](#zen-latency). `masked` also forms a convoy on both.
- **The queue per priority differs between machines.** It loses [2.43x on the M1 Max](#m1-max-latency)
  and only [1.08x on Zen+](#zen-latency), where its baseline throughput is already 70.7x below
  joblet. Thus, the Zen+ observation about an unindexed queue does not generalize to the M1 Max.
- **Neither priority arm picks up a `low` probe, and the queue per thread picks up no probe at all,
  on either machine.**

## A frame in phases

**Result: a caller can assign each frame phase two priorities without changes to the tree.** On
the M1 Max, the mixed workload anti-scales by 3.06x from 1 to 8 threads at 4 priorities and by
2.49x to 2.78x at 8 to 14 priorities, so extra priorities add no slowdown. **Late phases pay only
for walking empty retired priorities above them, and a live-priority mask removes that cost.** A
worker that pulls render work on 1 call in k gives render work an exact `1/k` share at zero cost
to phase throughput, **but only with a second context**: with one context, one render joblet per
subtree repeats while the others starve without bound.

The priority layout uses `realtime`, `high`, a high and normal tier per phase, `render`, and `low`,
requiring `4 + 2P` priorities for P phases. While a phase is active, all earlier phases are empty,
so its two tiers hold the highest active priority and the next phase follows. The caller owns the
phase-to-priority map. `examples/tick_phases` shows the caller pattern, and
[its section of the examples README](../../examples/README.md#tick_phases) lists the rules.
Rejected designs live in
[the graveyard](../graveyard/tick_phase_helper_and_layouts.md).

`bm_priority_phase` draws the same eight roles from one 16-slot table across 4, 8, 10, and 14
priorities, changing only the role-to-priority map. At 4 priorities, phases fold into `high` and
`normal`, reproducing `bm_priority_mix` as the control. The `phase` argument selects either the
first phase or a late phase. `mix:0` places all adds at one priority as a control for each layout.
`walk:1` calls `try_remove` with the live-priority mask first and falls back to default
`try_remove` on a miss. As in `bm_priority_mix`, the resident set drifts to the lowest priority.

`bm_priority_render_share` saturates workers with the 10-priority phase mix while excluding
`render` and `low` from the draw (otherwise work below `render` would make `render` highest
priority). Each worker holds `render:N` joblets that re-add at `render` after dispatch, and calls
`try_remove(context, render_mask)` on 1 removal in `share`. `context:1` routes render adds and
removals through a second context on the same subtree. `render_share_pct` records the share of
removals that took render work, and wait measures render add-to-dispatch latency.

### M1 Max: phases
<!-- machine: benchmark_m1_max.md -->

The anti scaling of each layout, best of 3 rounds, ns a removal and add pair:

| layout | 1 thread | 8 threads | 1 to 8 |
|---|---:|---:|---:|
| 4 priorities, the control | 28.41 | 87.07 | 3.06x |
| 8, two phases | 31.04 | 86.37 | 2.78x |
| 10, three phases, first | 32.22 | 85.47 | 2.65x |
| 10, three phases, second | 33.49 | 87.80 | 2.62x |
| 14, five phases, first | 32.41 | 89.26 | 2.75x |
| 14, five phases, fourth | 38.60 | 96.27 | 2.49x |

```
bench/report.py --filter 'bm_priority_phase' --cols threads --metrics items_per_second,ns_per_op --rounds 3
```

The default walk against the masked walk, ns a pair, 1 thread / 8 threads:

| layout | default walk | masked walk | masked misses at 8 threads |
|---|---:|---:|---:|
| 14, fourth phase, one priority | 22.49 / 2.99 | 11.48 / 1.53 | 0% |
| 14, first phase, one priority | 11.98 / 1.58 | 12.00 / 1.58 | 0% |
| 14, fourth phase, phase mix | 38.40 / 96.18 | 30.67 / 85.44 | 1.52~[1.69]% |
| 10, second phase, phase mix | 33.19 / 87.58 | 31.11 / 84.29 | 1.55% |
| 10, first phase, phase mix | 31.98 / 85.57 | 31.12 / 84.52 | 1.54~[1.63]% |

```
bench/report.py --filter 'bm_priority_phase/.*/priorities:1[04]/' --cols threads --metrics items_per_second,ns_per_op,masked_miss_pct --rounds 3
```

The render wait at 8 workers, p50 / p99 / max in us:

| render joblets a worker | k = 16 | k = 64 | k = 256 |
|---|---:|---:|---:|
| 1, one context | 10.4 / 16.8 / 124~[928] | 42.9 / 60.0~[65.2] / 142~[556] | 172.7 / 228.6~[258.0] / 472~[1027] |
| 4, one context | 10.9 / 735 / 5780~[7660] | 44.6 / 14477~[25382] / 14477~[25382] | 176.6 / 25148~[27133] / 25148~[27133] |
| 4, a second context | 41.2 / 59.8 / 410~[873] | 170.8 / 228.5~[243.1] / 509~[815] | 690.7 / 863.9~[911.7] / 1120~[1266] |

```
bench/report.py --filter 'bm_priority_render_share/.*/render:[14]/' --cols share --metrics items_per_second,render_share_pct,p50_ns,p99_ns,max_ns --rounds 3
```

**Extra priorities do not worsen the multi-thread slowdown.** At 8 threads, phase layouts cost at
most 2.5% more than the control, or 10.6% in a late phase. The 1-to-8 ratio drops as priority count
grows because the 1-thread time rises while the 8-thread time stays flat. At 2 to 4 threads, cells
in every layout (including the control) varied by up to 51% across rounds, so the table shows 1 and
8 threads only.

**Priority count alone is free, whereas empty retired priorities above the current phase cost about
0.95ns each.** `mix:0` in the first phase reads 11.98ns to 12.15ns at 8 to 14 priorities versus
13.52ns at 4. At 14 priorities in the fourth phase, eleven empty priorities sit above the work: one
thread slows from 11.98ns to 22.49ns, and eight threads lose 47% throughput. The mixed rows hide
most of this cost behind steal and miss overhead.

**The masked walk recovers that full cost.** With the live-priority mask, the fourth phase matches
the first phase in both single-priority and mixed runs. When no priorities are skipped, the masked
walk is 2% to 5% faster than the default walk. It misses on 0% of calls at 1 thread and 1.1% to
2.9% at 5 to 8 threads. Because a masked miss stops after one subtree drain, the fallback default
call preserves the contract required before a worker parks; see
[miss_and_parking_guarantee.md](../details/miss_and_parking_guarantee.md#conditions-for-the-masked-overload).
At 2 to 4 threads, cells varied by up to 66% across rounds. `walk:1` masks the current and next
phases; `examples/tick_phases` masks every incomplete phase so no priority is hidden from parked
workers.

**The render share is exact and adds no throughput penalty.** `render_share_pct` equals `100 / k`
at every k and every worker count. Throughput stays within noise at every k, even with zero render
work where every masked call misses. Drop `render:[14]` from the filter above to inspect the full
sweep.

**With one context, four render joblets per worker starve without bound; a second context fixes
this.** A ~1ms max appears in every arm (even with one render joblet) due to OS preemption. With
one render joblet per worker, p50 equals k removals (for example, `256 * 0.70us`). With four
joblets and one context, p50 is unchanged while p99 reaches tens of milliseconds. With a second
context, p50 is 4x the single-joblet value (fair rotation) and p99 stays within 1.5x of p50, with
no throughput loss. This happens because one context shares a single descent bias across all
priorities; see
[masked_removal.md](../details/masked_removal.md#shared-descent-bias-caveat).
