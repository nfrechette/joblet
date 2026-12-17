# Benchmarks: Apple M1 Max

<!-- machine-match: Apple M1 Max -->
<!-- isa-match: n/a -->  <!-- The instruction set levels are x86-64 names, so this arm64 document declares none. -->

This document describes the Apple M1 Max test machine and how its hardware affects benchmark results. The measurement tables live in the question documents under [benchmarks/](https://github.com/nfrechette/joblet/tree/main/docs/benchmarks) inside the M1 Max subsections; see [the index at the end](#where-the-tables-are). **Read [benchmark.md](benchmark.md) for the rules on statistics, `~` markers, footnote markers, and arm builds.** The other platform document is [benchmark_zen_plus.md](benchmark_zen_plus.md).

**One `bench/regen.py` pass generated this machine's tables:** 71 `bench/report.py` commands and one `wc_ref` run, executed under the sleep guard so numbers across M1 Max subsections come from one session. Two kinds of tables sit outside this pass and state so directly: the `-cascade_stats` and `-eviction_stats` tables (their flags alter code generation and need a separate build) and the `bm_counters_*` rows (they require root and ran manually beside the pass on the same library).

```sh
git submodule update --init external/work_contract external/buildingcpp_include external/onetbb
python3 make.py -build -bench -compare_wc -compare_tbb -config release
bench/regen.py --document docs/benchmark_m1_max.md --list
```

## The machine

An **Apple M1 Max** (MacBookPro18,4) with 64 GB of memory. Its topology explains several measurement behaviors below:

| | performance | efficiency |
|---|---|---|
| cores | 8 | 2 |
| threads per core | 1, no SMT | 1 |
| L1i / L1d per core | 192 KB / 128 KB | 128 KB / 64 KB |
| L2 | 12 MB shared by 4 | 4 MB shared by 2 |
| clusters | 2 of 4 | 1 of 2 |

The cache line size is 128 bytes. `k_false_sharing_size` uses `std::hardware_destructive_interference_size`, which this toolchain sets to 256 bytes (twice the cache line, and four times an x86-64 line). Padding wider than a cache line costs only memory; padding narrower causes false sharing. See [what their padding costs them](benchmarks/calibration.md#m1-max-their-padding) for the measured impact.

**We measured the 256-byte overshoot instead of assuming it is free.** Five interleaved rounds across all migrating rows put 256-byte and 128-byte padding within a median of 0.0% of each other. We keep 256 bytes because narrowing it saves no time on this machine. This result applies only where `hardware_destructive_interference_size` exceeds the cache line.

* **Sweeps stop at 8 threads** because `hw.perflevel0.logicalcpu` is 8. The chip has 10 cores, but 2 are efficiency cores; Work Contracts' own driver loses a third of its throughput on those last 2 cores.
* **Every thread maps to a physical core.** There is no SMT, so two threads never share one core's L1 cache.
* **The 8 performance cores form two 4-core clusters**, each with a shared 12 MB L2 cache. A run with 2, 4, or 6 threads may stay inside one cluster or span both clusters, which changes the cost of shared writes. Because macOS biases threads by QoS instead of pinning them, cluster placement can vary between runs. Counts of 2, 4, and 6 therefore have more run-to-run drift than 1 and 8.

Verify the machine topology with `sysctl`:

```sh
sysctl hw.perflevel0 hw.perflevel1 hw.cachelinesize hw.memsize
```

Workers request `QOS_CLASS_USER_INTERACTIVE`. macOS lacks `pthread_setaffinity_np`, so this is a scheduler bias rather than a hard pin. The OS can still migrate a worker onto an efficiency core during a run.

**The clock forces batched latency samples.** `steady_clock` ticks every 41.67ns and takes ~15.7ns to read, against a ~23ns operation. A single operation cannot be timed directly. `bench_utils.h` records the mean over `k_latency_batch_size` operations, so latency percentiles on this machine are percentiles over batches.

## What this machine does to a number

**Do not compare numbers measured in different sessions.** Temperature and background activity shift results: rows that repeat to three significant figures inside one session have differed by 8% across sessions. That drift is why [benchmark.md](benchmark.md#how-to-read-this) requires interleaved A/B/A/B rounds.

**Repeatability varies sharply by arm:**

| arm | reproduces to | read |
|---|---|---|
| joblet, single threaded | three to four significant figures | the digits |
| joblet, multi threaded | ~1% end to end, and no cell of the scaling sweep flagged at all | the digits |
| Work Contracts, single threaded | four significant figures | the digits |
| `bm_wc_set` at `subtree:64` and at `chart` | bimodal across sittings, 3.9 to 6.8ns, though steady inside most of them | the mode, not the digits |
| oneTBB, single threaded | three significant figures | the digits |
| oneTBB, multi threaded | up to 95% between rounds of one sweep | the ratios |

The multi-threaded oneTBB variance is specific to its threaded loops, not general machine noise. In the three-round scaling sweep, **eight oneTBB throughput cells triggered the 5% flag while zero joblet cells did** (earlier sittings flagged fifteen). Single-threaded oneTBB rows are steady. Both arms improved after the round barrier stopped spinning on the main thread (see [the tail rows](benchmarks/latency.md#m1-max-tail)), but the ratio between them stayed the same.

### Why the round barrier parks here, and what a park costs

**The barrier parks at 8 workers, which matches the performance core count.** In one short pass, 75 of 155 rows of `bm_task_graph`, `bm_fork_join`, and `bm_scaling_steal` reported `barrier_parks`. Nearly all of them ran 8 workers and parked on 0.1% to 5.5% of rounds. Two 1-worker rows also parked (16 times and 1 time).

**The long gap comes from main-thread wakeup, not untimed work.** Barrier probes split each inter-round gap into three parts. The main thread's own work takes 0 to 3us. The other two parts are:

| part of the gap | ordinary round | round that parks |
| --- | ---: | ---: |
| spread between the first and the last worker to finish | 2us to 22us | 29us to 96us |
| the main thread's wake up | about 20us | 165us to 240us |

On every round that parks, worker finish spread plus main-thread wakeup reaches about 250us (the spin budget). At 8 workers, spinning workers hold all 8 performance cores, so the main thread wakes on the efficiency cluster, which can wake slowly. Waking the efficiency cluster from idle takes 382us to 784us (see [QoS class for the main thread](graveyard/round_barrier_m1_parking.md#qos-class-for-the-main-thread)).

**Slow wakeups also occur when cores are free.** Single-worker rows that start the clock inside the worker callable do not report `barrier_parks`, yet they still park: `bm_remove_hit` at 1 worker recorded 16 to 180 parks in one short pass with 9 cores idle.

**Cost of a park.** A parked worker starts 38us to 64us after barrier release, compared to about 1us on a normal round. That delay falls inside the timed window. On 8-worker `bm_task_graph`, it adds about 0.3% to the mean, and the best-of statistic filters most of it out.

**An unbalanced untimed round can also trigger a park before a timed round.** The spill arm of `bm_add_evict_contended` parked on every iteration until it seated unowned contexts by index (see [the contended overflow subsection](benchmarks/scaling.md#m1-max-contended-overflow)). The main thread woke in 25us on average there; four probes (per-worker add timing, per-phase park counts, main-thread wakeup, and per-worker fill time) isolated the imbalance. After the fix, the row still parks about 12,000 times per run at 8 threads, yet cells agree within 1% across three runs. Filling five unowned subtrees on the main thread likely exceeds the spin budget before the untimed fill round (not measured per phase).

**We keep the default barrier and main-thread setup.** Four alternatives were tested and rejected; see [round_barrier_m1_parking.md](graveyard/round_barrier_m1_parking.md). For Zen+ barrier behavior, see [benchmark_zen_plus.md](benchmark_zen_plus.md#when-the-round-barrier-parks-here-and-what-it-costs-a-32-thread-cell).

**These probe figures come from one process per arm** (`--benchmark_min_time=0.1s`, no alternation). Treat them as magnitudes rather than exact digits.

### What code placement is worth here

**A small percentage move in `joblet_bench` does not prove a code change.** In one six-round A/B comparison with tight spreads, `bm_add_batch` moved by **+1.5% to +2.7%** even though its machine code was identical (131 instructions, 2 stack accesses, differing only in one immediate offset because the thread context grew by 16 bytes). Only the link address changed (`0x1000a81e8` to `0x1000a831c`, shifting its offset inside a 64-byte line from 40 to 28). **The move came purely from code layout.** Likewise, the -1.8% change on `bm_remove_hit/priority:0` in the same pair proves nothing.

Verify small changes with a static instruction count or an isolated harness with stable layout. Because this is a build comparison rather than a table, `bench/regen.py` does not cover it; it establishes the rule in [benchmark.md](benchmark.md#how-to-read-this).

### What an atomic costs here, and one number is not enough

**Atomic cost is bimodal and depends solely on the target address.** Repeatedly writing the same word costs 3.1x as much as writing distinct addresses:

| one uncontended 64 bit `fetch_or`, one thread | |
|---|---:|
| same word, each iteration depending on the last | 6.89ns |
| same word, iterations independent | 6.91ns |
| 8 words of one 64 byte line, in turn | 2.20ns |
| 64 bytes of one line, in turn, byte wide | 2.19ns |
| one word per 128 byte granule, 16 granules in turn | 2.20ns |
| one word per 128 byte granule, 256 granules in turn | 2.19ns |

Writes to the same address serialize even when iterations are independent. Writes to different addresses pipeline at 2.20ns whether they sit on one 64-byte line or across 256 separate 128-byte granules. Operand width makes no difference (byte-wide atomics also measure 2.19ns).

**Which cost applies depends on the access pattern of the site.** Leaf masks spread writes across 64 entries and pay 2.2ns. Hot single words pay 6.9ns: a subtree's work mask during a run of adds at one priority, `free_leaf_mask` when draining a full subtree, and the spill list claim word. Estimating those sites at 2.2ns understates their cost by 3.1x.

**This corrects an earlier 1.8ns figure.** The 1.8ns slope from the least-squares fit over [`bm_wc_set`](benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document) amortized writes to distinct addresses, putting it about 20% below the 2.2ns measurement. It never measured repeated writes to one word.

A standalone scratch program measured this table outside `joblet_bench`, so `bench/report.py` does not regenerate it. Rebuild the scratch probe before trusting these numbers on a new toolchain.

### What an instruction costs here, and most of them are free

**The removal path has about 19 instructions of ALU slack, so extra ALU instructions cost nothing until that slack fills.** We added N independent ALU instructions to the drain hot tail in an isolated drain probe and interleaved arms in one session. Percent change relative to zero ballast:

| ballast, extra instructions in the drain | +7 | +11 | +19 | +23 | +27 | +35 |
|---|---:|---:|---:|---:|---:|---:|
| local drain, realtime | -1.5% | -2.0% | -1.3% | -0.4% | +1.3% | +4.8% |
| local drain, high | +0.5% | +0.2% | -0.5% | +1.8% | +3.4% | +9.1% |
| local drain, normal | -0.9% | +2.3% | +2.3% | +0.5% | +3.0% | +8.6% |
| local drain, low | -0.4% | -0.4% | +0.0% | +1.6% | +3.4% | +8.6% |
| steal, realtime | -0.5% | -0.2% | +1.8% | +2.3% | +3.1% | +5.6% |
| steal, high | +1.1% | +0.5% | +1.8% | +2.1% | +3.1% | +6.5% |
| steal, normal | -0.2% | +0.2% | +0.7% | +0.8% | +1.6% | +4.2% |
| steal, low | +0.5% | +0.6% | +1.3% | +1.8% | +2.7% | +5.3% |

*Not regenerable from this tree: requires ballast compiled into the drain probe. See [the graveyard](graveyard/shorter_removal_tail.md).*

**The knee sits near +19 instructions locally and +11 on a steal.** Past the knee, each instruction adds 0.3% to 0.6% (30 to 50ps; 20ps averaged from 0 to +35). **Below the knee, ALU instructions are free**, because the path waits on load slots and atomic latency rather than issue width.

**Loads have no slack.** Repeating the experiment with independent L1 loads from the thread context's cache line (already touched by the removal):

| ballast, extra loads in the drain | +4 | +8 | +16 |
|---|---:|---:|---:|
| local drain, realtime | -0.4% | -1.3% | +0.9% |
| local drain, high | +1.8% | +3.4% | +6.8% |
| local drain, normal | +0.7% | +2.8% | +5.8% |
| local drain, low | +2.6% | +9.8% | +10.0% |
| steal, realtime | +0.2% | +1.9% | +4.3% |
| steal, high | +0.8% | +2.1% | +4.9% |
| steal, normal | +1.0% | +2.6% | +5.7% |
| steal, low | +1.8% | +3.2% | +7.2% |

**Each extra load costs about 39ps from the very first load** (roughly twice the post-knee instruction cost). Deleting either of the two removable real loads from the drain saves 0.52% and 0.55%. **The source cache line does not matter:** loading from the tree's read-only line instead of the context's modified line measures 40.2ps per load versus 39.7ps. Seven of the eight rows rise monotonically from +4 loads (only local `realtime` stays flat on both ALU and load ballast). **The removal path is load-bound, not issue-bound.** Static instruction counts (including those in [README.md](https://github.com/nfrechette/joblet/blob/main/README.md)) indicate code size, not execution time below the knee.

**A control experiment confirms this.** Merging two `ldr` instructions into one `ldp` (one fewer instruction, still two loads) changed runtime by +0.24% across eight cells, within the probe's 0.2% noise floor plus placement.

**A function stack frame is free, whereas spills inside a loop are not.** Two functions with identical bodies -- one clobbering x19 to x28 to force six `stp`/`ldp` pairs and an `sp` adjustment -- measured 2.19ns and 2.07ns per call (the framed version was slightly faster due to placement). The frameless-leaf rule does not save prologue/epilogue cost; it eliminates 24 spills inside `try_remove_from_subtree`'s hot loop, which cut `bm_remove_miss` from 6.37ns to 5.62ns.

### The task graph chase loss at five to seven threads

**At 1 and 8 threads, joblet and the per-thread queue match on `chase_4m` and `chase_256m`, while 5 to 7 threads show a +15% to +36% gap on M1 Max.** Zen+ does not reproduce this gap, and eight hypotheses (steals, root mask writes, store misses, read-only tree line, fabric contention, ordered atomics, idle loop, and reset) were ruled out. The investigation is closed because neither test host supports per-load address and latency samples; see [m1_chase_5_to_7_threads.md](graveyard/m1_chase_5_to_7_threads.md) for the full record.

## Where the tables are

**This document describes the M1 Max hardware; all measurement tables live in [benchmarks/](https://github.com/nfrechette/joblet/tree/main/docs/benchmarks)**, grouped by question. See the index table in [benchmark.md](benchmark.md) for the full list of question documents.
