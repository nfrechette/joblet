# Zen+ pre-cache AMD uProf counters for the task graph

This record archives the pre-free-entry-cache AMD uProf counter tables moved out of [task_graph.md](../benchmarks/task_graph.md#zen-counters). The free-entry cache removed two locked operations per round trip and closed the 1-thread `stencil` gap that these tables diagnosed.

`-counters` does not build on Zen+, so these tables use AMD uProf in count mode outside the suite. uProf reads the PMU per core, and both arms pin one worker per physical core, so each core maps to one worker. Because uProf cannot bracket a single benchmark region, **each benchmark point runs in its own process**. The `ns a node` row reports the mean across all traversals in the process, not `best_ns_per_op`.

At 16 threads, `stencil`, weight 0, per node, summed over the 16 busy cores:

| | joblet | tbb queue, per_thread |
| --- | ---: | ---: |
| ns a node | 45.13 | 22.23 |
| cycles | 2702 | 1402 |
| instructions | 603.5 | 378.3 |
| IPC | 0.223 | 0.270 |
| retire token stall | 1945 | 94.4 |
| retire stall, share of cycles | 71.3% | 6.6% |
| L1D load miss | 1.056 | 1.616 |
| L1D store miss | 1.009 | 1.741 |
| S to X upgrade (`ChangeToX`) | 1.223 | 2.401 |
| fill from another core, this CCX | 3.585 | 4.535 |
| fill from a remote CCX | 1.269 | 1.172 |

**The entire gap came from a dispatch stall on retire-queue tokens, not from data supply.** joblet used 1300 more cycles per node and stalled 1851 more cycles. On every memory counter, joblet scored better, with fewer L1D misses and fewer fills from neighbor cores. **`ChangeToX` counts writes to a cache line held in Shared state** (the M1 has no equivalent counter), and joblet issued half as many as the queue.

`random` at 16 threads serves as the control:

| | joblet | tbb queue, per_thread |
| --- | ---: | ---: |
| ns a node | 71.28 | 87.14 |
| cycles | 4168 | 5056 |
| instructions | 797.4 | 608.0 |
| retire token stall | 2396 (57.8%) | 390.7 (7.8%) |
| L1D load miss | 1.405 | 4.116 |
| S to X upgrade | 1.428 | 5.432 |
| fill from another core, this CCX | 7.361 | 17.55 |

**joblet has a higher retire stall on `random`, the shape it wins.** The queue changes between the two shapes: its load misses rise from 1.616 to 4.116 per node, and its neighbor-core fills rise from 4.535 to 17.55. **`stencil` is the shape where the queue pays almost no memory cost**, which exposes the fixed tax that joblet pays on every shape.

At 1 thread, with no contention:

| | joblet `stencil` | queue `stencil` | joblet `random` | queue `random` |
| --- | ---: | ---: | ---: | ---: |
| ns a node | 61.75 | 44.35 | 64.54 | 62.02 |
| cycles | 222.1 | 164.2 | 235.9 | 222.8 |
| instructions | 340.5 | 204.8 | 347.3 | 214.6 |
| retire token stall | 114.4 (51.2%) | 2.9 (1.8%) | 79.0 (31.9%) | 2.0 (0.8%) |
| S to X upgrade | 0.0004 | 0.0002 | 0.0005 | 0.0003 |
| fill from a remote CCX | 0.0008 | 0.0008 | 0.0001 | 0.0009 |

The write probe, per node, `stencil`:

| writes a dispatch | 0 | 1 | 2 | 4 | a write |
| --- | ---: | ---: | ---: | ---: | ---: |
| **one thread** | | | | | |
| cycles | 224.1 | 244.8 | 266.0 | 308.0 | +21.0 |
| retire token stall | 111.9 | 136.0 | 157.8 | 198.1 | +21.5 |
| instructions | 342.6 | 341.2 | 343.1 | 344.6 | +0.5 |
| **sixteen threads** | | | | | |
| cycles | 2742 | 3660 | 3968 | 5454 | +678 |
| retire token stall | 1962 | 2947 | 3288 | 4696 | +683 |
| S to X upgrade | 1.200 | 1.399 | 1.406 | 1.542 | +0.086 |
| fill from another core, this CCX | 3.591 | 4.983 | 5.256 | 6.640 | +0.762 |
| fill from a remote CCX | 1.262 | 1.351 | 1.372 | 1.611 | +0.087 |

**Every cycle that a shared-line write costs appears as a retire token stall at both thread counts.** Uncontended, it costs 21 cycles for the `lock` prefix. Contended across 16 cores, it costs 678 cycles of team time for less than one cache-line transfer. This explains the M1 signature of higher cycle count without extra cache misses.

**The stall counter detects the cost but does not price it directly.** A retire token stall requires a long-latency instruction at the head of the retire queue and enough instructions behind it to fill the queue. joblet retired 340.5 instructions per node at 1 thread against 204.8 for the queue, so its front end ran further ahead. **At 1 thread, joblet used 57.9 more cycles per node, about 2.6 extra locked operations at 22 cycles each.** At 16 threads, its 22.9ns excess per node equaled about 1.4 contended shared-line writes. The free-entry cache removed one atomic from each add and one from each removal, which turned the 1-thread `stencil` deficit of +16.31ns into a lead.

**These tables cannot use a `bench/report.py` command.** Run one benchmark point per process with these commands:

```sh
AMDuProfPcm -r                                              # MSRs stay latched after a killed session
AMDuProfPcm -i <set>.conf -a --per-core -C -d 12 -O <dir>   # start this first, workload beside it
./build/bin/joblet_bench \
    '--benchmark_filter=bm_task_graph/threads:16/shape:1/weight:0/batched:0/manual_time$' \
    --benchmark_min_time=4
```

Each set holds six user-mode events: `PMCx076` (cycles not in halt), `PMCx0C0` (retired instructions), `PMCx041` masks 01 and 02 (L1D load and store misses), `PMCx0C3` (mispredicted branches), `PMCx029` mask 04 (read-modify-write operations), `PMCx0AF` mask 40 (retire token stall), `PMCx0AE` masks 02 and 04 (load and store queue stalls), `PMCx060` mask 08 (`ChangeToX`), and `PMCx043` masks 01, 02, and 10 (fills from local L2, another core in the same CCX, and a remote CCX). **`PMCx025` (retired lock instructions) always reads zero on this CPU and must not be used.** **`PMCx029` mask 04 counts `lock or` and `lock xadd` but not `lock cmpxchg`**, so it is a lower bound. **Compute per-node values from the full window node count**: Google Benchmark runs 1, 10, 100, and 1000 iterations before its timed run, so the window holds `N + 1111` traversals of 32769 nodes.
