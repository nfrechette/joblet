# Steal Order Policies and Locality Tiers

Callers build topology-aware steal policies on top of the masked `try_remove` steal mask (as in Silk). `bench/sources/bench_steal_policy.h` implements the tested policies on Zen+ (one worker per physical core, one subtree per worker; macOS cannot pin threads).

## How tiers widen

A policy holds masks from narrowest to widest tier and widens on consecutive misses:

1. SMT sibling on the same core (the worker's own subtree is always drained).
2. Same CCX (shared L3 cache).
3. All subtrees.

`masked_joblet_scheduler_t` resets to tier 0 on any hit. On the first miss, it reads the TSC and widens one tier each time the wait interval elapses (for example, 250ns -> CCX at ~250ns, all subtrees at ~500ns).

## Priority ordering under steal masks

**A narrow steal mask may cause a miss, but never serves lower-priority work while higher-priority work sits outside the mask.** Without this rule, a busy worker at tier 0 kept draining local `normal` work while `realtime` work waited on another CCX (`bm_priority_latency_steal` at 15 loaders served zero probes in an entire window).

`try_remove_masked_held` enforces this inside the tree at near-zero cost; see [masked_removal.md](masked_removal.md). On Zen+, hits stay 9.77ns to 10.06ns, ordinary misses stay 2.78ns, held misses cost 4.00ns, and every column of `bm_priority_latency_steal` matches default median latency (1.3us to 1.7us); see [benchmarks/priorities.md](../benchmarks/steal_policy.md#how-long-urgent-work-waits-under-a-steal-mask) and [caller_priority_order_guard.md](../graveyard/caller_priority_order_guard.md). Idle workers with no lower-priority work still wait on tiers when deferred leaf clears are disabled; see [priority_mask_skip_tiers.md](../graveyard/priority_mask_skip_tiers.md).

## Policy measurements on Zen+

250ns tiered policy relative to default `try_remove` on Zen+ (negative = faster):

| row | no working set | work that owns memory |
| --- | --- | --- |
| task graph, `stencil` | +11.1% to +16.7% | -12.0% to -47.6% (16KB to 256KB per column) |
| task graph, `independent` | up to -13.4% at 32 threads | -3.3% to +2.6% (+24.2% at 32 threads, 16KB) |
| task graph, `random` | up to +6.6% | not measured |
| fork-join | at most +2.4% | -22.9% to +3.9% (2MB to 32MB array) |
| fairness | 0 coverage failure, +10.5% to +15.1% per op at 32T | 0 coverage failure, -0.3% to +11.5% per op |

See [benchmarks/task_graph.md](../benchmarks/steal_policy.md#task-graph-when-a-steal-moves-memory), [benchmarks/fork_join.md](../benchmarks/steal_policy.md#fork-join-when-a-steal-moves-memory), and [benchmarks/fairness.md](../benchmarks/steal_policy.md#fairness-when-the-work-owns-memory).

The tier hierarchy -- not the wait delay alone -- produces the win. Jumping directly from local to global after 250ns ranges from -9.1% to +4.2% on buffered `stencil`, and longer waits (1us and 4us) lose up to 76.6% on unbuffered `stencil` and 40.5% on buffered fork-join. Round-robin CCX pinning widens the 250ns tier win on buffered `stencil` to 36% to 56%. On 32-thread `independent` at 16KB per column, timed policies lose 24.2% to 40.1% due to elevated shared writes and cross-CCX fills (AMD uProf confirms); because tiers win `stencil` by 12.0% to 47.6% and lose > 2.6% on only this one buffered cell, the recommendation stands.

## Page separation between per-worker buffers

Adjacent per-worker buffers trigger cross-page hardware prefetching on Zen+, slowing unpadded `bm_task_graph_steal_data` by 10% to 36% and `bm_fairness_steal_data` by 1.4x to 5.0x. Separating per-worker buffers by one unused 4KB page stops cross-CCX prefetch fills; see [integration.md](../integration.md) and [benchmarks/task_graph.md](../benchmarks/steal_policy.md#zen-task-graph-steal-data).

## Root-scan cost on shapes that need no stealing

On 32-thread `independent` (weight 0), root scanning costs **39%** (62.2us..65.2us with scan vs 44.6us..46.6us without; steal mask 0 measures 46.70us). Steals cluster at the tail (61.0% of foreign nodes in the last tenth of layers) and raise cycles from 570..586 to 863..892 per node.

Three targeted switches ruled out root clears and last-joblet steals as the cause: suppressing thief root clears (-1.1% on `independent`, +40.5% on `all_to_all`) and refusing to steal the last joblet of a leaf (-2.9% on `independent`, +21.3% on `all_to_all`) both failed; see [owner_only_root_bit_clear.md](../graveyard/owner_only_root_bit_clear.md) and [thief_leaves_last_joblet.md](../graveyard/thief_leaves_last_joblet.md). The cost comes from the scan reads and remaining steals themselves, which only a caller's steal mask can throttle.

## Decision

* **`try_remove` keeps its default walk with no built-in policy.** Tiers hurt `stencil` when working sets are small, and only the caller knows core pinning.
* **Masked `try_remove` keeps `steal_mask`** at near-zero overhead so callers can implement any steal order.
* **Use 250ns topology tiers for work that owns memory**, and the default walk for tiny working sets.
* Rejected policies (zero mask, miss-count widening, untiered waits, waits >= 1us, default tiers) live in [steal_policy_rejected_variants.md](../graveyard/steal_policy_rejected_variants.md).
