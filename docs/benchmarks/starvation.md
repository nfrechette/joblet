# Benchmarks: starvation bounds

This document measures how `boost_n` and `k_starved_removal_period` bound the wait of `low` joblets under saturated higher-priority load, both when the population fits in the tree and under overflow. Each question has one subsection per machine and one subsection that compares both machines.

[benchmark.md](../benchmark.md) explains how to read a cell. The platform documents describe [the M1 Max](../benchmark_m1_max.md#the-machine) and [Zen+](../benchmark_zen_plus.md#the-machine). **Do not compare a number in one machine's subsection with a number in the other's.**

| question | M1 Max | Zen+ |
|---|---|---|
| [How long a boost lets starved work wait](#how-long-a-boost-lets-starved-work-wait) | [112ms at 1/ms; overflow p99 199ms at 256/ms](#m1-max-boost) | [498ms at 1/ms; 91.5% reached under overflow](#zen-boost) |
| [How long a starved removal lets starved work wait](#how-long-a-starved-removal-lets-starved-work-wait) | [23.1ms at period 100k; 99.65% under overflow](#m1-max-starved-removal) | [33.78ms at period 100k; 0.335ms at period 1k](#zen-starved-removal) |

## How long a boost lets starved work wait

**Result: a heartbeat that boosts R joblets per millisecond gives the starved priority a floor of R
joblets per millisecond, and each starved joblet waits roughly the starved population divided by
R.** On the M1 Max, 112 `low` joblets behind seven saturated workers wait 112ms at one joblet per
tick and 7ms at sixteen. Without a heartbeat, they wait for the entire run. The `high` stream loses
less than 1% to the boost. **When `low` work overflows the tree, the boost still reaches it.**
Where the stream moves spilled joblets back into entries, the boost finds them there and keeps the
floor. Where nothing moves them, the spill lists take the budget first on one call in four.

`bm_priority_boost` measures the floor that `boost_n` provides. Each worker keeps 64 `high` joblets
in its own subtree and re-adds each removed joblet, so the pool stays saturated with `high` work
and removals never reach `low`. Each worker's subtree also holds 16 `low` joblets. One extra thread
acts as the heartbeat: it spins on the clock and calls `boost_n` once per millisecond with the
sweep budget. A `low` joblet needs two ticks to reach `high` (`low` -> `normal` -> `high`). When a
worker dispatches one, it records the wait since its last add and re-adds it at `low`.

**The `low` joblets reside in the workers' own subtrees, which is a requirement of this row.** A
boost raises priority without moving the joblet. Within one priority, a worker drains its own
subtree first, so a boosted joblet in an unowned subtree still waits behind every worker's local
stream. See
[boost.md](../details/boost.md#promises-and-boost-context).

**The `low` parameter sets the `low` count per worker, and 4288 overflows the tree.** At 16, all
joblets stay on the fast path. At 4288 plus 64 `high` joblets, each worker exceeds its subtree
capacity by 256 entries, so 256 `low` joblets per worker sit on a spill list. That exercises the
spilled half of `boost_n`. The tree allocates one subtree per worker and none for the heartbeat, so
workers drain every subtree and borrowed adds still land where workers find them.

**`boosted` 0 is the control.** The heartbeat spins on the same core without calling `boost_n`.
`oldest_ms` then equals the run duration (three 200ms windows here) and grows with the iteration
count.

Column definitions: `low a ms` is `low_per_ms` (the floor); wait is add-to-dispatch latency
(`age_p50_ms` and `age_p99_ms`); `oldest waiting` is `oldest_ms` (the oldest undispatched `low`
joblet at window close); `stream` is `items_per_second` in millions (`high` and `low` combined).
`ticks_per_ms` reads 0.995 in every cell, confirming that the heartbeat held its period.

**Spill lists go first on one call in four (`k_boost_spilled_first_period`).** On the other three
calls, resident entries go first, and either side uses any leftover budget. When entries always
went first, a full tree whose removals continually seated `low` joblets starved the spill lists.
See
[boost.md](../details/boost.md#entry-order-walk-and-spilled-first-turns).

### M1 Max: boost
<!-- machine: benchmark_m1_max.md -->

**These tables come from one call in four**, the `k_boost_spilled_first_period` setting at its default.

16 `low` joblets a worker, which fits the tree:

| workers | boosted a tick | low a ms | wait p50 / p99 | oldest waiting | stream |
|---|---|---|---|---|---|
| 1 | 0, the control | 0 | *none dispatched* | 600.0ms, the run | 72.3M |
| 1 | 1 | 0.99 | 16.0ms / 17.0ms | 16.0ms | 72.2M |
| 1 | 4 | 3.97 | 4.00ms / 5.03ms | 4.00ms | 72.3M |
| 1 | 16 | 7.95 | 2.00ms / 2.01ms | 2.00ms | 72.4M |
| 7 | 0, the control | 0 | *none dispatched* | 600.1ms, the run | 489.1M |
| 7 | 1 | 0.99 | 112.0ms / 113.0ms | 112.0ms | 486.9M |
| 7 | 4 | 3.97 | 28.0ms / 29.0ms | 28.0ms | 487.9M |
| 7 | 16 | 15.89 | 7.00ms / 8.04ms | 6.99ms | 489.0M |

```
bench/report.py --filter 'bm_priority_boost/.*/low:16/' --cols boosted \
    --metrics low_per_ms,age_p50_ms,age_p99_ms,oldest_ms,items_per_second,ticks_per_ms --rounds 3
```

4288 `low` joblets a worker, of which 256 a worker wait on a spill list. `reached` is
`low_coverage_pct`, the share of the `low` joblets dispatched at least once in the run, and `spilled`
is `max_spilled`:

| workers | boosted a tick | low a ms | reached | wait p50 / p99 | oldest waiting | stream | spilled |
|---|---|---|---|---|---|---|---|
| 1 | 0, the control | 0 | 0% | *none dispatched* | 600.2ms, the run | 20.7M | 256 |
| 1 | 16 | 15.89 | 100% | 228.1ms / 365.0ms | 400.1~[600.2]ms | 20.9M | 256 |
| 1 | 256 | 254.3 | 100% | 20.0ms / 31.1ms | 24.0~[39.0]ms | 20.9M | 256 |
| 7 | 0, the control | 0 | 0% | *none dispatched* | 600.5ms, the run | 138.7M | 1792 |
| 7 | 16 | 15.88 | 27.2% | 237.6ms / 592.6ms | 600.6ms | 138.8M | 1792 |
| 7 | 256 | 254.2 | 100% | 135.2~[145.0]ms / 199.1~[215.1]ms | 332.2~[428.2]ms | 146.6~[138.2]M | 1792 |

```
bench/report.py --filter 'bm_priority_boost/.*/low:4288/' --cols boosted \
    --metrics low_per_ms,low_coverage_pct,age_p50_ms,age_p99_ms,oldest_ms,items_per_second,max_spilled --rounds 3
```

**The floor matches the budget per tick while the population is large enough to fill it.** At seven
workers, it reads 0.99, 3.97, and 15.89 joblets/ms for budgets of 1, 4, and 16 against 0.995
ticks/ms. At one worker with budget 16, it reads 7.95 because 16 joblets that each require two
ticks cap throughput at half the population per tick.

**Each starved joblet waits the population divided by the floor.** Sixteen joblets at 1/ms wait
16.0ms; 112 joblets wait 112.0ms, 28.0ms, and 7.00ms at budgets 1, 4, and 16. The p99 stays within
about 1ms of the median in every cell, and `oldest waiting` equals the median. Because `boost_n`
walks entries from its previous stop position, it serves starved joblets in rotation and none waits
for a second sweep. This table has no spill lists, so the spill-first turn has no effect.

**The stream loses less than 1% when the population fits.** It stays within 0.5% of the control at
both worker counts. At budget 16, the boost executes about 32 read-modify-writes per millisecond on
worker-owned leaf cache lines against about 483,000 stream operations.

**Under overflow, the boost reaches every spilled joblet, mostly because the stream seats them.**
Each subtree holds about 4,000 resident `low` joblets, more than any budget. Each `high` removal
seats a spilled joblet into the freed entry, and the matching `high` add evicts a resident `low`
joblet to a spill list. Thus every `low` joblet is reached at one worker, and at seven workers with
budget 256. At seven workers with budget 16, 27.2% coverage reflects the 600ms run duration (about
9,500 dispatches across 30,016 joblets, with some repeats across the run).

**The entry cursor receives three-quarters of the budget, and wait times follow that share.** At
budget 256, that share is about 190.7 joblets/ms. One worker's 4,288 joblets wait 20.0ms at the
median versus 22.5ms predicted; seven workers' 30,016 joblets wait 135.2ms versus 157ms. Both
medians beat the formula, likely because the spill-first turn boosts recently spilled joblets (not
measured).

**A joblet missed by the spill-first turn waits for the entry cursor, which advances at
three-quarters speed.** At one worker and budget 16, p99 reads 365.0ms. At seven workers and budget
256, p99 reads 199.1~[215.1]ms (1.3 sweeps of 157ms), and `oldest waiting` reads 332.2~[428.2]ms
(2.1 to 2.7 sweeps). See
[boost.md](../details/boost.md#entry-order-walk-and-spilled-first-turns) for the period-4 choice.

**The spill-first turn does not slow the stream at seven workers on the M1 Max.** Under overflow,
stream throughput reads 0.1% above control at budget 16 and 5.7% above control at budget 256. At one
worker it reads 1.0% above control at both budgets. Zen+ loses 5.8% at 31 workers; see
[its subsection](#zen-boost).

**Overflow slows the stream far more than any boost.** Stream throughput drops from 72.3M to 20.7M
ops/s at one worker and from 489.1M to 138.7M at seven workers because every operation hands off an
entry to a spilled joblet and evicts another. Seven workers scale 6.7x over one because spill counts
live in subtrees ([spill_list.md](../details/spill_list.md#per-subtree-spill-counts-and-masks)) and
borrow reads one tree-wide mask ([free_mask_invariant.md](../details/free_mask_invariant.md#free-subtree-mask)).

### Zen+: boost
<!-- machine: benchmark_zen_plus.md -->

The heartbeat takes one of the 32 logical processors, so the loaded rows have 31 workers.

16 `low` joblets a worker, which fits the tree, 496 at 31 workers:

| workers | boosted a tick | low a ms | wait p50 / p99 | oldest waiting | stream |
|---|---|---|---|---|---|
| 1 | 0, the control | 0 | *none dispatched* | 600.1ms, the run | 66.7~[58.3]M |
| 1 | 1 | 0.99 | 16.0ms / 17.0ms | 16.0ms | 58.9M |
| 1 | 4 | 3.97 | 4.00ms / 5.03ms | 4.00ms | 58.9M |
| 1 | 16 | 7.95 | 2.00ms / 2.02ms | 2.00ms | 58.8M |
| 31 | 0, the control | 0 | *none dispatched* | 600.6ms, the run | 1513.0~[1409.3]M |
| 31 | 1 | 0.99 | 301.5ms / 498.0ms | 498.0ms | 1519.2M |
| 31 | 4 | 3.97 | 124.0ms / 125.0ms | 124.0ms | 1516.7M |
| 31 | 16 | 15.89 | 31.0ms / 32.1ms | 31.0ms | 1518.2M |

```
bench/report.py --filter 'bm_priority_boost/.*/low:16/' --cols boosted \
    --metrics low_per_ms,age_p50_ms,age_p99_ms,oldest_ms,items_per_second,ticks_per_ms --rounds 3
```

4288 `low` joblets a worker, of which 256 a worker wait on a spill list, 132,928 and 7936 at 31
workers. `reached` is `low_coverage_pct` and `spilled` is `max_spilled`:

| workers | boosted a tick | low a ms | reached | wait p50 / p99 | oldest waiting | stream | spilled |
|---|---|---|---|---|---|---|---|
| 1 | 0, the control | 0 | 0% | *none dispatched* | 600.3ms, the run | 9.94M | 256 |
| 1 | 16 | 15.89 | 100% | 225.2ms / 367.1ms | 399.0~[422.1]ms | 10.15M | 256 |
| 1 | 256 | 254.3 | 100% | 20.0ms / 31.0~[34.0]ms | 22.0~[37.0]ms | 10.11M | 256 |
| 31 | 0, the control | 0 | 0% | *none dispatched* | 603.6ms, the run | 254.1M | 7936 |
| 31 | 16 | 15.78~[14.37] | 6.71~[6.37]% | 268.6~[294.2]ms / 596.6ms | 603.8ms | 239.4~[220.7]M | 7936 |
| 31 | 256 | 252.5~[231.6] | 91.49% | 221.9~[257.1]ms / 594.3~[636.4]ms | 604.3~[643.4]ms, the run | 239.4~[223.4]M | 7936 |

```
bench/report.py --filter 'bm_priority_boost/.*/low:4288/' --cols boosted \
    --metrics low_per_ms,low_coverage_pct,age_p50_ms,age_p99_ms,oldest_ms,items_per_second,max_spilled --rounds 3
```

**The floor matches the budget per tick at both 1 and 31 workers.** It reads 0.99, 3.97, and 15.89
joblets/ms for budgets of 1, 4, and 16 against 0.994 to 0.995 ticks/ms. At one worker and budget
16, it reads 7.95 because 16 joblets that each need two ticks cap throughput at half the population
per tick.

**The oldest joblet waits the population divided by the floor.** Dividing 496 joblets by 0.99,
3.97, and 15.89/ms gives 499ms, 125ms, and 31.2ms; `oldest waiting` reads 498.0ms, 124.0ms, and
31.0ms. At budgets 4 and 16, median and p99 stay within about 1ms of that value. **At budget 1, the
median is lower (301.5ms), likely because one 499ms sweep takes most of the 600ms run**, so most
dispatches come from the first sweep whose joblets started at t = 0 (not measured).

**The stream loses less than 0.4% when the population fits.** At 31 workers, throughput stays
within 0.4% of the best control round.

**Under overflow, one worker reaches every spilled joblet, and 31 workers reach 91.49% at budget
256.** Because spill lists take one call in four, resident entries get three calls in four. At
252.5/ms, one sweep of 132,928 joblets takes about 700ms, which exceeds the 600ms run. At budget 16,
6.71% coverage reflects the 600ms run (about 9,500 dispatches).

**At one worker, a joblet can wait longer than one sweep.** At budget 16, `oldest waiting` reads
399.0~[422.1]ms and p99 reads 367.1ms because a joblet missed by the spill-first turn waits for the
entry cursor, which moves at three-quarters speed.

**Under overflow, the boost slows the stream by 5.8% at 31 workers.** Stream throughput reads
239.4M ops/s at budgets 16 and 256 against 254.1M control (cause not measured). At one worker,
throughput reads 2.1% and 1.7% above control.

**Overflow slows the stream far more than any boost.** Stream throughput drops from 66.7M to 9.94M
ops/s at one worker and from 1513.0M to 254.1M at 31 workers. Thirty-one workers scale 25.6x under
overflow versus 25.7x when the population fits.

### Both machines: boost

- **The floor equals the budget per tick on both machines** ([7 workers on M1 Max](#m1-max-boost),
  [31 on Zen+](#zen-boost)): 0.99, 3.97, and 15.89 joblets/ms for budgets 1, 4, and 16.
- **Each starved joblet waits the population divided by the floor on both machines.** M1 Max's 112
  joblets wait [112.0ms, 28.0ms, and 7.00ms](#m1-max-boost), and Zen+'s 496 joblets wait up to
  [498.0ms, 124.0ms, and 31.0ms](#zen-boost). Both serve starved joblets in rotation.
- **When the population fits, the boost costs the stream less than 1% on both machines**
  ([within 0.4% on M1 Max](#m1-max-boost) and [within 0.4% on Zen+](#zen-boost)). Under overflow,
  Zen+ loses [5.8% at 31 workers](#zen-boost) with the spill-first turn, whereas M1 Max reads
  [0.1% to 5.7% above control at seven](#m1-max-boost).
- **Under overflow, the 600ms run completes a sweep on M1 Max but not on Zen+.** Population scales
  with worker count while run length stays fixed. At budget 256, M1 Max sweeps in
  [about 157ms and reaches 100%](#m1-max-boost), whereas Zen+ needs about 700ms and
  [reaches 91.49%](#zen-boost).
- **The spill-first turn lengthens the one-worker tail on both machines**: p99 at budget 16 reads
  [365.0ms on M1 Max](#m1-max-boost) and [367.1ms on Zen+](#zen-boost). Each machine subsection
  compares this against entry-first order.

## How long a starved removal lets starved work wait

**Result: one starved `try_remove` call in P gives the starved priority a floor of removals divided
by P, and when the population fits, each starved joblet waits the population divided by that
floor.** On the M1 Max, 112 `low` joblets behind seven saturated workers wait 23.1ms at period
100000 and 0.23ms at period 1000, with 100% coverage. On Zen+, 496 `low` joblets behind 31 workers
wait 33.8ms and 0.34ms. With the feature compiled in and strict mode active, stream throughput
reads 1.0% to 3.3% above the boost control on the M1 Max and 3.1% below to 2.5% above on Zen+,
within cross-binary noise. **Under overflow, the floor holds but coverage drops.** The resident
turn serves every joblet in rotation, whereas the spill-list turn phase-locks with the constant
stream and repeats a small subset of joblets.

`bm_priority_starved` replaces the heartbeat call in `bm_priority_boost` with
`k_starved_removal_period`. The workload, idle heartbeat thread, and counters match
[the boost question](#how-long-a-boost-lets-starved-work-wait). Each worker context uses the sweep
period. One call in P serves a priority below the highest populated one (here `low`), alternating
between spill lists and resident entries. See
[starved_removal.md](../details/starved_removal.md).

**`period` 0 is the strict control, compiled with the countdown active.** Each context stays
strict and serves no `low` work, yet still executes the countdown on every call. The tables list
the boost control (`boosted` 0) from the same run alongside it to isolate the countdown cost.

**The sweep starts at 1000 and avoids multiples of 256** for two reasons noted in
`bench_priority.cpp`. Below 1000, timestamp overhead dominates: at period 16, seven workers
dispatched 13.7M `low` joblets/s and stream throughput dropped from 477M to 218M ops/s. Second,
256 is the overflow spill-list length per subtree, where a multiple locks the spill turn onto one
joblet; see
[starved_removal.md](../details/starved_removal.md#single-stream-spill-phase-lock).

Column definitions match the boost section: `low a ms` is `low_per_ms` (floor), `reached` is
`low_coverage_pct`, wait is `age_p50_ms` / `age_p99_ms`, `oldest waiting` is `oldest_ms`, `stream`
is `items_per_second`, and `spilled` is `max_spilled`.

### M1 Max: starved removal
<!-- machine: benchmark_m1_max.md -->

16 `low` joblets a worker, which fits the tree:

| workers | period | low a ms | reached | wait p50 / p99 | oldest waiting | stream |
|---|---|---|---|---|---|---|
| 1 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 600.0ms, the run | 72.4M |
| 1 | 0, the control | 0 | 0% | *none dispatched* | 600.1ms, the run | 71.4M |
| 1 | 1000 | 71.24 | 100% | 0.223ms / 0.249~[0.263]ms | 0.220~[0.248]ms | 71.2M |
| 1 | 10000 | 7.12 | 100% | 2.24ms / 2.34ms | 2.24ms | 71.2M |
| 1 | 100000 | 0.712 | 100% | 22.5ms / 22.7ms | 22.3ms | 71.2M |
| 7 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 600.1ms, the run | 486.5M |
| 7 | 0, the control | 0 | 0% | *none dispatched* | 600.1ms, the run | 481.0M |
| 7 | 1000 | 472.7 | 100% | 0.234ms / 0.299~[0.342]ms | 0.233~[0.347]ms | 472.7M |
| 7 | 10000 | 47.94 | 100% | 2.31ms / 2.66~[2.83]ms | 2.32~[2.69]ms | 479.5M |
| 7 | 100000 | 4.81 | 100% | 23.1ms / 24.5~[27.4]ms | 23.6~[24.8]ms | 482.4M |

```
bench/report.py --filter 'bm_priority_(boost/workers:[0-9]+/boosted:0|starved/.*)/low:16/' --cols period,boosted \
    --metrics low_per_ms,low_coverage_pct,age_p50_ms,age_p99_ms,oldest_ms,items_per_second --rounds 3
```

4288 `low` joblets a worker, of which 256 a worker wait on a spill list:

| workers | period | low a ms | reached | wait p50 / p99 | oldest waiting | stream | spilled |
|---|---|---|---|---|---|---|---|
| 1 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 600.2ms, the run | 20.6M | 256 |
| 1 | 0, the control | 0 | 0% | *none dispatched* | 600.2ms, the run | 20.7M | 256 |
| 1 | 1000 | 20.75 | 94.8% | 1.67~[1.83]ms / 390.6ms | 600.2ms, the run | 20.8M | 256 |
| 1 | 10000 | 2.07 | 14.7% | 7.81ms / 587.7ms | 600.2ms, the run | 20.7M | 256 |
| 1 | 100000 | 0.207 | 1.54% | 38.7ms / 583.4ms | 600.2ms, the run | 20.7M | 256 |
| 7 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 600.6ms, the run | 138.5M | 1792 |
| 7 | 0, the control | 0 | 0% | *none dispatched* | 600.6ms, the run | 144.1M | 1792 |
| 7 | 1000 | 137.9 | 99.65% | 25.3~[40.8]ms / 446.5ms | 600.6ms, the run | 137.9M | 1792 |
| 7 | 10000 | 14.27 | 15.44% | 85.8~[107.8]ms / 588.5ms | 600.5ms, the run | 142.8M | 1792 |
| 7 | 100000 | 1.39 | 2.29~[1.59]% | 74.6~[219.9]ms / 589.6ms | 600.6ms, the run | 139.9M | 1792 |

```
bench/report.py --filter 'bm_priority_(boost/workers:[0-9]+/boosted:0|starved/.*)/low:4288/' --cols period,boosted \
    --metrics low_per_ms,low_coverage_pct,age_p50_ms,age_p99_ms,oldest_ms,items_per_second,max_spilled --rounds 3
```

**The floor equals removals divided by the period.** One worker completes 71.2M removals/s, giving
floors of 71.24, 7.12, and 0.712 joblets/ms at periods 1000, 10000, and 100000. Seven workers read
472.7, 47.94, and 4.81. Under overflow, the slower stream lowers the floor proportionally (20.75,
2.07, and 0.207 at one worker). The floor needs neither a heartbeat nor a clock.

**When the population fits, each starved joblet waits the population divided by the floor, with
100% coverage.** At period 100000, 16 / 0.712 = 22.5ms (measured 22.5ms), and 112 / 4.81 = 23.3ms
(measured 23.1ms). `oldest waiting` matches the median in every cell, so no joblet waits for a
second lap; each served priority keeps its own cursor
([starved_removal.md](../details/starved_removal.md#rules-and-per-priority-cursors)).

**The countdown adds no measurable cost to the stream.** The strict control reads 1.0% to 1.2%
above the boost control when the population fits, and 1.4% to 3.3% above under overflow (layout
noise between two binaries). Period 1000 slows seven workers by 1.9% against their control while
timestamping 467,600 dispatches/s. At 10000 and above, one worker stays within 0.4% of control and
seven workers stay within run spread.

**Under overflow, the resident turn serves every joblet in rotation, whereas the spill turn
phase-locks.** At period 1000, one worker reaches 94.8% of 4288 joblets (4064: all 4032 resident
entries plus 32 of 256 spilled), and `oldest waiting` hits the full run. At 10000 and 100000, the
600ms run is too short for a full lap (1248 dispatches at 2.08/ms) and reaches 14.7% and 1.54%,
roughly half the dispatches; see
[starved_removal.md](../details/starved_removal.md#single-stream-spill-phase-lock).
**Seven workers break the lock at period 1000 and reach 99.65%.** At 10000 they reach 15.44%,
roughly half of the run's dispatches, so the lock persists in part.

**The overflow p99 reflects the phase lock, not the floor.** At period 1000, one worker reads a
1.67ms median and a 390.6ms p99. Repeatedly served spilled joblets wait briefly, while resident
joblets wait about one lap (4288 joblets at half of 20.75/ms is 413ms).

### Zen+: starved removal
<!-- machine: benchmark_zen_plus.md -->

The heartbeat takes one of the 32 logical processors, so the loaded rows have 31 workers.

16 `low` joblets a worker, which fits the tree, 496 at 31 workers:

| workers | period | low a ms | reached | wait p50 / p99 | oldest waiting | stream |
|---|---|---|---|---|---|---|
| 1 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 600.1ms, the run | 65.1~[58.6]M |
| 1 | 0, the control | 0 | 0% | *none dispatched* | 600.1ms, the run | 66.72M |
| 1 | 1000 | 66.49 | 100% | 0.240ms / 0.245~[0.285]ms | 0.240ms | 66.49M |
| 1 | 10000 | 6.67 | 100% | 2.40ms / 2.42ms | 2.32ms | 66.69M |
| 1 | 100000 | 0.667 | 100% | 23.98ms / 24.01~[25.50]ms | 23.81ms | 66.73M |
| 31 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 600.6ms, the run | 1521.3M |
| 31 | 0, the control | 0 | 0% | *none dispatched* | 601.0ms, the run | 1473.8~[1361.6]M |
| 31 | 1000 | 1458~[1265] | 100% | 0.335ms / 0.374ms | 2.03~[8.30]ms | 1457.8~[1264.6]M |
| 31 | 10000 | 147.0~[133.2] | 100% | 3.34ms / 4.84~[21.73]ms | 3.82~[24.53]ms | 1469.9~[1331.9]M |
| 31 | 100000 | 14.69~[13.50] | 100% | 33.78ms / 38.63~[66.95]ms | 36.69~[66.75]ms | 1472.3~[1352.4]M |

```
bench/report.py --filter 'bm_priority_(boost/workers:[0-9]+/boosted:0|starved/.*)/low:16/' --cols period,boosted \
    --metrics low_per_ms,low_coverage_pct,age_p50_ms,age_p99_ms,oldest_ms,items_per_second --rounds 3
```

4288 `low` joblets a worker, of which 256 a worker wait on a spill list, 132,928 and 7936 at 31
workers:

| workers | period | low a ms | reached | wait p50 / p99 | oldest waiting | stream | spilled |
|---|---|---|---|---|---|---|---|
| 1 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 600.2ms, the run | 10.26M | 256 |
| 1 | 0, the control | 0 | 0% | *none dispatched* | 600.2ms, the run | 9.97M | 256 |
| 1 | 1000 | 9.96 | 70.08% | 3.25~[10.01]ms / 588.1ms | 600.2ms, the run | 9.96M | 256 |
| 1 | 10000 | 0.988 | 7.11% | 16.28ms / 588.2ms | 600.1ms, the run | 9.90M | 256 |
| 1 | 100000 | 0.098 | 0.793% | 80.68ms / 593.1ms | 600.2ms, the run | 9.95M | 256 |
| 31 | `boosted` 0, the boost control | 0 | 0% | *none dispatched* | 604.5ms, the run | 254.2~[231.3]M | 7936 |
| 31 | 0, the control | 0 | 0% | *none dispatched* | 605.0ms, the run | 254.6~[234.4]M | 7936 |
| 31 | 1000 | 254.1~[235.1] | 59.25% | 37.54~[54.04]ms / 592.0ms | 604.2ms, the run | 254.1~[235.1]M | 7936 |
| 31 | 10000 | 25.34~[23.41] | 6.77~[6.20]% | 70.70~[136.6]ms / 593.0~[628.2]ms | 604.1~[639.3]ms, the run | 253.7~[234.3]M | 7936 |
| 31 | 100000 | 2.53~[2.27] | 0.907~[0.636]% | 62.38~[242.5]ms / 594.5ms | 603.9ms, the run | 254.6~[229.6]M | 7936 |

```
bench/report.py --filter 'bm_priority_(boost/workers:[0-9]+/boosted:0|starved/.*)/low:4288/' --cols period,boosted \
    --metrics low_per_ms,low_coverage_pct,age_p50_ms,age_p99_ms,oldest_ms,items_per_second,max_spilled --rounds 3
```

**The floor equals removals divided by the period.** One worker completes 66.7M removals/s, giving
floors of 66.49, 6.67, and 0.667 joblets/ms at periods 1000, 10000, and 100000. Thirty-one workers
complete 1473.8M removals/s and read 1458, 147.0, and 14.69. Under overflow, one worker reads
9.96, 0.988, and 0.098.

**When the population fits, each starved joblet waits the population divided by the floor, with
100% coverage.** Dividing 496 joblets by 14.69, 147.0, and 1458/ms gives 33.8ms, 3.37ms, and
0.340ms; medians read 33.78ms, 3.34ms, and 0.335ms. At one worker, 16 / 0.667 = 24.0ms (measured
23.98ms). In the best round of every cell, p99 stays within 4.9ms of the median.

**The countdown adds no measurable cost to the stream.** At 31 workers, the strict control reads
3.1% below the boost control when the population fits and 0.2% above under overflow. Period 1000
costs 0.3% at one worker and 1.1% at 31 workers when the population fits. At 10000 and above,
every cell stays within 0.3% of control.

**Under overflow, one worker reaches fewer joblets than on the M1 Max because the 600ms run is
shorter than one lap.** One worker removes 9.97M joblets/s here, giving the resident turn 4.98
joblets/ms. One lap of 4032 resident entries takes about 810ms. At period 1000, the row reaches
70.08% (3005 joblets: about 2989 resident plus 16 spilled).

**The coverage counts at every period match the spill-turn lock formula.** One worker's spill turn
serves `256 / gcd(2 * period, 256)` distinct joblets: 16, 8, and 4 at periods 1000, 10000, and
100000. Measured coverage is 3005, 305, and 34 joblets, matching half the dispatches plus 16, 9,
and 4. See
[starved_removal.md](../details/starved_removal.md#single-stream-spill-phase-lock).

**At 31 workers, the run is shorter than one lap, and multiple workers partially break the lock.**
At period 1000, one resident lap takes about 980ms. Coverage reaches 59.25% (about 2,541 joblets
per worker), versus about 2,468 from the resident turn; the remaining ~73 come from the spill turn
(versus 16 for one worker). At 10000 and 100000, the excess is about 70 and 14 (versus 8 and 4).
These estimates assume the resident turn serves each joblet once per lap (not measured). The 600ms
run is too short to test full spill-list coverage.

**The overflow p99 equals the run duration, not the floor.** Every cell reads 588ms to 595ms
because a resident lap exceeds 600ms. At one worker and period 1000, the 3.25ms median reflects
the small set of spilled joblets served repeatedly.

**Under overflow, starved removal costs the stream less than `boost_n`.** At 31 workers, period
1000 reads 0.2% below control, whereas
[the boost reads 5.8% under its control](#zen-boost) on the same population. The two deliver
different floors, and the cause of the boost slowdown is not measured.

### Both machines: starved removal

- **The floor equals removals divided by the period on both machines.** One worker reads
  [71.24, 7.12, and 0.712 joblets/ms on M1 Max](#m1-max-starved-removal) and
  [66.49, 6.67, and 0.667 on Zen+](#zen-starved-removal) at periods 1000, 10000, and 100000.
- **When the population fits, each starved joblet waits the population divided by the floor with
  100% coverage on both machines.** At period 100000, M1 Max's 112 joblets wait
  [23.1ms](#m1-max-starved-removal) and Zen+'s 496 wait [33.8ms](#zen-starved-removal), with
  `oldest waiting` close to the median on both.
- **The countdown adds no measurable cost on either machine.** Period 1000 costs the loaded stream
  [1.7% on M1 Max](#m1-max-starved-removal) and [1.1% on Zen+](#zen-starved-removal).
- **Under overflow, the 600ms run completes one worker lap on M1 Max but not on Zen+.** One worker
  reaches [94.8% on M1 Max](#m1-max-starved-removal) and [70.08% on Zen+](#zen-starved-removal),
  matching resident dispatches plus the spill-turn lock subset on both.
- **Multiple workers break the lock on both machines, though only M1 Max finishes a full lap.**
  M1 Max's seven workers [reach 99.65% at period 1000](#m1-max-starved-removal); Zen+'s 31 workers
  [serve about 73 spilled joblets per worker versus 16 under the lock](#zen-starved-removal).
