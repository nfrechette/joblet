# Rejected Steal Policies: Zero Mask, Miss Count, Long Wait, and Default Tiers

## Purpose

Silk argues that work with data in one core's cache should not move to another core early, because the thief suffers cache misses. Masked `try_remove` lets a caller restrict steals with a steal mask. `bench/sources/bench_steal_policy.h` implements five policies alongside topology tiers. We measured all of them on Zen+ against the default walk on task graphs, fork-join, and fairness rows (with and without memory buffers). Tiers after 250ns is the policy the suite keeps; see [steal_order_policies.md](../details/steal_order_policies.md).

## Steal Mask of 0

A worker drains only its own subtree and never steals.

* **Without memory buffers, it wins two shapes for non-locality reasons:** -55% on `all_to_all` (a serial win on a shape that does not scale; see [task_graph.md](../benchmarks/steal_policy.md#zen-task-graph-steal-mask)) and -24% on `independent` at 32 threads (46.70us vs 61.20us). It slows `stencil` by 2.7x, `random` by 1.2x to 1.8x, and fork-join by 2.2x to 5.9x.
* **With memory buffers, it loses at every size:** `independent` slows by +0.8% to +97.0%, `stencil` by 2.1x to 11x, and fork-join by 1.9x to 4.2x. Idle workers cannot help stragglers, so each traversal waits for the slowest thread (unmeasured).

## Miss Count Before the Next Tier

A widen after 16 misses slows `stencil` by 15% to 37% and `random` by 8% to 22%, and 256 misses costs more. A jump to all subtrees after 16 misses slows fork-join by up to 23.1% at weight 64 and 32 threads in three of four cells. Because miss duration varies by shape, a miss count is inconsistent across workloads. A 250ns wait costs less on every shape.

## Jump to All Subtrees After a Wait Without Tiers

A 250ns restriction to the local subtree followed by all subtrees slows buffer-free `stencil` by 4% to 11% and `random` by 3% to 4%. With memory buffers, it stays near baseline (-2.1% to +3.2% on `stencil`, -11.3% to +2.1% on `independent`, -3.0% to +10.8% on fork-join). **A wait alone preserves no locality.** Topology tiers (sibling SMT thread, then CCX) create the gain.

## Wait of 1us or More Before Each Tier

Silk waits 1us before a steal from the sibling thread. On buffered task graphs, 1us and 4us tiers match 250ns on `stencil` (-11.6% to -49.6% in 11 of 12 cells, +15.4% at 4us in the 12th), but every other row loses:

* buffer-free task graph: +18% to +97% on `stencil`, and up to +91% on `stencil` and `random` at 4us in the steal-mask row
* buffer-free fork-join: +6.6% and +17.7% at 16 threads at 4us
* buffered fork-join: -23.3% to +3.9% at 1us, and -20.0% to +40.5% at 4us
* buffered fairness: +10.7% to +34.0% at four in flight and population 2048 at 4us

Because these benchmark jobs take less than 4us, the wait wastes more time than cache misses cost.

## Topology Tiers as the Tree Default

The tree does not know thread-to-core topology. On 1 to 2 cache-line data sets, tiers slow `stencil` by 11.1% to 16.7% and `random` by up to 6.6%. A default cannot impose that loss.

## Conditions to Reconsider

* **Steal mask of 0:** perfectly balanced workloads where no worker finishes early (no row in this suite matches).
* **Miss count:** a platform with no cheap clock (both x86 TSC and AArch64 virtual counter cost less than a miss).
* **Longer wait:** jobs much longer than the wait (weight 64 task graphs and dual-socket systems, where Silk waits 500us, are unmeasured).
* **Tiers as default:** a measurement where tiers lose nothing without a buffer on both platforms, plus a topology API at tree construction.
