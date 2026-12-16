# Share one subtree across a small group of threads in one cluster

## What it was for

A thin frontier empties each subtree every few operations and causes frequent root mask writes that every core reads. If 2 to 4 threads within one L2 or CCX L3 share one subtree, the subtree stays non-empty longer and its root bit flips less often. A dynamic variant could split a thread onto its own subtree when full and merge it back when empty. A single shared subtree for the whole pool is ruled out because [all threads on one subtree](../benchmarks/scaling.md#zen-oversubscription) costs 6.68x to 8.30x on Zen+.

## What we measured

`bm_task_graph_alias` tests the static form with 1, 2, and 4 adjacent workers per subtree. That static form sets an upper bound for any dynamic form while threads share a subtree. See the tables for [M1 Max](../benchmarks/topology.md#m1-max-aliasing) and [Zen+](../benchmarks/topology.md#zen-aliasing).

* **M1 loses every shape:** macOS cannot pin threads, so groups span both P-clusters at random. At 8 threads, `stencil` slows 1.74x-1.86x (groups of 2) and 2.65x-2.82x (groups of 4) despite 1.18x and 2.46x fewer root writes. `random` slows 23.1% and 40.0% despite 1.59x and 3.72x fewer root writes. `independent` slows 3.91x to 9.10x from shared cache lines alone.
* **Zen+ gains only at 32 threads on two shapes:** groups stay inside one CCX there. On 2026-10-02 at 32 threads, `random` gained 2.9% and 6.2% (weight 0) and 7.7% and 13.6% (weight 64). `stencil` gained 7.8% and 13.3% (weight 64). At 16 threads, only `random` weight 64 gained (5.9% and 8.6%). `stencil` weight 0 slowed 1.33x and 1.59x, and `independent` slowed 2.3x to 7.8x.
* **Deferred leaf clear is not the cause:** on M1 (2026-09-29), `k_defer_cached_leaf_clear = false` did not help any aliased cell (0.98x to 1.12x).

## Why it lost

* **Shared-line cost exceeds saved root writes:** M1 removes more root writes on `random` than Zen+, yet M1 slows down. On Zen+ at 32 threads, groups of 2 and 4 save 0.170 and 0.343 root writes/node on `random` (3.00ns and 6.05ns) and gain 1.59ns and 3.47ns. At 16 threads, they save 0.121 and 0.248 root writes/node (4.10ns and 8.43ns), yet only gain 0.33ns or lose 1.30ns.
* **The 32-thread gain comes from Zen+ inter-die topology:** with more threads in one CCX, a contended line crosses between dies less often. A scratch `exchange` probe saw 31%-35% cross-die hand-overs at 8 threads versus 11%-14% at 32 threads (~2.2ns-2.8ns per percentage point). `ChangeToX` transitions dropped to 0.49x-0.61x at 32 threads versus 16 threads (0.71x from thread layout alone; we did not measure the rest).
* **A dynamic form lacks a trigger and pays flush cost:** it wins only at full SMT width on high-fanout graphs whose node work hides shared-line contention. The tree has no signal for that condition. Each move changes `m_subtree`, bias, and both free-entry caches, which requires a `flush` and repairs any deferred leaf clear.

## What would bring it back

A machine with large clusters and slow inter-cluster fabric, or a runtime signal that shows shared-line cost below saved root-write cost. The mechanics already fit the tree: subtree `fetch_or` return value as trigger (no new hot-path test in `add`), `try_bulk_steal_from_subtree` to move leaves, and a fallback subtree mask like [steal tiers](../details/steal_order_policies.md).

**Two traps in the scratch probe:** a fence and `rdtsc` around `exchange` made SMT siblings alternate on 48.6% of writes at 32 threads (versus 1%-4% without) and halved write time. Also, 16 threads in SMT pairs saturated the line only on short work (83ns-85ns/write at 400 steps versus 47ns at 1 thread/core).
