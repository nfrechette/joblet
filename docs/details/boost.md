# Priority Boost

Because the tree enforces strict priority order, a continuous stream of higher-priority work starves lower priorities. `boost_n` bounds that wait: a heartbeat thread holds a `joblet_boost_context_t`, calls `boost_n` on its own timer, and raises up to `num_joblets` joblets by one priority level from each priority waiting behind higher-priority work.

## Why boost came before starved removal

Two starvation defenses exist in this library: `boost_n` (heartbeat-driven priority raise) and starved removal (periodic lower-priority serve on worker threads). Starved removal adds a countdown test to every `try_remove`, so it waited for template settings and stays opt-in; see [starved_removal.md](starved_removal.md) and [replace_boost_with_starved_removal.md](../graveyard/replace_boost_with_starved_removal.md).

`boost_n` adds zero instructions to `add` or `try_remove`. Removals do not return the joblet's priority: a joblet that re-adds itself already knows its priority, and returning a second word would require a hidden output pointer on Win64.

## In-place boost protocol

**Resident joblets keep their entries.** `boost_n` moves a joblet without touching its entry, free masks, or any thread context. It clears a batch of work bits at `priority` with an `acquire` `fetch_and` (see [reservation_memory_order.md](reservation_memory_order.md)) and publishes the same bits at `priority - 1` with a `release` `fetch_add` (see [owned bit publish](descent_and_tail_calls.md#owned-bit-publish)). Although `boost_n` never reads the entry pointer, the acquire-release pair links the original add's pointer store to the future removal's acquire.

Stale leaf bits (from deferred clears) are skipped and not cleared so `boost_n` does not steal the owner's cache line.

**Spilled joblets move between drain lists inside their own subtree under `spill_claim`.** `boost_n` takes from the head of the source drain list and appends to the tail of `priority - 1`'s drain list in FIFO order (see [spill_list.md](spill_list.md#intrusive-spill-lists)). Counts update target first so the subtree's total never reads low.

## Promises and boost context

* **Priority 1 is never raised into priority 0 (`realtime`).** Real-time deadlines stay protected, matching OS kernel starvation boosts (such as Windows' balance set manager).
* **One call raises a joblet by at most one priority.** `boost_n` walks from highest boostable priority down (`normal`, then `low`), so a `low` joblet needs two calls to reach `high`.
* **A priority boosts only while a higher priority holds work (`contains_below`).** Without starvation, `boost_n` runs only a few loads and no writes.
* **The guarantee is a rate, not an age bound.** `joblet_t` stores no timestamp. `joblet_boost_context_t` holds the bound tree pointer, one resident cursor per priority, and one spill-subtree cursor per priority (no subtree ownership and no free entries). Binding is always checked regardless of `k_validate_context`, and no generation counter is needed because stale cursors wrap safely.
* **A boost raises the priority and not the subtree.** Because local drains prefer their own subtree within a priority, a producer that never removes should bind to a worker's subtree via `initialize(tree, subtree_index)` so boosted work sits where a worker drains it.

## Entry-order walk and spilled-first turns

**The resident walk advances in flat entry order and wraps once at the end of the tree.** An earlier descent-order walk wrapped inside each subtree and stayed trapped inside one busy subtree (600ms oldest wait on `bm_priority_boost`). Flat entry order visits every waiting subtree once per sweep, cutting oldest wait to 112ms (`"boost moves on to the next subtree before it visits one twice"` tests this).

**Resident and spilled stores share one per-priority budget, and spill lists go first once every `k_boost_spilled_first_period` calls (default 4).** When entries always went first, subtrees without spilled `high` work kept seating `low` joblets and consumed the full boost budget, starving spill lists in overflowing subtrees (only 10% to 50% of spilled `low` joblets reached in 2.8s on Zen+ at 31 workers). Giving spill lists the first turn once every 4 calls fixes spill-only starvation (100% reached at budget 256) while keeping median wait, p99 wait, and stream throughput balanced on both Zen+ and M1 Max; see [boost_entries_before_spill.md](../graveyard/boost_entries_before_spill.md) and [benchmarks/priorities.md](../benchmarks/starvation.md#m1-max-boost).

## Overflow sweep tail

Under full-tree overflow, median wait follows the boost floor (~0.94 sweeps, p99 ~1.88 sweeps on Zen+), while maximum wait can span several sweeps (up to 9.5 sweeps in an 8.4s run). Instrumentation shows that repeated stream evictions move a joblet behind the boost cursor (roughly once per extra sweep waited). Because `joblet_t` stores no age field, this overflow tail is accepted.

## Comparison with OS kernels

OS kernels use two starvation defenses: priority inheritance (boosts the lock holder; inapplicable here because the tree tracks no inter-joblet dependencies) and periodic cursor scans (Windows' balance set manager, Solaris' timeshare table). `boost_n` adopts the three cursor-scan properties: bounded tick cost, incremental priority raise, and protection of the real-time band. Bandwidth-reservation schedulers (Linux RT throttling) correspond instead to [starved_removal.md](starved_removal.md).
