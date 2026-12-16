# The Free Entry Cache

A full entry round trip executes four atomic read-modify-writes: claim the free bit, publish the work bit, claim the work bit, and release the free bit. The outer two differ from the middle two: **a cleared free bit is an ownership token that a thread may hold as long as it chooses.** Each context therefore caches free entries locally so an add-remove pair skips free-mask atomics.

## Two caches and their invariants

Each `joblet_thread_context_t` holds two separate caches, each represented as one leaf pointer and one 64-bit mask:

* **Add cache:** holds free entries from one leaf of the context's own subtree. Adds allocate from this cache. Because only refills populate it and refills always use the context's own subtree, a single pointer compare checks ownership on removal; a stolen entry can never match.
* **Release cache (when `k_free_entry_release_cache` is `true`):** holds freed entries from any leaf (local or stolen). Removals check the release cache first, then the add cache; on a miss, they flush the release cache in one `fetch_add` and re-anchor it to the new leaf. Adds never allocate directly from a foreign release-cache leaf.

Invariants:

* A reserved free bit stays clear in the leaf mask until flushed, so no other thread can allocate it.
* Cached entries have clear work bits, so no removal or eviction can observe them.
* Both caches are thread-local plain words with no synchronization, no ABA hazard, and no version bits.
* Neither cache refills while spilled joblets wait for entries (`has_spilled_work()`). The one exception is a local release-cache transfer, which moves already-owned entries from the release cache to the add cache and takes no slots from the tree.
* Callers must flush every context before they destroy the tree or call `get_stats`.

Batch add spends the add cache directly (all held entries sit in one leaf, and `publish_entries` accepts a mask) and never refills because it already reserves its own run in one read-modify-write.

## Local transfer and hit rates

Separating the release cache from the add cache reduces sequential drain releases by **66x** (one atomic per leaf instead of one per entry), while the worst-case alternating-leaf pattern breaks even at one atomic per removal. A context can hold up to 128 entries instead of 64.

**An ungated transfer moves own-subtree entries from the release cache to the add cache on refill.** This runs **before** `has_spilled_work()` so a thread never spills while holding free entries of its own subtree (`"tree does not spill while a context holds entries of that subtree"` tests this). The transfer eliminates entry hoarding (dropping pair-workload peak held entries from 64 to 0) and lets the add cache follow the working set across leaves.

**Testing the release cache before the add cache wins** because drains and steals hit the release cache (95.4% and 98.4% hit rates) while pairs hit the add cache (98.4% hit rate, paying one compare against null). On Zen+, this order improves local drains by 1.5% to 2.4% and steals by 0.6% to 1.9%.

## Gains on M1 Max and Zen+

* **Add cache alone:** improved `bm_add_remove_pair/resident:63` by 30.7% on M1 Max and 54.8% on Zen+, `bm_add` by 17.6% to 32.5%, and Zen+ `bm_scaling_local` by 2.2x to 2.3x (1 to 16 threads).
* **Release cache on top:** on Zen+, captures 52% to 65% of the theoretical no-release ceiling (improving local drains by 20.6% to 24.9% and steals by 14.0% to 16.2%) because Zen+'s 10ns descent cannot hide a 6.42ns atomic. On M1 Max, ~29 cycles of descent already hide the uncontended release atomic at the top three priorities, while multi-threaded `stencil` improves 24% to 31%, `bm_fairness` improves 13.1%, and `bm_fork_join` improves 7.2%; see [shorter_removal_tail.md](../graveyard/shorter_removal_tail.md).

## Pointer versus index encoding (`k_free_entry_cache_by_pointer`)

When `k_free_entry_cache_by_pointer` is `true`, the release cache stores only the leaf pointer and `add` publishes through the add cache's leaf pointer. When `false`, the release cache stores the leaf index alongside the pointer and `add` derives the leaf from the entry index.

* **M1 Max prefers `true`:** removes 9 instructions from the drain and 2 from `add` with no regressions.
* **Zen+ prefers `false`:** faster by 6.8% on `add` loops and 12.7% on pairs. With `true`, `add`'s leaf publish triggers a retire-queue dispatch stall (+17.9 cycles despite 1.7 fewer instructions); see [unified_free_cache_publish.md](../graveyard/unified_free_cache_publish.md).

The default is `true` on `arm64` and `false` elsewhere. For the same store-queue reason, `publish_entry(uint32_t joblet_index, ...)` keeps its own body rather than forwarding to the leaf-pointer overload (saving 3% on Zen+ add loops).

## Trade-offs of `k_free_entry_release_cache`

`k_free_entry_release_cache` defaults to `true`, and two workloads justify keeping it configurable:

### Aliased subtrees and working-set co-residency

Multiple contexts bound to one subtree can run slower with two caches than with one (though both stay 3x to 4x faster than no cache, and two caches improve `thread_cv`). One context per subtree never regresses at any working set; see [benchmarks/scaling.md](../benchmarks/scaling.md#m1-max-oversubscription).

Held entries are not the cause (two caches hold 0 entries between windows). Instead, **the transfer pins joblets to their initial leaves**, whereas one cache lets refills spread joblets across leaves:

* At 64 resident, a carry out of entry 63 pushes two threads into the same leaf and the transfer pins them there.
* At multiples of 8 below 64 (32, 40, 48, 56), the working set exhausts its last 8-entry refill, so the add cache stays empty, entry 63 stays empty, carries never occur to separate the pair, and both contexts co-reside in the same leaf mask in 52% to 60% of samples (vs 7% to 26% with one cache). On M1 Max this raises L1D store misses and writebacks (1.69x to 1.71x slower at 48 resident, 2 contexts); on Zen+ it raises `lock cmpxchg` retries (0.688 vs 0.046 per op at 48).
* At non-multiples of 8 (such as 62 or 63), joblets move into entry 63, and carries out of entry 63 separate the pair onto distinct leaves (0.76x to 0.79x faster with two caches).

### Mixed priorities and steal rate

On heavy cross-subtree priority mixes (`bm_priority_mix` mix 2), the release cache loses about 4% on both machines (2.3% to 4.4% at 5 to 8 threads on M1 Max; 3.2% to 5.9% at 16 threads on Zen+), while single-thread mix 2 and the all-normal control do not regress.

**The cause is cache-line ownership on stolen releases.** Immediately after a reservation CAS, the thief holds that leaf's cache line exclusive, so an immediate release is nearly free. Deferring the release lets the leaf's owner reclaim the line first, so one deferred write to a cold foreign line costs more than 1.51 immediate writes to a hot exclusive line (+8% to +10% `L1D_CACHE_WRITEBACK` on M1 Max). Workloads dominated by cross-subtree priority mixes can set `k_free_entry_release_cache` to `false`.

## Caller flush rule

Because a context holds free entries, **it must return them before tree destruction or `get_stats` calls.** `joblet_thread_context_t::flush`, the context destructor, and both `initialize` overloads flush automatically. Callers must flush before parking a thread, before destroying a tree, and before calling `get_stats`. An empty context never touches its tree, so a flushed context may outlive its tree or rebind to a new tree. Debug assertions in `~joblet_tree_t` verify that every free mask equals `~0ULL`.
