# Benchmarks: AMD Zen+ (Threadripper 2950X)

<!-- machine-match: AMD Ryzen Threadripper 2950X -->
<!-- isa-match: v3 -->  <!-- Every table below was measured at x86-64-v3. See benchmark.md. -->
<!-- sentinel: bench/report.py --filter 'bm_tbb_q_graph_dag/queues:(shared|per_thread)/threads:32/shape:(0|1)/weight:0/' --cols shape --metrics traversal_us -->

This document describes the AMD Zen+ test machine and how its hardware affects benchmark results. The measurement tables live in the question documents under [benchmarks/](https://github.com/nfrechette/joblet/tree/main/docs/benchmarks) inside the Zen+ subsections; see [the index at the end](#where-the-tables-are). **Read [benchmark.md](benchmark.md) for the rules on statistics, `~` markers, footnote markers, and arm builds.** The other platform document is [benchmark_m1_max.md](benchmark_m1_max.md).

All numbers were measured on Windows 11 with clang-cl 22.1 using the library's default 128-byte padding floor; see [cache_line_padding.md](details/cache_line_padding.md). **One `bench/regen.py` pass generated this machine's tables:** 83 commands in 180 minutes on 2026-12-10 with no system sleep. Cascade counter tables come from an earlier `-cascade_stats` build, and uProf tables are collected externally (each notes its source). `bm_priority_starved` was removed when starved promotion moved into `pop`.

```sh
git submodule update --init external/work_contract external/buildingcpp_include external/onetbb
python3 make.py -build -bench -compare_wc -compare_tbb -isa v3 -config release -compiler vs2026-clang
bench/regen.py --document docs/benchmark_zen_plus.md --list
```

`-compiler vs2026-clang` is mandatory for this document. MSVC's own frontend rejects Work Contracts (`signal_tree.h` hits C2244 on requires-clause-differentiated member templates). An MSVC build omits every `wc` row silently; `regen.py` catches the missing arm and refuses to run those commands.

**`-isa v3` is also mandatory.** Every table uses x86-64-v3 (POPCNT, BMI1, and BMI2), which this CPU supports in full. A default baseline x86-64 build compiles `std::popcount` to 12 instructions and omits `blsi` and `andn`, slowing add and removal by about 6%. The `isa-match` marker above declares `v3`, and `regen.py` rejects any binary built at another level. See [benchmark.md](benchmark.md) for details.

**No `pdep` or `pext` instruction appears in the v3 build.** Zen+ microcodes both at about 18 cycles, but clang emits neither from generic code, and `joblet_tree.obj` contains zero occurrences. Thus `v3` carries no microcode penalty on Zen+.

## The machine

AMD Ryzen Threadripper 2950X, family 23 model 8 (**Zen+, not Zen 2**). It has 16 physical cores, 32 logical threads (SMT enabled), at 3.5 GHz base clock. The cores form four 4-core CCXs across two dies (two CCXs per die). Scaling therefore crosses four boundaries: L3 cache at 4 threads, one die at 8 threads, both dies at 16 threads, and SMT siblings above 16 threads.

| level | size | shared by |
| --- | --- | --- |
| L1d | 32 KB | one core (its 2 SMT threads) |
| L1i | 64 KB | one core |
| L2 | 512 KB | one core |
| L3 | 8 MB | one CCX (4 cores) |

**The cache line size is 64 bytes**, and the toolchain sets `std::hardware_destructive_interference_size` to 64 bytes. Joblet enforces a 128-byte floor, so `k_false_sharing_size` is **128 bytes** here (versus 256 bytes on the M1). Two consequences follow:

* `bench_joblet_t` is 128 bytes here versus 256 bytes on the M1. Both keep one joblet per false-sharing granule, so migrating rows stay comparable in kind.
* `compact_joblet_t` is 16 bytes on both machines. It packs **4 per cache line** here (8 per 128-byte granule) versus 16 per granule on the M1, so cross-core transfer amortization is weaker here.

**Threads are pinned, filling physical cores before SMT siblings.** Windows provides `SetThreadAffinityMask`, so `pin_bench_thread` assigns worker *i* using an order built from `GetLogicalProcessorInformationEx` that visits every physical core once before any second SMT thread. Therefore 4 threads fill one CCX, 8 threads fill one die, 16 threads occupy all physical cores with no SMT, and threads 17 to 32 add SMT siblings. Hard pinning lowers run-to-run variance compared to macOS QoS bias, so curve steps align directly with hardware boundaries. `wc_ref` uses the same pin order (see [benchmark.md](benchmark.md#the-work-contracts-arm)).

**Sweeps run up to 32 threads and enter SMT.** The harness registers counts from 1 to `hardware_concurrency()`, and tables sample **1, 2, 4, 8, 16, 24, 32** (every hardware boundary plus two SMT points). Above 16, thread count exceeds physical core count.

**Clock cost.** `steady_clock` uses QPC with a **100ns tick** and costs about **25ns** to read (versus 41.67ns tick and 15.7ns read on the M1). Batching in `latency_histogram_t` is therefore essential: a batch of `k_latency_batch_size` = 64 operations takes roughly 2us at weight 0 (~20 ticks). Latency percentiles are over batches, and tail resolution is coarser than on the M1.

**Key hardware differences from the M1:**

* **SMT is active above 16 threads**, so logical thread count differs from physical core count.
* **Four CCXs with private L3 caches connect over Infinity Fabric.** Shared writes crossing CCXs pay a sharper step than crossing the M1's two clusters. Hard pinning keeps those steps deterministic.
* **The cache line is 64 bytes**, matching Work Contracts' `alignas(64)` assumption (though the destructive interference granule is still 128 bytes; see [What their padding costs them](benchmarks/calibration.md#zen-their-padding)).

**No regenerated Zen+ table includes hardware counter columns.** `-counters` depends on Apple's private `kperf` and `kperfdata` frameworks, and `make.py` rejects `-counters` off Apple Silicon.

**AMD uProf provides external PMU counters on this machine.** uProf counts per physical core, which maps 1:1 to workers up to 16 threads under `pin_bench_thread`. Because uProf cannot bracket a timed region like `kpc_get_thread_counters`, each table point runs in its own process and documents its uProf recipe instead of a `bench/report.py` command. uProf settled [the priority grouping](benchmarks/priorities.md#zen-under-load) (see [cache_line_padding.md](details/cache_line_padding.md#zen-single-thread-measurement-and-retire-stalls)) and explained [the `stencil` gap](benchmarks/task_graph.md#zen-counters). All other counter-backed claims come from the M1.

## What this machine does to a number

**Reported cells are steadier than individual rounds**, which the `~` marker highlights. **Every regenerated table comes from one pass at x86-64-v3.** In a 75-command, 150-minute pass with no sleep, `bench/regen.py` spread each table's three rounds across the whole pass. **The pass encountered both machine states described below:** the sentinel read the fast state before rounds 1, 2, and 3 (per-thread queue `stencil` at 640.8us to 656.5us, shared queue at 12.9ms to 14.2ms) and the slow state after round 3 (9600us and 628.6ms to 679.0ms). Queue cells that hit the slow state display the wide range. Only the cascade counter tables and uProf tables sit outside the pass.

**At 32 threads, Zen+ exhibits two machine states that hit queue arms hard.** In the fast state, the shared queue's `independent` task graph takes ~13ms and the per-thread queue's `stencil` takes ~640us. In the slow state, they take 340ms to 830ms and 2.6ms to 14ms, and the per-thread queue's `all_to_all` and `random` slow down by 4x to 10x. Joblet cells, per-thread queue `independent`, and all 16-thread cells stay unchanged. The same binaries switched between both states twice in one evening (30-to-80-minute windows), ruling out code layout. **The state belongs to the OS/machine, but the collapse belongs to the arm.** In the slow state, 65% of the shared queue's cycles go to `NtDelayExecution` inside `SwitchToThread` (TBB's backoff while a pop waits on a push), versus 7% in benchmark code. Joblet's timed loop executes no system calls. No background process exceeded 0.2 of a core.

**This bimodal behavior is why `regen.py` spreads rounds across the whole pass and runs a sentinel.** The sentinel (declared in the `sentinel` marker at the top of this file) runs before each round and after the final round. Queue cells that hit both states report both ends (`13542~[612934]`). Treat a narrow 32-thread queue cell as a single-state reading rather than proof of stability. **The slow state does the same work with less CPU time.** Sampling on 2026-10-15 measured 1223 vs 1440 cycles per yield and 6.96e8 vs 6.21e8 queue cycles per traversal in slow vs fast windows, but 7.64e6 vs 1.24e5 yields per traversal -- workers spend most wall time off-CPU. **Ruled out:** per-process CPU time, interrupt/DPC time, power plan, 0.5ms timer resolution, 1ms preemption at 16 threads, Defender trace session, free memory, and parent process affinity/priority. **The root cause remains unknown** and requires a Windows context-switch trace during a slow window.

**This document records current machine behavior, not historical regressions.** All figures below come from the same pass as the tables.

**Rival arms serve as stability references.** Because Work Contracts and oneTBB code stays unchanged across commits, repeated rival cells across commands agree within roughly the `~` threshold, validating joblet comparisons beside them.

**Code placement shifts timings by up to 4.3% on Zen+.** In a small pinned single-core benchmark over the public API, building the same source at four function alignments shifted drain times by **up to 4.3%** and add runs by 0.4% to 0.8%. That same binary drifted **7% between two sessions an hour apart**, while staying within ~1% inside one session. **Compare two code changes using a median across several alignments**, interleaved inside one session. These figures come from a standalone probe outside `bench/regen.py`.

**At 32 threads, binary layout can halve or double a task graph floor via the shared L1 prefetcher.** Adding one untaken check before `spin`'s loop doubled the per-thread queue's 32-thread `independent` traversal (92us to 185us), and byte-identical traversal code measured both ways when code elsewhere moved. Two conditions are required: two SMT workers on one core, and a remote cache line under the successor counter's `lock dec`. Removing either eliminates the 2x split. In slow builds, the L1 hardware prefetcher brings half as many remote lines. **The reset pass now initializes each node on the thread that seeds its column**, so `independent` decrements local lines and avoids this effect. Other shapes keep remote decrements as part of their workload and did not trigger it. Evidence from scratch builds (2026-09-30 to 2026-10-15):

* **Traversal machine code is not the trigger.** Byte-identical traversal code ran fast in one build and slow with `-falign-functions=64` or a 0-to-512-byte environment shift (which moves early heap addresses).
* **`lock dec` holds the extra time.** EBP sampling puts 24% of traversal cycles on `lock dec` in the slow build (CPI 3.78) vs 8% in the fast build (CPI 1.94). Miss count is unchanged; miss latency rises.
* **Both conditions are required.** Resetting each counter on its chain's thread made both builds match at 32 threads (73us to 79us vs 72us to 77us). Packing 16 threads two-per-core onto 8 cores reproduced the 2x split at 16 threads (253us to 258us vs 110us to 119us).
* **L1 hardware prefetching drops.** At 32 threads, hardware prefetch supplies 32% to 43% of L1 fills in the slow build vs 54% to 55% in the fast build (L2 prefetch requests stay flat). At 16 threads on 16 cores, both builds match at 70% to 73%. Because SMT thread interleaving controls prefetch timing, an unrelated edit can flip it.
* **Alignment also affects 16 threads.** `-falign-functions=64` also moved joblet's 16-thread row where no SMT sharing occurs.

**`regen.py` includes no automated guard for layout-induced shifts.**

**`bm_remove_miss` and `bm_dispatch` are the two control rows.** `bm_remove_miss` is the only joblet path with no read-modify-write and reads **2.88ns**. `bm_dispatch` is a bare indirect call at **1.42ns** with no tree access. Neither repeats across multiple commands in one pass, so they act as cross-session controls.

Rows that appear in multiple commands provide an internal reproducibility check across the pass:

| repeated across separate interleaved runs | spread |
|---|---|
| `bm_remove_hit`, all four priorities, in four commands | <= 0.5% |
| `bm_add`, all four priorities, in two or three commands | <= 0.6% |
| `bm_drain_full_subtree`, weight 0, in two commands | 0.3%, 10.30 and 10.33 |
| `bm_task_graph` against `bm_task_graph_write_probe`'s zero write column, six cells | <= 4.1% |
| `bm_scaling_local` at one thread, all four priorities, in four to six commands | <= 0.6%, and 8.2% on the one cell one command flagged |

The fourth row compares two distinct benchmarks (`bm_task_graph_write_probe` adds one load per dispatch), so 4.1% bounds both repeat spread and probe overhead. **Single-threaded cost rows are highly repeatable:** `bm_remove_hit` reads 9.67ns at realtime across all four commands and 9.86ns at normal; `bm_add` stays within 8.79ns to 8.84ns with no flag.

**The last row holds the pass's one loose single-threaded cell (on `normal`).** One-thread `bm_scaling_local` read 14.71~[15.92] at normal in one command and 15.87 elsewhere, while `realtime` held 15.56 to 15.64, `high` 15.47 to 15.57, and `low` 15.84 to 15.87. Earlier sittings saw the loose cell on `high` or `realtime`. Because the loose cell moves between priorities across sittings, it is noise rather than a priority effect; see [One priority at a time, under load](benchmarks/priorities.md#zen-under-load).

**Graph rows have the widest repeat spread.** Both the shape tables and the `batched` tables measure `batched:0` on identical graphs (and likewise for fork-join):

| repeated across separate interleaved runs | spread |
|---|---|
| `bm_task_graph`, 9 of its 12 cells | <= 4.5% |
| `bm_task_graph`, three flagged cells | 7.4% to 18.2% |
| `bm_fork_join` at one thread, all four cells | <= 1.4% |
| `bm_fork_join` at 16 and 32 threads, eight cells | <= 25.9% |

**Fork-join repeatability tightens at lower thread counts:** 25.9% at 16 and 32 threads versus 1.4% at 1 thread. **`bm_task_graph` agrees within 4.5% on 9 of 12 cells**; the three looser cells (`independent` at 1 and 16 threads, `all_to_all` at 1 thread) all carry the `~` flag.

**Summary of round spreads across timing metrics in this pass** (cells measured by two commands count twice):

| arm | rounds disagreed by | read |
|---|---|---|
| joblet `bm_add`, `bm_add_evict`, `bm_add_spill`, `bm_remove_drains_spill` | **not flagged once** | the digits |
| joblet `bm_remove_miss`, `bm_remove_steal`, `bm_dispatch`, `bm_drain_full_subtree` | **not flagged once** | the digits |
| joblet `bm_add_remove_pair`, `bm_add_borrow`, `bm_add_occupancy` | **not flagged once** | the digits |
| joblet `bm_scaling_latency`, `bm_priority_mix`, `bm_scaling_aliased` | **not flagged once** | the digits |
| Work Contracts `bm_wc_set`, `bm_wc_select_hit`, `bm_wc_execute_hit`, `bm_wc_schedule`, `bm_wc_scaling_local`, `bm_wc_signal_chart` | **not flagged once** | the digits |
| joblet `bm_add_batch`, one cell of nine | 5.5% | the digits |
| joblet `bm_remove_hit`, one cell of sixteen | 30.8% | the digits, see below |
| Work Contracts `bm_wc_create_pair`, one cell of ten | 7.1% | the digits |
| oneTBB `bm_tbb_q_push`, nine cells of ten | up to 18.6% | the magnitude |
| oneTBB `bm_tbb_q_pop_hit`, four cells of twenty | up to 15.8% | the digits |
| joblet `bm_scaling_local`, one cell at one thread and `thread_cv` at higher threads | 8.2% at one thread | the digits |
| joblet `bm_scaling_burst`, four cells of sixteen | up to 19.7% | the digits |
| joblet `bm_task_graph`, `bm_task_graph_overflow` and `bm_fork_join` | flagged on multi-round spread | the magnitude |
| oneTBB queue arms on the graph, fork join, chain and burst rows | collapsed at 32 threads | the magnitude |

**Most single-threaded joblet rows have zero flags.** Note that `bm_add_remove_pair` still shifts across runs of one binary: its empty cell reads 23.97ns in this pass and has ranged from 20.85ns to 24.85ns, so read it as a magnitude.

**`bm_remove_hit` has one flagged cell (30.8% spread), but the reported best-of value is solid.** Across all four commands, its best-of value repeats within 0.5%; only one interfered round landed high.

**Ignore `thread_cv` below about 0.02.** Relative spreads reach 19000% when both rounds sit near zero (both evenly balanced). Read `thread_cv` only where it is large -- notably the 24-thread column and steal rows.

**The 24-thread column is the noisiest sweep point.** `thread_cv` reaches 0.081 to 0.91 at 24 threads versus 0.003 to 0.080 at 32 threads (except `masked` at one joblet per thread). At 24 threads on 16 physical cores, 8 cores run two SMT siblings while 8 cores run one thread alone. That asymmetry is a real hardware property, which is why 24 threads stays in the sweep.

### When the round barrier parks here, and what it costs a 32 thread cell

**At 32 threads, the main thread preempts a spinning worker before any worker parks, delaying that worker's start.** On 2026-10-16, scratch probes on `run`, `worker_main`, `signal_done`, and `report_barrier_parks` measured previous-round finish spread, main-thread wakeup, main-thread work, and first/last worker barrier exit times (means over rounds, split into non-parking vs parking rounds). One short pass (`--benchmark_min_time=0.1`) ran `bm_task_graph`, `bm_fork_join`, and `bm_scaling_steal` (which uses consumers + 1 workers), plus a second process for 16 and 32 threads. Treat these unalternated single-process numbers as magnitudes:

* **At 16 threads (one per physical core), parks are rare.** `bm_task_graph` parked on 0.00% and 0.28% of rounds; `bm_fork_join` on 1.4% and 1.5%. The main thread woke in 11.0us to 13.5us, and the last worker exited 1.2us to 4.3us after release.
* **At 32 workers (all logical processors pinned), parks are frequent and vary across processes:** `bm_task_graph` 13.0% and 21.8%, `bm_fork_join` 45.9% and 52.7%, `bm_scaling_steal` at 31 consumers 6.2% and 12.0%, and at 30 consumers 4.1% and 41.2%.
* **On non-parking rounds at 32 threads, the main thread wakes fast (6.2us to 10.7us) by displacing a worker.** The last worker leaves the barrier 9.9us and 14.1us after release in `bm_task_graph`, 59.2us and 64.5us in `bm_fork_join`, and 9.4us and 9.7us in `bm_scaling_steal` at 31 consumers (vs 1.2us to 4.3us at 16 threads). Freeing logical processors lowers this delay to 4.1us and 8.5us at 30 consumers and 2.0us and 3.4us at 29. Because that delay falls inside the timed window, it is significant against a ~60us 32-thread `independent` traversal.
* **Parking rounds exceed the 250us spin budget.** In `bm_task_graph`, spread plus wakeup reaches 317us and 356us (wakeup 189us and 205us), so main-thread wakeup drives the park. In `bm_fork_join`, finish spread alone reaches 567us and 1102us (wakeup ~100us), so uneven worker completion drives the park. On parking rounds, the last worker exits 134us to 933us after release.

**Late worker starts add a fixed bias at 32 threads rather than causing process-to-process spread.** On 2026-10-17, a scratch probe recorded round time `T` and last-worker release delay `L` for `bm_task_graph` and `bm_tbb_q_graph_dag` (four shapes, weight 0, five processes). At 32 threads, joblet's `independent` best `T` spanned 62.0us to 66.7us (1.08x) and best `T - L` spanned 56.6us to 60.6us (1.07x); the queue spanned 1.19x and 1.20x. Subtracting `L` left process spread unchanged. Other shapes stayed within 1.02x to 1.04x either way.

**The delay `L` appears on every round, including the best round.** At the best round, `L` is 6.0us for joblet `independent` and 5.8us for the queue (~10% of the traversal), and 8.0us to 16.5us on the other shapes at 32 threads. Within one process, `T` correlates with `L` at 0.74 on joblet `independent` and 0.08 to 0.59 on the other seven 32-thread rows. At 16 threads, `L` is only 0.7us to 1.3us.

**Both machines park when spread plus wakeup exceeds the spin budget, but differ in cause.** On [the M1](benchmark_m1_max.md#why-the-round-barrier-parks-here-and-what-a-park-costs), the main thread wakes slowly on the efficiency cluster. On Zen+, the main thread wakes quickly on most rounds by preempting a spinning worker's logical processor. [A longer spin budget](graveyard/round_barrier_m1_parking.md#raise-the-spin-budget-to-1ms) fixes neither cost here.

### An atomic read-modify-write costs about 6.5ns here, and it explains most of this document

**Work Contracts' `bm_wc_set` row measures atomic cost directly.** Its four tree sizes perform 1, 2, 3, and 4 atomics per publish, and runtime scales linearly with atomic count:

| atomics on a `set` | 1 | 2 | 3 | 4 |
|---|---|---|---|---|
| `bm_wc_set`, ns | 7.23 | 13.43 | 19.53 | 26.56 |
| cost of the one added | | +6.20 | +6.10 | +7.03 |

A least-squares fit gives a slope of **6.41ns**, so **an uncontended `lock`ed read-modify-write costs about 6.5ns on Zen+**, dominating publish cost. The same fit on the M1 gives ~1.8ns and is less linear. This difference explains most cross-machine gaps between the two platform documents.

**Across passes, this slope sits between 6.32ns and 6.58ns.** In this pass, the four unflagged `bm_wc_set` cells read 1.8% to 6.0% lower than in the previous pass on unchanged rival code. **Treat the slope as ~6.5ns**, not exact to 0.2ns.

**The M1's 1.8ns figure is amortized, not a universal price.** Direct M1 measurements show [2.20ns to distinct addresses and 6.89ns to the same word](benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough) (a 3.1x gap). Because `bm_wc_set` writes distinct addresses, 1.8ns sits ~20% below the 2.20ns low end. Zen+ is therefore ~3x slower than the M1 on spread-out atomics, but nearly equal when repeatedly writing one hot word.

Two independent checks match the ~6.5ns slope; a third check no longer applies:

* **Joblet `add` (8.79ns to 8.84ns).** With the free-entry cache, `add` performs one atomic (~6.41ns), leaving ~2.4ns for scanning the cached mask, storing into `m_joblets`, and amortized refill. This is a coarse magnitude check.
* **Work Contracts `execute_hit` vs `select_hit`.** `execute_hit` sits **16ns to 21ns above** `select_hit` at every size (20.1, 20.5, 16.0, 16.0, and 21.2ns on `chart`), matching roughly three extra atomics for the contract state machine (claim, run, release). All ten cells are unflagged on unchanged rival code, making this the strongest cross-check.
* **Joblet add-remove pair (withdrawn).** An empty tree now costs **8.54ns more** than a populated tree (1.33 atomics at 6.41ns) because the deferred leaf clear removed most of the old cascade (see [the pair rows](benchmarks/one_operation.md#zen-caller-pays)). The remaining difference is too small to fit an atomic price.

Because atomics cost ~6.5ns here, the arm with fewer atomics usually wins, and Work Contracts' tree-depth penalties are steeper than on the M1. **Joblet now executes very few atomics:** one read-modify-write on a cached publish, and minimal cascade on a drained round trip.

## Where the tables are

**This document describes the Zen+ hardware; all measurement tables live in [benchmarks/](https://github.com/nfrechette/joblet/tree/main/docs/benchmarks)**, grouped by question. See the index table in [benchmark.md](benchmark.md) for the full list of question documents.
