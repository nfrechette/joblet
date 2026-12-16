# The Free Mask Invariant

Earlier versions allocated entries from a lockless Treiber stack per subtree. That design had three problems:

1. Pop required a 32-bit ABA tag, which added 20 instructions to `add`.
2. Pop read the successor index from the entry it was about to allocate, which caused a dependent load from a random cache line.
3. The stack head was one shared word per subtree that both adds and removals wrote on every operation. Eight threads on one subtree slowed 167x, and thieves serialized on their victim's head word.

Two levels of bit masks replace that stack and mirror the work masks: `free_joblet_mask` per leaf (on the same cache line as that leaf's work masks) and `free_leaf_mask` per subtree (beside its work masks). Allocation runs `scan_bit_from` and clears one bit with `fetch_and`; release runs `fetch_add` (see [descent_and_tail_calls.md](descent_and_tail_calls.md#owned-bit-publish)). Traffic spreads across 64 leaf lines per subtree, and each thread starts its scan where it last released.

## Invariant and ABA freedom

The masks track *free* entries rather than full entries so they keep the same invariant as the work masks: **a set bit may lie, a cleared bit may not.** A leaf wrongly marked full hides all free entries in it and leaks capacity, whereas a leaf wrongly marked non-full costs only one failed reservation and a rescan. `scan_bit_from` works unchanged, and `clear_free_leaf_mask` mirrors `clear_work_masks`. ABA cannot occur because `fetch_and` operates on the mask word alone and reads nothing outside it.

## Allocation hint and direct probe

**The allocation scan starts at the entry that the last removal released, not at the descent bias.** The descent bias advances to one past the removed entry. When the removed entry was entry 63, the carry steps the leaf lane to the next leaf. If allocation followed the bias, repeated carries would spread a small population across all 64 leaves (64 cache lines and 32KB of joblet array) instead of one leaf (one line and 512 bytes). That spread cost 37% on a remove-and-add pair at every thread count, including 1 thread. Therefore, the context stores `m_allocation_hint` beside the bias; keeping them one entry apart is intentional.

**An allocation that takes the last entry of a leaf does not clear the parent bit.** A release writes `free_leaf_mask` only when its `fetch_add` shows that the leaf was full (`old == 0`). A population near a multiple of 64 crosses that boundary on every operation, so an unconditional subtree write would cost 24% to 35% of a pair.

**A release must never guard its parent write with a parent load.** A load-guarded release forms the same store-buffer race with `clear_free_leaf_mask` as work masks; see [work_mask_invariant.md](work_mask_invariant.md#unconditional-parent-writes). `publish_free_leaf` writes `free_leaf_mask` unconditionally with `fetch_or`, so modification order on `free_leaf_mask` closes the race.

**An add probes the hint leaf directly instead of reading `free_leaf_mask` first.** The hint names the leaf of the last released entry, so reading `free_leaf_mask` first only confirmed the hint at the cost of one extra cache line and one dependent load. If the hint leaf is full, execution falls back to the scan without touching `free_leaf_mask`. When removals and adds alternate, `bm_add_remove_pair/resident:63` improves by **-22.2%** and `bm_scaling_local` improves by **-21.1% to -21.6%** at every thread count. When a run of adds outruns the hint (`bm_add_occupancy` and `bm_add`), both stay flat (0% to -3.6%).

**The scan stays a separate function from the direct probe.** A borrow checks a remote subtree whose leaves have no relation to the caller's hint, so probing directly touches a cold cache line. Combining both slowed `bm_add_borrow` from 9.03ns to 11.23ns. Keeping `try_allocate_entry_by_scan` separate restored `bm_add_borrow` to 8.79ns and raised steady-state gains to 21.5%. Never route borrows through the direct probe.

## Free subtree mask

An add to a full subtree checks other subtrees before it evicts or spills. Previously, the borrow scan read `free_leaf_mask` of every other subtree. That word shares a cache line with the subtree's work masks, which its owner writes constantly under overflow. One overflow run of `bm_priority_boost` recorded 15.0M lender reads and 1,188 borrows, causing full-tree anti-scaling.

**The tree maintains `m_free_subtree_mask` (one bit per subtree, or per domain in `multi_domain`) that may hold a leaf with a free entry.** Only the borrow scan reads this mask, so an add to a full tree reads one clean cache line and goes straight to eviction.

Protocol rules:

* **Invariant:** a set bit may lie, a cleared bit may not.
* **Publish:** `publish_free_leaf` sets the parent bit unconditionally whenever its own `fetch_or` transitions `free_leaf_mask` from 0 to non-zero (sound under [unconditional parent writes](work_mask_invariant.md#unconditional-parent-writes)). A subtree with room never writes `m_free_subtree_mask` because `free_leaf_mask` reaches 0 only when allocation finds every leaf full.
* **Clear:** `clear_free_subtree_mask` clears the bit with `fetch_and`, re-checks `free_leaf_mask` (acquire), and restores the bit if a leaf became free.
* **Reads:** readers use relaxed loads as hints; the borrow scan acquires `free_leaf_mask` before it reserves.

**Measured on M1 Max** (five alternated rounds, medians; contended rows use `ns_per_op`, others use `best_ns_per_op`):

| row | before | with mask | change |
| --- | ---: | ---: | ---: |
| `bm_priority_boost`, `low:4288`, `boosted:0`, 7 workers | 25.11M | 138.24M | **5.5x** |
| the same, 1 worker | 20.56M | 20.73M | +0.8% |
| `bm_add_evict_contended`, own victim, 8 threads | 5.57ns | 2.90ns | **-48%** |
| `bm_add_evict_contended`, mixed evict/spill, 8 threads | 8.73ns | 5.46ns | **-37%** |
| `bm_add_evict` | 16.85ns | 16.85ns | 0.0% |
| `bm_add_spill` | 12.17ns | 12.17ns | 0.0% |
| `bm_remove_drains_spill` | 11.60ns | 11.47ns | -1.1% |

Seven workers reach 6.7x single-worker throughput on the overflow row instead of 1.2x.

**The borrow scan sits out of line so `add_to_full_tree` stays frameless.** Calling or inlining the scan inside `add_to_full_tree` added a stack frame or callee-saved registers and slowed single-subtree `bm_add_evict` and `bm_add_spill` by 0.30ns to 0.97ns. Instead, `add_to_full_tree` tests `m_free_subtree_mask` and tail-jumps to `add_to_full_subtree` (borrow) or `evict_or_spill_joblet` (`JOBLET_FORCE_NOINLINE`). Hot paths stay within 1.5%.

**`"tree strands no free subtrees under oversubscription"` verifies this mask.** It holds one subtree at the full boundary with borrowers ahead of releasers and catches a broken clear or guarded release in 12 of 12 runs in 0.22s.
