# Benchmarks

This document defines the rules and methodology for the joblet tree benchmarks against Work Contracts and oneTBB.

**This document holds no measurements of its own.** It defines how to read every table: what each cell represents, which statistic each column reports, and how each comparison arm builds and runs.

**The measurements live in [benchmarks/](https://github.com/nfrechette/joblet/tree/main/docs/benchmarks), one document per group of questions.** Each question states its result and method once. It then provides one subsection per machine (with the tables, the commands to regenerate them, and machine-specific conclusions) and one "Both machines" subsection that compares the conclusions rather than the raw numbers. Read the documents in this order, which is also the order `bench/regen.py` uses:

| document | questions |
|---|---|
| [benchmarks/calibration.md](benchmarks/calibration.md) | what a weight costs, the payload matrix, Work Contracts' published chart, and whether each rival arm is measured fairly |
| [benchmarks/one_operation.md](benchmarks/one_operation.md) | one thread: bare structure cost, caller overhead, add runs, add-remove pairs, Work Contracts tree size, and a full tree |
| [benchmarks/priorities.md](benchmarks/priorities.md) | the four priorities at rest and under load, mixed workloads, urgent work wait time, and phased frames |
| [benchmarks/starvation.md](benchmarks/starvation.md) | `boost_n` and `k_starved_removal_period` starvation bounds when the population fits and under overflow |
| [benchmarks/scaling.md](benchmarks/scaling.md) | steady-state loop, occupancy, oversubscription, single producer, bursts, and contended overflow |
| [benchmarks/topology.md](benchmarks/topology.md) | single-subtree savings on one thread, N producers to one consumer, domain-level cost and benefit, and subtree aliasing |
| [benchmarks/task_graph.md](benchmarks/task_graph.md) | dependency graphs: shapes, misses, cascades, write probes, counters, and visit order |
| [benchmarks/wide_graph.md](benchmarks/wide_graph.md) | wide task graphs whose frontier exceeds one subtree, overflow, and eviction |
| [benchmarks/fork_join.md](benchmarks/fork_join.md) | tree growth from one root, and the population it forms |
| [benchmarks/publish_groups.md](benchmarks/publish_groups.md) | batch add value during traversal, and publish run lengths |
| [benchmarks/latency.md](benchmarks/latency.md) | operation latency distribution, and one hop of a chain |
| [benchmarks/fairness.md](benchmarks/fairness.md) | whether each work item gets service, and which thread owns the population |
| [benchmarks/steal_policy.md](benchmarks/steal_policy.md) | masked removal, urgent-work wait under steal masks, and steal policies with and without data buffers |

**A benchmark number depends on the machine as much as on the code.** The two test machines differ in core count, cache line size, SMT, and memory topology. No table puts both machines side by side, and you must not compare a raw number from one machine against a raw number from the other. Each machine has a platform document that describes its hardware, explains its measurement behavior, and declares it for `regen.py`:

| document | machine |
|---|---|
| [benchmark_m1_max.md](benchmark_m1_max.md) | Apple M1 Max, 8 performance cores, 128 byte line |
| [benchmark_zen_plus.md](benchmark_zen_plus.md) | AMD Zen+, 16 cores and 32 threads, 64 byte line |

```sh
git submodule update --init external/work_contract external/buildingcpp_include external/onetbb
python3 make.py -build -bench -compare_wc -compare_tbb -config release
```

The harness builds and runs both rivals locally instead of quoting external numbers. Each rival uses its own switch and submodules: `-compare_wc` for Work Contracts and `-compare_tbb` for oneTBB. Neither switch is sticky. A plain rebuild drops the rival arms silently and produces narrower tables instead of an error. Always include the build switches above when you rebuild for comparison tables.

```sh
./build/bin/joblet_bench --benchmark_list_tests   # List all registered benchmarks.
./build/bin/joblet_bench --benchmark_filter=bm_add
```

`./bench.sh` runs a full pass with `-bench_filter=-(bm_tbb|bm_wc)`. It measures joblet rows and skips the rival arms even when the binary includes them. **No table comes from a full pass.** Every table names the exact `bench/report.py --filter` command that generates it. `bench/regen.py` reads those commands from the host's subsections in `docs/benchmarks/` and runs only those commands, so the commands and tables stay in sync:

```sh
bench/regen.py --list                          # Print every table command for this host without running it.
bench/regen.py --section 'fairness'            # Re-measure one section.
bench/regen.py --markdown > tables.md          # Generate all tables in markdown format.
bench/regen.py --document docs/benchmark_zen_plus.md --list   # List another host's tables.
bench/regen.py --document docs/benchmarks/priorities.md --list  # List all machine subsections in one file.
```

`regen.py` selects the platform document from the current host and refuses to run if it does not recognize the host. **Each machine subsection enforces this guard** with a `<!-- machine: ... -->` marker that names its platform document. `regen.py` measures only the subsections that match the current host. This prevents a table from one machine from being pasted under another machine's heading. `regen.py` also rejects any table command outside a machine subsection, and any question document missing from the index above.

**Every table on a machine uses one x86-64 instruction set level, declared in its platform document.** The `-isa` switch of `make.py` accepts `baseline`, `v2`, or `v3`. Baseline is standard x86-64 without POPCNT. `v2` adds POPCNT. `v3` adds BMI1 and BMI2. This choice directly affects tree performance. Without POPCNT, `std::popcount` compiles to a twelve-instruction sequence, and four such calls sit on live paths in `joblet_tree.impl.h`. `blsi` replaces the manual bit isolation in `scan_bit_from`, and `andn` executes every mask clear. Changing the ISA level shifts every cell in every table, and no table column records the level.

**The ISA level applies to every comparison arm, not only joblet.** CMake sets it at the directory level, so oneTBB, Google Benchmark, and `wc_ref` all receive the same target flags. Although `wc_ref` is an external driver and omits this project's warning flags, the directory property still applies the ISA level to it. This prevents compiler-target differences between joblet and its rivals.

A platform document declares its level in an `<!-- isa-match: ... -->` marker beside its `machine-match` marker. `regen.py` refuses to write into a document if the binary's ISA level does not match. `bench/report.py` prints the ISA level beside the machine name above every table. The binary reports this level in its JSON context based on compiler macros rather than the build switch. Arm64 documents declare `n/a` because these level names apply only to x86-64.

## How to read this

**The primary statistic is `best_ns_per_op`, the fastest batch of the run.** Every timed loop warms up before measurement (branches, cache lines, and pages are already hot). Batches do not vary because the code gets slower; they vary because external activity interferes with a batch. The mean includes that interference, while the minimum isolates a clean run. When a table reports the mean instead, it states so explicitly -- this happens only when contention interference is the quantity under test.

**`~` marks a cell whose rounds disagreed by more than 5%, and the bracket holds the other end: `13542~[612934]`.** `bench/report.py` writes both values and prints the exact spread on stderr. A minimum over a bimodal distribution reports only the lucky round, so treat a marked cell as a range rather than a single number. The marker attaches to the specific metric that moved.

**Some arms exhibit two distinct modes, and the range itself is the result.** On Zen+, queue arms whose pop waits on another thread's push measured 13ms in one window and 600ms in another window of the same evening, while joblet cells beside them stayed steady. The best round alone hides that behavior, so the table must report both ends. For this reason, `bench/regen.py` **spreads the rounds of each table across the whole pass**: round one of every table, then round two, and so on. A cell's range therefore spans an hour instead of two minutes. Each round still runs the table's full filter, so arms stay interleaved A/B/A/B inside every round. **A platform document may declare a sentinel** -- a few cells that distinguish the machine states. `regen.py` runs the sentinel before each round and after the last round, and the platform document records those readings beside the pass. See [benchmark_zen_plus.md](benchmark_zen_plus.md) for the Zen+ states.

**Bold marks the best cell in a comparison group, and nothing else.** Usually each row is an arm and each column is a swept axis, so competing cells sit vertically in a column. When arms are columns, the comparison reads across the row. In grouped tables (for example, blocks per thread count or rows per weight), the comparison applies within each group. Tied best cells are all bold; bold row labels are headings, not cells. **Columns with no contest use no bold**: derived differences, spreads, `DESCRIPTIVE` counters, or a single arm shown in multiple ways. Do not use bold for general emphasis in tables.

**The best round depends on the metric direction.** `--rounds` selects the minimum for times, spreads, and failure rates, and the maximum for throughput metrics (`items_per_second` and `background_ops`). Until 2026-08-16, `report.py` took the minimum of all metrics, which selected the slowest round for throughput cells and understated some scaling rows by up to 6.8%. That artifact put joblet's normal-priority scaling row below its realtime row. `report.py` now prints the selected statistic per metric in its header line. **Add any new higher-is-better metric to `HIGHER_IS_BETTER` in `report.py`**, because `report.py` defaults to minimum without complaint.

**Descriptive metrics belong in `DESCRIPTIVE`.** This third list covers metrics that describe workload behavior rather than speed: `topology_cv`, `max_spilled`, resident percentages, publish group counters, and the partition pair below. Neither end is "better". `report.py` prints the lowest value and labels it "lowest, no better end" instead of "min". Read these cells as ranges.

**`affinity_pct` and `owner_cv` form a pair that you must read in order.** The harness assigns each joblet to the thread that serviced it most often. `affinity_pct` is the mean share of a joblet's services performed by that owner thread. At 100%, every joblet has a clear owner and `owner_cv` measures how evenly threads own joblets. At `100 / threads`%, every thread services every joblet equally, no joblet has a real owner, and `owner_cv` only reflects tie-breaks. Always read `affinity_pct` first, then `owner_cv`. Both metrics sit in `DESCRIPTIVE`.

**Every table includes the command that regenerates it**, or a note explaining why none exists. Two items cannot be regenerated from this suite and carry a footnote marker where they appear: Work Contracts' multi-threaded scaling and fairness rows, which come from its own `src/executable/benchmark` driver because `bm_wc_scaling_local` runs at one thread only.

**Do not compare numbers measured in different sessions.** Machines drift with temperature and background load. Differences below a few nanoseconds require both arms to run in the same session, interleaved A/B/A/B. `bench/report.py --rounds` automates this interleaving and flags spreads above 5%. Each platform document quantifies cross-session drift on its hardware. A `regen.py` pass is one session that spreads rounds via `report.py --rounds-file`; `--back-to-back` runs all rounds of a table in one call instead.

The same rule applies when you compare two commits. Create a `git worktree` for the other commit, build both binaries **with the exact same comparison switches**, and alternate them in one session. Build switches affect binary layout: a binary built without `-compare_wc -compare_tbb` shifts code layout enough to move `bm_dispatch` (which touches no tree) by 25%. Built with identical switches, both binaries measure the same value on `bm_dispatch`.

Watch out for one build trap: running `make.py` without `-bench` omits the benchmark target but leaves the old `joblet_bench` binary in `build/bin`. Two runs that look identical can execute different binaries. `wc_ref` behaves the same way with `-compare_wc` and carries no version stamp, so verify what built it before you quote its rows.

**Read shape-swept benchmarks per shape; do not average across shapes.** `bm_task_graph` sweeps four shapes whose node times and spreads differ by up to 40x. A mean across the sweep is dominated by the slowest shape and the noisiest cells. For example, a 25% gain on `stencil` looked like a few percent across all 48 cells. Pivot on the swept axis with `--cols` and read each row separately. Average across a sweep only when all cells have similar magnitude.

**Below about 3%, this suite measures code placement as much as code quality.** Unchanged functions shift in the binary when earlier code in link order changes, which can move a row more than a small optimization. Each platform document measures its placement sensitivity: [M1](benchmark_m1_max.md#what-this-machine-does-to-a-number) and [Zen+](benchmark_zen_plus.md#what-this-machine-does-to-a-number). Claims of that size require a static instruction count, an isolated harness, or a median across several function alignments. **A single build of `joblet_bench` cannot prove a sub-3% change**, even with tight round spreads.

## Comparing across machines

**Cross-machine comparisons live in the question documents beside the tables they cite.** Each question in [benchmarks/](https://github.com/nfrechette/joblet/tree/main/docs/benchmarks) ends with a "Both machines" subsection that states which conclusions hold on both machines and which do not. **Every cited number links directly to the machine subsection above it.** Because these summaries are hand-written rather than regenerated, the direct links make stale citations obvious.

**Read "Both machines" to see whether a conclusion survives different hardware, not as a race between machines.** The two machines differ in core count, cache line size, SMT, and memory topology, so raw ratios between them isolate no single factor.

**Three hardware differences on Zen+ test claims that the M1 cannot test:**

* **`std::hardware_destructive_interference_size` is 256 on the M1 toolchain (128 byte line) and 64 on x86-64 (64 byte line).** Every padding choice in this library was first measured at 256 bytes, where overshoot costs only memory. Zen+ tests whether 64 bytes is enough -- and **it is not**. [The Zen+ padding experiment](benchmarks/calibration.md#zen-their-padding) rebuilt a rival at 128 bytes and gained up to 67% on a 64-byte-line CPU, showing that the destructive interference granule is 128 bytes regardless of the toolchain constant. `k_false_sharing_size` now enforces a 128-byte floor (256 on M1, 128 on Zen+).
* **The M1 has no SMT, so thread count equals core count.** Zen+ has SMT, so each document specifies where its sweep stops and where SMT begins.
* **The M1 groups performance cores into two 4-core clusters with shared L2; Zen+ groups cores into CCXs over Infinity Fabric.** Both topologies bend scaling curves, but at different thread counts and magnitudes.

No regenerated Zen+ table includes hardware counter columns. `-counters` relies on Apple's private `kperf` and `kperfdata` frameworks, and `make.py` rejects `-counters` off Apple Silicon. On Zen+, AMD uProf reads the PMU externally. Those counter tables (in [task_graph.md](benchmarks/task_graph.md#zen-counters)) include a uProf recipe instead of a `bench/report.py` command and are outside `regen.py`.

## Methodology

### How big a joblet is, and why it differs by row

A caller embeds `joblet_t` inside its own job object, so the benchmark's joblet size models the caller's object. Rows where a joblet can migrate to another thread use `bench_joblet_t`, which pads to a full false-sharing granule (`k_false_sharing_size`). Real jobs carry captures or descriptors; a 16-byte joblet packs many jobs per cache line, amortizes cross-core transfers, and mixes caller-array false sharing into tree contention numbers. Rows where one thread owns the joblet from start to finish use `compact_joblet_t` (`sizeof(joblet_t)` plus a dispatch pointer). Single-thread rows have no cross-core false sharing, so padding would only inflate the working set.

The packing factor is `k_false_sharing_size / sizeof(compact_joblet_t)`, which differs by machine. This is another reason multi-threaded rows are not directly comparable across machines.

**Every comparison arm uses the same joblet type as the joblet row beside it.** The oneTBB arms choose per benchmark: `bm_tbb_q_push` uses `compact_joblet_t` (matching `bm_add`), and `bm_tbb_q_steal` uses `bench_joblet_t` (matching `bm_remove_steal`).

**These numbers do not compare with revisions before this split.** Multi-threaded M1 rows moved by up to 43% when joblets stopped packing 16 per cache line. That shift reflects the measurement model, not a change in the tree.

### Leaf density

**Result: every benchmark in these documents runs with completely full leaves, which is the worst case for entry release.** Real workloads sit at or below these release costs.

This section uses arithmetic rather than measurement, so it applies equally to both machines. Entry release runs a `fetch_or` on the leaf's `free_joblet_mask`. When `old_free_joblet_mask == 0` (the leaf was full), release also updates the subtree's `free_leaf_mask` to mark the leaf available. **Every release into a full leaf costs one extra atomic.**

That cost depends on per-leaf density, not total footprint. For a packed population of N, only the last leaf is partial, so the fraction of releases into a full leaf is `64*floor(N/64) / N`:

| N | 64 | 65 | 100 | 127 | 128 | 1000 | 1023 |
|---|---|---|---|---|---|---|---|
| releases into a full leaf | 100% | 98% | 64% | 50% | 100% | 96% | 94% |

The allocation hint keeps the population packed because each freed entry returns to its previous slot. The descent bias rotates across leaves, but it selects which joblet to remove, never which slot to fill.

**Every benchmark runs at 100% leaf density**: `resident:63` packs 64 joblets into one leaf, and `bm_scaling_local` runs 64 and 1024 joblets per thread (1 and 16 full leaves). Both agree within 1.3% in the occupancy sweep, which confirms that density rather than footprint controls the cost. Only `resident:0` (one joblet in 64 slots) and burst rows (which drain to empty) avoid the extra atomic. Two real regimes also avoid it: populations under 64, and sparse populations left behind after a backlog shrinks across many leaves.

**The machine sets the price of that extra atomic.** On Zen+, it costs about 6.5ns (three quarters of a 9ns add); on the M1 Max, it costs one fifth of an add. Because the free entry cache removed the other atomic from add, this release atomic stands out more.

### The harness

The suite uses Google Benchmark as its driver, but overrides its timing and threading model in `bench/sources/bench_utils.h`:

* **`PauseTiming` costs far more than the operations under test.** Every timed region therefore measures a full batch under `UseManualTime`, with setup and teardown outside the clock. The `Time` column shows the batch duration; read the custom counters beside it. Multi-threaded benchmarks run a fixed wall-clock window rather than a fixed operation count. Under a fixed operation count, fast threads finish early and spin at the barrier, taking cores from active threads, and `thread_cv` becomes zero by construction. All workers share one fixed stop instant before release.
* **`Threads()` reuses the caller thread across benchmarks.** Every benchmark instead runs on a `worker_team_t`, while the main thread only orchestrates. The team owns one `joblet_thread_context_t` per worker and registers them in index order inside its constructor. Because registration binds to the context rather than the calling thread, worker *i* owns subtree *i* when subtree count equals worker count. Per-thread measurements therefore map directly to known subtrees.
* **The main thread must not read the tree.** `get_stats` walks every leaf node. If the unpinned main thread reads the tree from another core, it pulls those cache lines away from the workers, and the next timed round pays to fetch them back. Before this fix, short timed regions produced two bimodal values almost 2x apart depending on where the OS placed the main thread. `worker_team_t` now reads stats on the last worker to exit each round, and `check_fast_path` and `drain_tree` use that copy. Each worker also copies its callable so it does not read captures from the main thread's stack during the timed region.
* **The round barrier spins and then blocks, and `barrier_parks` counts the blocks.** `spin_backoff_t` spins for 250us and then blocks with no yield phase. `wait_for_workers` blocks immediately because the main thread runs no work. A worker that parks wakes late inside the next timed window. Every row where a park can affect the timed window reports `barrier_parks`, including oneTBB and Work Contracts arms. The 21 single-worker rows that start the clock inside the worker callable do not report it because timing starts after wakeup. Each platform document explains why parks occur and what they cost.
* **No wait in the harness uses a flat `std::this_thread::yield()` loop.** On MSVC, `yield()` calls `SwitchToThread`, which yields only to a runnable thread on the same logical processor. Because `pin_bench_thread` pins one worker per logical processor, `SwitchToThread` returns immediately and holds the core at 100%, starving the unpinned main thread. Before `spin_backoff_t`, one benchmark took over five hours on the 32-thread Zen+ machine. On macOS, a yield causes a worker to miss the next round release (see [Yields in the round barrier](graveyard/round_barrier_m1_parking.md#yields-in-the-round-barrier)). The two yields in `bench_tbb_task.cpp` run once per 250us budget, not in a tight loop. `test_joblet_tree_bulk_steal.cpp` has two flat yield loops, but its threads are unpinned and untimed.

**A latency sample measures a batch, not a single operation.** Reading the clock costs a large fraction of a ~23ns operation. `latency_histogram_t` records the mean over `k_latency_batch_size` operations, so latency percentiles are percentiles over batches. Each platform document gives its clock tick and read cost.

Thread sweeps stop at the machine's physical core count (or logical count on Zen+ for SMT points). Each platform document describes how it detects core count and whether it pins or biases threads.

### The contention weight

`weight` controls contention on every multi-threaded benchmark. Because a joblet carries no work itself, each benchmark calls `spin(weight)` in `bench_utils.h` between removal and re-add. `spin(weight)` runs a dependent multiply-add chain of `weight` iterations, matching the role of Work Contracts' `hash_task<N>`.

The ratio of work to scheduler cost is what matters. A low weight stresses the scheduler; a high weight hides it. **Weight 0 measures the tree itself**, while larger weights verify that nothing breaks under real work. Near-linear scaling at high weight proves little because 96% of the time is independent arithmetic.

`weight` is an iteration count, not a duration. Each platform document measures the time per weight and compares it against `hash_task`.

**`spin(weight)` is only one payload shape, and gaps at a weight depend on that shape.** `DoNotOptimize` keeps the chain value on the stack, so each iteration executes a load, a multiply-add, and a store that forwards to the next load. The out-of-order window overlaps the end of one job with the start of the next, and the scheduler sits between them. The payload axis below tests how much that shape matters.

### The payload axis

Four rows sweep the payload kind instead of the weight: `bm_task_graph_payload` (on `independent`), `bm_scaling_local_payload` (at the baseline working set), and their per-thread queue controls (`bm_tbb_q_graph_dag_payload` and `bm_tbb_q_scaling_local_payload`). **A fifth row, `bm_payload_inline`, runs the same payloads with no scheduler.** Subtracting the inline cell from an arm's cell gives the scheduler's net cost, including lost out-of-order overlap.

Each row runs at one thread and at all performance cores, with both a short job and a long job. `payload_kind_t` in `bench_utils.h` defines the ten kinds:

| kind | what a job does | what it keeps in flight |
|---|---|---|
| `stack` | the weight's own loop | a multiply chain through a store and a forwarded load |
| `reg` | the same chain in a register | one multiply chain |
| `ilp` | eight independent add, shift and xor chains | as many ALU operations as the core issues |
| `fp` | a floating point multiply and add chain | one chain on the FP units |
| `branch` | a branch on a random bit | a mispredict on half of them |
| `hash` | lookups in a half full 16KB open addressing table | a multiply, loads and data dependent probes |
| `chase_64k`, `chase_4m`, `chase_256m` | a pointer chase, one 128 byte line a hop | one load at a time, each at that size's latency |
| `stream_64m` | a sequential sum that each job continues | loads at the memory bandwidth |

**Each worker starts at its own offset in the payload buffers.** `seed_payload_cursor` initializes each thread's cursor from a hash of its worker index before the row runs. When all workers started at offset 0, two SMT threads on one Zen+ core chased the same cache lines together, which hurt joblet more than the queue and measured thread alignment instead of the scheduler.

**Iteration counts target about 100ns and 1us on the M1.** Read `bm_payload_inline` for actual job duration on any other machine. Chase names reflect buffer size, not cache level: 64KB fits in L1 on the M1 and in L2 on Zen+.

**`bm_payload_inline` is not a strict lower bound for every payload.** Back-to-back memory chases can overlap misses across consecutive jobs, which no scheduler arm preserves. Compare those columns across scheduler arms rather than against the inline row. Similarly, `stream_64m` at full core count saturates memory bandwidth; scheduler overhead leaves bandwidth idle between jobs, so compare across arms rather than against inline.

### The streamed producer rows

`bm_scaling_steal` and its rivals seed a batch outside the clock and time only the drain. Because that batch must fit inside one joblet subtree, it splits across all consumers. At high thread counts, each consumer steals fewer items and spends a larger share of the window on the fixed miss tail at the end of the drain. `bm_scaling_stream`, `bm_tbb_q_scaling_stream`, `bm_wc_scaling_stream`, and `bm_tbb_task_scaling_stream` address this limit. One producer adds joblets continuously while consumers drain them, so each consumer receives the same work budget at every thread count.

**Both benchmark shapes stay in the suite because they test different behaviors.** Seeded rows load the structure at full width with a zero-cost payload because the producer runs off the clock. Streamed rows are the only multi-threaded rows where adds and removals contend on the same cache line; in all other rows, each thread re-adds what it removes.

**All arms share one flow-control mechanism in `bench_utils.h`.** Sharing `k_stream_per_consumer` and `k_max_resident` guarantees that every arm holds the same work per consumer and the same residency cap. Each consumer publishes its completion count to its own cache line after every operation. The producer checks a cached sum and re-reads consumer lines only when the cached sum indicates a full cap. Because the cached count can only lag behind, the producer stalls early rather than late. This keeps the joblet arm off the borrow path by construction: the cap is half a subtree, and borrows leave no spill trace for `check_fast_path` to detect after the window closes.

**Streamed rows use their own weight list instead of `k_weights`.** One producer stays ahead of N consumers only when a consumer's payload takes longer than N adds. Standard weights are too small at high consumer counts, so two large weights let the widest column measure a loaded structure. Weight 0 stays in the sweep to measure the work-starved regime.

**Read `stall_pct` and `miss_pct` together to identify the regime.** `stall_pct` is the fraction of adds that waited for room; `miss_pct` is the fraction of removals that returned empty. High stall means residency hit the cap and the cell measured a loaded structure. Low stall with high miss means the producer could not keep up and the cell measured single-producer add throughput. On seeded rows, `miss_pct` reflects only the fixed end-of-drain tail and shows where stealing stops dominating the measurement.

**No single-producer row can isolate scheduler overhead at high thread count.** Keeping one producer ahead of N consumers requires a payload much larger than N adds, so loaded cells at high thread counts are mostly payload on every arm. Compare ratios between arms at one weight, and examine the curve shape rather than absolute levels.

Two rival arms require different submission paths. Work Contracts pre-allocates the full stream as distinct contracts before the window because an already-pending contract cannot be scheduled again, and recycling contracts would require a handback channel that joblet's producer lacks. The oneTBB task arm uses `task_arena::enqueue` instead of `spawn`: `spawn` pushes into the caller's own deque, which forces every task out through locked steals when a producer never returns to the scheduler, and external threads cannot fill worker deques. `enqueue` is slower per call, but it is the real interface for an external producer.

### The task graph shapes

`bench/sources/bench_graph_workload.h` generates every graph in the suite, and all arms traverse the exact same generated graph.

The diagrams below show the graph shapes. Machine-specific timings live in [benchmarks/task_graph.md](benchmarks/task_graph.md) and [benchmarks/fork_join.md](benchmarks/fork_join.md).

`bm_task_graph` sweeps four layer-major shapes. Every edge crosses exactly one layer boundary, so every graph is acyclic by construction. Each graph ends at a single sink node whose in-degree equals the width, signaling completion. All four shapes contain `width * depth + 1` = 32769 nodes, so differences reflect topology rather than size.

```
independent            128 wide x 256 deep, in-degree 1, frontier 128

   o    o    o    o        layer 0, 128 sources
   |    |    |    |
   o    o    o    o        one edge, same column
   |    |    |    |
   :    :    :    :        256 layers
   |    |    |    |
   o    o    o    o        layer 255
    \   |    |   /
     `--+----+--'
         [S]               the sink, in-degree 128
```

```
stencil                128 wide x 256 deep, in-degree 3, frontier 128

+->o   o   o   o<-+        columns c-1, c, c+1 of the layer above,
|  |\ /|\ /|\ /|  |        and the row wraps: column 0 takes column 127
|  | X | X | X |  |
|  |/ \|/ \|/ \|  |
+->o   o   o   o<-+
```

```
all_to_all             64 wide x 512 deep, in-degree 64, frontier 64

   o    o    o    o        half the width of the other three shapes
    \   |    |   /         to keep total edge count bounded
     `--+----+--'
     ,--+----+--.          every node of a layer feeds every node
    /   |    |   \         of the next layer
   o    o    o    o
```

```
random                 128 wide x 256 deep, in-degree 1 + geometric(mean 3)

   o     o     o     o     o      layer L
    \     \    |    /     /
     `-.   \   |   /   .-'        one mandatory edge in the same column,
        `-. \  |  / .-'           plus 3 more on average, drawn from
           `-\ | /-'              distinct columns of the layer above
              (o)                 one node of layer L+1, parents shown
```

Two additional shapes have their own dedicated benchmarks:

```
chain                  2048 nodes, in-degree 1, frontier 1

   o -> o -> o -> o -> ... -> o
   ^                          ^
   source                     sink

   Separate row: only one node is ready at a time, which measures
   hop latency rather than throughput.
```

```
wide stencil           8192 wide x 4 deep, the bm_task_graph_overflow shape

   o o o o o o o o o o o o o o ...    8192 sources, one layer wider
   |X|X|X|X|X|X|X|X|X|X|X|X|X|        than a single subtree holds
   o o o o o o o o o o o o o o ...
   |X|X|X|X|X|X|X|X|X|X|X|X|X|        4 layers only
   o o o o o o o o o o o o o o ...
```

`bm_fork_join` sweeps two tree shapes. Each tree contains `k_fork_nodes_per_thread` = 4096 nodes per worker, so both shapes share the same node budget.

```
balanced               a complete k-ary tree in heap order, breadth first

     branching 2                 branching 8

          o                                 o
      ,---+---.               ,---,---,---,-+-,---,---,---,
      o       o               o   o   o   o   o   o   o   o
    ,-+-.   ,-+-.             |   |   |   |   |   |   |   |
    o   o   o   o             :   :   :   :   :   :   :   :
   / \ / \ / \ / \
   o o o o o o o o
```

```
unbalanced             UTS: the root branches 16, every other node draws
                       geometric(mean 2 or 8), depth cap 32

              o                    the root has 16 children so a zero
      ,---,---+---,-------,        draw there cannot make a 1-node tree
      |   |   |   |       |
      o   o   o   o       o        nodes below the root may draw zero
          |       |     ,-+-.      and become leaves, which makes the
          o       o     o   o      tree uneven
                  |         |
                  o         o
                  |        ,+.
                  o        o o
                  :
```

### Population rows, and why their own time is not a result

Two rows call `joblet_tree_t::get_stats()` during traversal to observe residency rather than speed: `bm_task_graph_overflow` (whose frontier intentionally exceeds tree capacity) and `bm_fork_join_population` (which observes how `bm_fork_join`'s `aliased` axis fills one subtree). Only one worker samples stats. **Each sample reads every leaf of every subtree and steals cache lines from the other workers.** Read the residency counters from these rows, and read timings from the non-sampling rows they shadow. Neither row asserts that its frontier fits inside the topology's leaf count, because overflow is what they measure.

### Publish groups, and the `batched` axis

When a task finishes, it publishes every successor for which it was the last predecessor. `joblet_tree_t`'s batch add exists to merge those runs (see [batch_add.md](details/batch_add.md)). Both drain loops record one publish group per dispatch that publishes at least one successor, histogrammed per worker and merged after each round. These counters appear on `bm_task_graph`, `bm_fork_join`, `bm_task_graph_overflow`, and their oneTBB queue arms:

| counter | what it says |
|---|---|
| `pub_groups` | how many dispatches published at least one successor |
| `pub_per_group` | publishes over groups, so the mean length of a run |
| `pub_batched_pct` | the share of publishes that arrived in a run of two or more |
| `pub_max_group` | the longest run seen |
| `pub_atomics_cap4_pct` | what a batch add capped at four would cost in atomics, against a loop of single adds |
| `pub_atomics_pct` | the same uncapped |

**The mean number of publishes per dispatch across all nodes is always 1** because every node is published once and dispatched once. `pub_per_group` therefore averages only over dispatches that publish at least one successor. Batching cannot reduce total publishes; it merges multiple publishes emitted by the same dispatch, so the run-length distribution is what matters.

**The last two counters are a model, and the free-entry cache makes that model approximate.** They compute `batches / publishes`. That ratio was exact when both single add and batch add executed two read-modify-writes. With the free-entry cache, a cached single add executes one atomic (plus 1/8 of a refill), while a batch add executes one atomic if cached entries cover it or two if it must reserve. The counters therefore approximate atomic count within about a factor of two. They also ignore amortized hint decoding and the delay caused by holding the first ready successor until the last one is found. The `batched` axis measures the actual time difference.

`bm_task_graph` and `bm_fork_join` both include a `batched` axis: `0` calls single `add` in a loop, and `1` calls batch `add` once per run. **Both columns walk the exact same graph, and `batched` is a template parameter rather than a runtime branch.** `batched:0` runs the standard code path, and rival arms remain unaffected. The oneTBB queue policies have no batch push, so they run at `batched:0` only and compare against joblet's `batched:0` column.

**The two workloads test different trade-offs.** A fork node knows all its children up front, so batch add directly replaces a loop of single adds. A task graph node discovers ready successors only as it decrements each successor's counter, so `batched:1` buffers ready successors and delays the first publish until the loop ends. Compare both benchmarks before you judge the value of batch add.

### The Work Contracts arm

Work Contracts consists of headers plus one translation unit and requires neither TBB nor fmt. It compiles directly into `joblet_bench` and shares the harness, batching, clock, and `worker_team_t`.

Both libraries dispatch work, so the comparison is direct, but their designs differ:

* Work Contracts stores a `std::function<void()>` per contract in a vector inside the group, indexed by contract id. `execute_next_contract` selects a signal, clears it, and invokes that `std::function`.
* `joblet_t` stores **no payload or callable**. It is a single word. `try_remove` returns the `joblet_t*`, and the caller casts and invokes it however the application prefers.

Every joblet dispatch row therefore measures the benchmark's own dispatch choice rather than a library requirement. `bench_joblet_t` inherits from `joblet_t` and stores a function pointer to match Work Contracts closely; `bm_dispatch` measures that indirect call alone. An application with one job type can call it directly at zero dispatch cost, or reuse an existing vtable. Work Contracts cannot avoid `std::function` because the group owns the callable.

`signals_per_subtree` sets the capacity of one Work Contracts tree and must be a valid tree size. A 4096-contract group uses 64, 8, 2, or 1 trees (default 512). The suite sweeps all four sizes because tree depth affects every metric. By contrast, a joblet subtree has a fixed shape: one 64-bit subtree mask over 64 leaves, each with a 64-bit mask over 64 joblets.

**Most tables include a fifth Work Contracts arm named `wc chart`.** `signals_per_subtree` controls tree depth, and a group holds `ceil(capacity / signals_per_subtree)` trees. At fixed capacity 4096, changing `signals_per_subtree` changes depth and tree count together in opposite directions. Work Contracts' published chart uses `signal_set<0>` (a single 64-bit word) over **262144 slots at 25% fill (4096 independent trees)**. That setup gives `select` the best contention behavior -- threads avoid each other's cache lines via hint drift across 4096 trees -- and is the setup readers see in their README. It is also the slowest setup to prove empty. Where a benchmark chooses its own population, `wc chart` uses their capacity, fill, and scattered placement; where the benchmark controls the population, only capacity changes (noted in benchmark comments).

Two details differ on `wc chart`. First, at the contract layer a group allocates contract ids internally, so `schedule`, `execute`, and pair rows get the chart's tree shape without its scattered placement. Second, `bm_wc_scaling_local`'s chart arm keeps their driver's 8192 population fixed instead of 25% fill so it differs from the four sizes beside it in only one variable.

**The harness calibrates the Work Contracts arm against their own driver on every machine.** `bm_wc_scaling_local` at one thread runs their exact workload, and [calibration.md](benchmarks/calibration.md#the-work-contracts-arm-is-calibrated) reports the match on each machine.

**Work Contracts pads its structures to 64 bytes.** On a 128-byte cache-line machine, two adjacent trees share a physical line, causing false sharing that costs tens of percent at high thread counts. **Every Work Contracts table here measures the library as shipped** so the numbers match what users download. [calibration.md](benchmarks/calibration.md#what-their-padding-costs-them) measures the cost of that 64-byte constant on each machine. This is a portability issue fixed by one constant -- the fix joblet uses via `k_false_sharing_size` (`std::hardware_destructive_interference_size` with a 128-byte floor).

### The oneTBB arm

oneTBB v2023.1.0 builds as a CMake subproject and links as a shared library (its default). A static oneTBB build disables interprocedural optimization in its CMake rules, so linking the shared library ensures a fair, fully optimized baseline.

**oneTBB runs as two separate arms because it has no `try_remove`.** Its scheduler owns its worker threads; a thread runs a pending task only as a TBB worker or inside a blocking wait. Add and removal cannot be timed separately the way `bm_add` and `bm_remove_hit` separate them.

* **`bm_tbb_q_*` (the queue arm)** wraps `tbb::concurrent_queue` inside `worker_team_t`, mirroring the joblet benchmarks. Every benchmark in the suite has a queue counterpart. This is also what Work Contracts' `bench_adapter<algorithm::tbb>` measures in its published TBB chart.
* **`bm_tbb_task_*` (the task arm)** uses `task_arena` and `task_group` (work-stealing deques). Every row measures a full round trip and compares against `bm_wc_create_pair` rather than `bm_wc_pair`: a TBB task always allocates and makes a virtual call, with no reusable handle like `work_contract`. Joblet is similar because every add takes a slot and every removal releases it.

The queue arm tests four policies. **Only the first (`shared`) is a standard TBB pattern.** The other three build features on top of `tbb::concurrent_queue`: `per_thread` adds one queue per thread with linear stealing when empty (like Silk); `per_priority` repeats that per priority to match joblet's four priorities; `masked` adds joblet's own root bitmask over the queues. Because TBB has no per-task priority, read `per_priority` and `masked` as the cost of layering priorities onto queues, not as a TBB defect.

**The four policies form a ladder where each rung adds one feature:** `shared` -> `per_thread` adds locality, `per_thread` -> `per_priority` adds strict priority order, and `per_priority` -> `masked` adds a bitmask index over the queues. `masked` isolates a key question about joblet: how much of joblet's advantage comes from the bitset structure itself versus knowing in one load which subtree has work. `masked` keeps the queues and adds only that root mask.

`masked` uses the tree's mask invariant (a set bit may be stale, a cleared bit is never stale) and keeps a per-queue count so pushes do not write a shared root word on every call. Each platform document reports the numbers. **The task arm has no priority row** because oneTBB sets priority per arena across three levels, which would measure three separate thread pools rather than a priority scan.

**The queue arm is also calibrated** against `bench_adapter<algorithm::tbb>` from Work Contracts' `signal_tree_benchmark` (a shared `tbb::concurrent_queue` driven pop-then-push). Because their driver fails to build as shipped (`FetchContent` pulls `boostorg/lockfree` without `<boost/config.hpp>`), the harness extracts that arm standalone with their 65536 signals over 262144 capacity, continuous window, and spin-until-pop loop. [calibration.md](benchmarks/calibration.md#the-onetbb-queue-arm-is-calibrated) reports the agreement.

### TBB's threads outlive its arena

oneTBB worker threads stay alive for the process lifetime, so a TBB benchmark can affect joblet benchmarks that run later in the same process. By default, run TBB rows separately with `--benchmark_filter=bm_tbb`. Each machine checks contamination explicitly by running every joblet benchmark twice: once in a `-compare_tbb` build and once in a plain build.

**Tables that place joblet and oneTBB side by side are the exception** because they must run interleaved in one session. Those merged tables are valid because measured thread contamination is smaller than cross-session drift. See [calibration.md](benchmarks/calibration.md#tbbs-threads-do-not-perturb-the-joblet-rows).
