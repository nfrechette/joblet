# The Work Mask Invariant

The tree stores joblets in a hierarchy where each node records only whether its children hold work. A default tree keeps three levels of 64-bit masks per priority:

* Bit N of the root mask shows that subtree N may hold work.
* Bit N of a subtree mask shows that leaf N may hold work.
* Bit N of a leaf mask shows that entry N holds a joblet.

With this layout, an add or a removal writes only to nodes whose state changes. A thread that stays in its own subtree leaves the cache lines of other threads clean. Each registered thread owns one subtree and drains it first; when its subtree is empty, it scans the root mask from its own position at each level and wraps around.

## Joblet publishing

**A set bit may lie, a cleared bit may not.** An add publishes bottom-up: leaf bit first, then subtree bit, then root bit. Because these three writes are not atomic together, one thread can set a parent bit after another thread drains the child. A set bit is therefore only a hint, and any thread that finds an empty child clears it. In contrast, a bit that covers live work must never stay clear, because no thread above it will inspect that child again.

Every clear executes an atomic read-modify-write, then re-checks the child, and restores the parent bit if work appears. A plain load and store would lose work. The re-check is sound because the clear and a concurrent add order in the modification order of the same atomic word.

A restore must also propagate upward. If Thread A drains a leaf, clears its subtree bit (emptying the subtree mask), and later restores it while Thread B clears the root bit and re-checks before Thread A's restore completes, the root bit stays clear over a non-empty subtree. Therefore, each restore propagates upward unconditionally.

## Unconditional parent writes

Paths that repair a parent bit (work mask restore or free leaf restore) must execute an unconditional read-modify-write. Never guard a parent repair with a separate load of the parent.

A guarded repair forms a store-buffer race with a thread that clears the same bit:

```text
repairer: set child bit,    then load parent mask
clearer:  clear parent bit, then load child mask
```

Acquire and release do not order a store before a later load of a different atomic word. Both loads can observe stale values, so the repairer skips the write and the clearer does not restore the bit, stranding work or free entries.

An unconditional `fetch_or` closes this gap through modification order on the parent word:

* If `fetch_or` lands after `fetch_and`, the parent bit ends set.
* If `fetch_or` lands before `fetch_and`, `fetch_and` synchronizes with `fetch_or` (release) and observes the child write on its re-check, so the clearer restores the bit.

A parent write guarded on the return value of the thread's own child read-modify-write is sound because it reads the child modification order, not a separate parent load. Spilled subtree masks are the one exception that guards on a parent load; see [spill_list.md](spill_list.md#per-subtree-spill-counts-and-masks).

## Locked writes and cascade cost

**The count of locked writes sets path cost.** On Zen+, `lock or` and `lock xadd` cost 6.47ns and `lock cmpxchg` costs 7.95ns regardless of address; four locked operations cost 25.83ns to 25.88ns, whereas four chained plain loads cost 1.22ns ([benchmark_zen_plus.md](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document)). Under AMD uProf, a write contended by 16 cores costs +678 cycles (+683 cycles of retire stall) with only +0.086 shared line upgrades per node.

