# M1 Max task graph chase loss at five to seven threads

This record archives the closed investigation of the M1 Max 5-to-7-thread task graph pointer-chase gap, moved out of [benchmark_m1_max.md](../benchmark_m1_max.md#the-task-graph-chase-loss-at-five-to-seven-threads).

**At 1 and 8 threads, joblet and the per-thread queue match.** On `bm_task_graph_payload` versus `bm_tbb_q_graph_dag_payload` (`independent`, short job, best of three rounds) at 8 threads: the 4MB chase reads 11.17ns per node against 11.03ns (1.3% behind, down from 29% on the old reset); the 256MB chase reads 8.29~[9.38] against 8.00~[10.16] (within the queue's range); the 64KB chase puts joblet ahead at 11.99ns against 13.12~[15.37]. At 1 thread, both arms match within 1.0% on the two larger chases. See [the payload table in calibration.md](../benchmarks/calibration.md#m1-max-payload).

**The old reset caused most of the earlier 8-thread gap.** It placed 7 of every 8 successor counters in the cache of a thread that never decremented them, so each decrement hit a remote cache line -- the same mechanism that shifted a 32-thread Zen+ row by 2x (see [benchmark_zen_plus.md](../benchmark_zen_plus.md#what-this-machine-does-to-a-number)). Both arms ran that reset, and remote lines hurt joblet more than the queue.

**A per-worker walk did not remove the gap at 5 to 7 threads.** On 2026-11-24, a scratch build of `75050f6` (with per-worker payload cursors and the stream payload fix) tested 1 and 5 to 8 threads in two back-to-back sittings (16:16 and 16:20, five interleaved rounds each). Short job, best round, joblet relative to the queue (sitting 1 / sitting 2, `~` where arm rounds overlap):

| payload | 1 | 5 | 6 | 7 | 8 |
|---|---:|---:|---:|---:|---:|
| `reg` | -2.2% / -2.3% | -3.2% / -3.0% | -4.3%~ / -4.2%~ | -3.3% / -3.0% | -3.6% / -3.4% |
| `chase_64k` | -9.5% / -8.7% | -6.2% / -5.6% | +5.8%~ / -8.8%~ | -4.3% / -3.6% | -9.4%~ / -9.3%~ |
| `chase_4m` | +1.1% / -0.7% | **+15.9% / +15.4%** | +14.7%~ / -2.5%~ | **+24.3% / +25.6%** | -0.8%~ / -2.1%~ |
| `chase_256m` | +1.6%~ / +1.3% | **+22.6% / +17.6%** | +31.7% / +16.3%~ | **+35.8% / +30.8%** | -4.4%~ / -8.4%~ |

*Not regenerable from this tree: the scratch build registered 5 to 7 threads, which adds 60 points per arm and stays out of `calibration.md`.*

**On both larger chases at 5 and 7 threads, every joblet round was slower than every queue round in both sittings.** At 6 threads, rounds overlapped except on the 256MB chase in sitting 1. Joblet stayed ahead on `reg` and `chase_64k` at every count except one overlapping range at 6 threads.

**The shared walk did not cause this on the M1; its removal made the gap larger.** On 2026-10-12 with a shared walk, 7 threads read +11.9% / +10.9% on 4MB and +30.4% / +24.7% on 256MB, while 5 threads overlapped. Although different days and binaries do not compare directly, the sign and affected thread counts match.

**Both arms slow down at 5 and 7 threads compared to 6 on every payload.** On `reg`, joblet reads 15.93ns at 6 threads and 21.06ns at 7; the queue reads 16.64ns and 21.78ns. Column imbalance on a 128-column graph is only 4% (18 vs 19 columns), not 33%. Because the M1 has two 4-core P clusters and no thread pin, 5 to 7 threads split unevenly across the two clusters, unlike 1 or 8 threads. Both arms pay that cluster-split penalty.

**On the old reset, the gap reached 20% to 30% per node under four conditions:** 5 to 8 threads (on 4MB, +1%, +7%, +1%, +2% at 1 to 4 threads vs **+14%, +21%, +27%, +27%** at 5 to 8; on 256MB, +26% to +35% from 5 threads), the task graph workload (the steady-state loop kept joblet ahead at all thread counts), short jobs (1us jobs were level), and misses that leave L1 (joblet stayed 4% to 11% ahead on 64KB).

**Eight hypotheses were tested and ruled out on the old reset and shared walk:**

* **Steals.** Both arms steal once per 300 to 500 nodes (joblet less often), and bulk steals never fire. Steals would need to cost ~6us each to explain the gap.
* **Root mask writes.** Cascade counters show one root write per 60 to 200 nodes, and `chase_64k` (where joblet wins) writes the root at the same rate.
* **Store-driven cache transfers.** `L1D_CACHE_MISS_ST_NONSPEC` is lower for joblet than for the queue at every thread count and payload.
* **The tree's read-only cache line** (offset 0x500). Copying `m_subtrees`, `m_leaf_nodes`, and `m_joblets` onto the thread context shifted time by only -0.5ns and -0.1ns, and the profiler moved the same stall onto the context load.
* **Fabric contention.** A probe core that timed an L1 load, L2 chase, `ldaddl`, `ldclra`, `ldaddal`, `ldar`, and `ldapr` while 0 to 7 other cores ran `chase_4m` varied by at most 5%. A single-miss pointer chase loads the fabric lightly, and `stream_64m` (which saturates bandwidth) leaves both arms level.
* **Ordered atomics that block cross-job overlap.** An 18-hop chase alone takes 21ns per job versus ~103ns serialized (five jobs in flight). Adding the decrement, publish, and reservation adds 5.7ns to 8.4ns without loss of overlap.
* **Idle-loop effects.** `miss_pct` swings from 3% to 77% between runs, but the best traversal time does not track it.
* **Benchmark setup.** Both arms reset nodes and seed sources identically.

**Unexplained observation on the old reset.** Hardware counters show 1.1 to 3.6 more L1 load misses per node for joblet than for the queue on `chase_4m` at 4+ threads (versus 0.15 at 1 thread and 0 on `reg`). CPU Profiler attributes ~165 cycles per node at 4 threads and 208 at 8 threads to the first loads of joblet's drain, versus 184 and 167 at the start of the queue's pop. Joblet's post-job stall grows across the cluster boundary while the queue's does not. **Because samples land on whichever load executes first after the job rather than the true line** (shown by the context-copy test), the profiler cannot identify the specific line.

**The 5-to-7-thread gap does not appear on Zen+.** On 2026-10-15, a scratch build ran `independent` (short job, five interleaved rounds, best round, joblet relative to the per-thread queue, `~` where rounds overlap) at 1, 4 to 8, 12, 16, 24, and 32 threads. On Zen+, thread pins fill one 4-core CCX before the next, so 5, 6, and 7 threads split two CCXs as 4+1, 4+2, and 4+3:

| payload | 1 | 4 | 5 | 6 | 7 | 8 | 12 | 16 | 24 | 32 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `reg` | -0.7%~ | -0.9% | -6.0% | -9.3% | -5.2% | -1.2% | -12.0% | -0.1%~ | -14.7% | -0.5%~ |
| `chase_64k` | 0.0%~ | -0.0%~ | -1.4%~ | -2.6%~ | -1.3%~ | -0.2%~ | -1.9%~ | +0.2%~ | +7.1% | +0.4%~ |
| `chase_4m` | +1.2%~ | +0.9% | +0.9% | +0.8% | +0.5% | +0.9% | +7.4% | +17.3% | -0.9%~ | +17.5% |
| `chase_256m` | +0.2%~ | +21.3%~ | +7.6%~ | -0.2%~ | -1.2%~ | +7.9%~ | +4.5% | +4.7% | -8.2% | +1.7%~ |

That Zen+ table used the old shared payload walk (`t_payload_cursor` starting at 0, which caused SMT siblings to chase the same segment). With `seed_payload_cursor`, the 2026-11-19 `regen.py` Zen+ pass measured 32-thread `chase_4m` at 9.22ns for joblet against 9.30ns for the queue (down from 10.91~[11.62] against 9.43); see [calibration.md](../benchmarks/calibration.md#zen-payload). Even on the old walk, Zen+ showed no loss at 5 to 7 threads.

**This investigation is closed.** To identify the exact cache line requires per-load data address and latency samples, which neither M1 (`kperf` / Xcode Instruments) nor this Zen+ host (no AMD IBS) supports. Both arms match at 1 and 8 threads, Zen+ does not reproduce the 5-to-7-thread gap, and no further experiment is available on these machines.
