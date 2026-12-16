# Spread joblet entries across cache lines

## Purpose

`m_joblets` is a flat array of `joblet_t*`, so 16 entries share one 128-byte cache line. A thread that touches one entry touches all 16. This idea separates threads onto different cache lines, either with a cache-line pad on each entry or with an allocation scan that spreads entries apart.

## Why it does not need a fix

* **A removal reads the array and does not write it.** The only write is `m_joblets[joblet_index] = &joblet` on the add path. The debug-only store beside the read writes to the user's joblet, not to `m_joblets`. The access pattern is one writer and N readers, not writer-writer contention.
* **Two threads on separate subtrees never share a line here.** A subtree owns 4096 contiguous entries (32KB), and the array base aligns to a cache line, so every subtree boundary aligns to a cache line. Shared access occurs only with an aliased context, a borrow from a neighbor when a subtree is full, or a steal.
* **When shared access happens, it adds one line to an operation that already pays one.** A steal must CAS the leaf work mask, and a leaf is its own aligned node on a different line. The steal read downgrades the owner's entry line, and the owner pays the upgrade on its next add into that line -- once per 16 adds, not once per add.
* **Any fix loses a measured 37%.** `m_allocation_hint` directs the next allocation to the slot that a removal released, because a free-scan walk cost 37% of a remove-and-add-back pair. Sixteen entries per line give the local path one miss per 16 adds. Spread allocations turn that into one miss per add on the common path to save one transfer on the steal path.
* **A cache-line pad per entry costs 1MB per subtree** instead of 32KB, so the array no longer fits in L1 or L2 cache.
* **The scan does not drift toward random slots over time.** The hint is a fixed point: a thread that removes and adds back reuses the slot it freed, so steady state keeps a small resident set per thread. The scan spreads only when a concurrent add takes that slot first, which is a contended case where the entry array is not the bottleneck.

## What would revive this idea

This needs a measurement that proves shared-line contention exists. Run `bm_counters` and check `L1D_CACHE_MISS_ST` on the add thread across a steal sweep, because a stealer read forces the owner's next store to upgrade. For a quick upper bound, stride `m_joblets` behind an index-to-address helper so each entry owns a cache line, and run `bm_scaling_aliased`. That row is the worst case in the suite because two threads write one subtree's entries. Aliased contexts cost 17.6x at 8 threads on 1 subtree and 3.4x at two threads per subtree. If the strided build does not improve those rows, there is nothing to fix.