**The `-cascade_stats` build counts publishes and clears that reach subtree and root masks** on a separate diagnostic cache line per subtree. The cascade rate is a property of frontier width per subtree, not of the machine: `stencil` and `random` produce ~0.16 and ~0.46 root writes per node on both M1 Max and Zen+ ([benchmarks/task_graph.md](../benchmarks/task_graph.md#zen-shapes)). Widening `stencil`'s frontier from 128 to 8192 cuts root writes per node by 1.59x ([benchmarks/task_graph.md](../benchmarks/wide_graph.md#zen-wide-graph)).

On M1 Max (`bm_counters_graph_shape`, 8 threads), joblet uses 23% fewer cycles than the per-thread queue on both `stencil` and `random`, with 11% to 13% fewer instructions and ~40% fewer L1D misses ([benchmarks/task_graph.md](../benchmarks/task_graph.md#m1-max-counters)). Use the `_NONSPEC` miss events on Apple silicon for future checks: plain `L1D_CACHE_MISS_ST` includes speculative discarded operations (up to 79% of the count at 8 threads).

## Eager clears and mixed-priority root lines

**Eager root clears preserve locality rather than prevent retry loops.** Suppressing all root clears keeps `retries_per_op` at zero and passes all tests, but triples remote descents on the realistic priority mix at 8 threads (0.24 -> 0.74), raising instructions by 69% and L1D store misses by 33%.

**Each priority holds its own cache line for its root mask.** With one active priority, the root line stays Shared and clean across all cores. With four active priorities, sparse high priorities write their root masks on nearly every add and removal. Splitting `m_pending_work_mask` into one `alignas(k_false_sharing_size)` `root_work_mask_t` per priority (1KB per tree instead of 32 bytes) cut mixed-priority cost by 16% to 31% from 2 threads up and reduced add-to-dispatch latency at 7 loaders from 750ns to 583ns, while leaving the single-priority control within 0.3%; see [benchmarks/priorities.md](../benchmarks/priorities.md#m1-max-mixed-workload).

## Deferred cached leaf clear

A removal that empties a leaf normally clears the leaf bit in the subtree mask and (if empty) the root bit, and the next add sets both again. `k_defer_cached_leaf_clear` (default `true`) skips that clear when **both** conditions hold:

1. **The emptied leaf matches the add cache of the current context.** The next add on the same thread reuses the released entry and publishes into the same leaf, where the subtree bit is already set, so neither operation writes the root. The stale bit is bounded to one leaf per context, and the first descent into that empty leaf clears it.
2. **No lower priority holds work in this subtree** (checked with `relaxed` loads on the same cache line). Without this guard, a stale bit at priority P sends the next local removal into an empty leaf and out to the root scan instead of draining local work at P+1, slowing `bm_priority_mix` by up to +40%.

**Effect:**

* Root writes per node fall 3.2x on `stencil` and 6.7x on `independent` (`-cascade_stats`, 8 threads).
* `bm_scaling_local` at 1 joblet per thread stops anti-scaling on M1 Max (dropping from 89.9ns to 2.88ns at 8 threads, a 7.7x speedup).
* `stencil` improves 28% to 36% on M1 Max (flipping joblet from 26% behind the per-thread queue to 12% ahead) and 24% to 26% on Zen+ ([benchmarks/task_graph.md](../benchmarks/task_graph.md#zen-shapes)).

**Cost on unparked polling:** when idle workers spin-poll an almost empty tree without parking (`bm_task_graph_chain`), they descend into the stale leaf and pay a remote clear (median ~30% slower on M1 Max, while 1 thread improves 8.3%). Once workers park (`bm_task_graph_chain_park`, 32 misses before park), deferral beats eager clears at every thread count. Park idle workers, and disable `k_defer_cached_leaf_clear` only when idle workers poll without limit. Rejected variants live in [defer_work_mask_clear_variants.md](../graveyard/defer_work_mask_clear_variants.md) and [adaptive_deferred_clear.md](../graveyard/adaptive_deferred_clear.md).

## Gated pause after a contended root clear

Under high contention, a thread that clears its root mask bit immediately re-enters the priority walk and contends for the same root cache line. Inside `clear_set_root_work_mask`, `joblet_impl::root_clear_pause()` issues a brief pipeline barrier (`lfence` on x86-64, `isb` on AArch64, no-op under `JOBLET_GENMC`) gated on `(old_root_mask & ~subtree_index_mask) != 0` so a single worker pays no pause.

* **Test shape matters on x86-64:** `(old_root_mask & ~subtree_index_mask) != 0` reads `ZF` directly from `lock andq`, whereas `old_root_mask != subtree_index_mask` emits a `lock cmpxchgq` loop. `clear_root_work_mask` stays `JOBLET_FORCE_INLINE` so `clear_work_masks` stays frameless on Win64.
* **Lighter hints fail:** `_mm_pause` on Zen+ recovers only 0.6% to 2.7%, and `yield` on Apple silicon is a no-op.
* **Measured gains:** on Zen+ (`vs2026-clang`, `isa: v3`), `bm_priority_mix` improves 4.3% to 11.3% (8T to 32T), 32T `bm_task_graph` improves 2.8% to 13.6%, and `bm_priority_latency` p50 drops 6.7% to 13.3% (with 1T flat); on M1 Max, `bm_priority_latency` loader throughput improves 4.4% to 13.7% and `bm_priority_mix` 8T mix 2 improves 7.3%.
