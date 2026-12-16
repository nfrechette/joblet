# The Descent Bias

Two requirements -- fair traversal across entries and breaking cross-thread convoys -- share one mechanism: advancing a per-thread descent bias past the entry just removed. Threads stop starting scans at the same index, and every set bit is visited within one revolution.

## Flat-index lane encoding

A descent bias is one 32-bit word in `joblet_thread_context_t` (`bias_layout_t` in `includes/joblet/impl/joblet_bias.h`). It stores a flat joblet index whose bit fields hold the path to that joblet:

* **Joblet lane:** `log2(num_joblets_per_leaf_node)` bits (0 to 6 bits).
* **Leaf lane:** `log2(num_leaf_nodes_per_subtree)` bits (0 to 6 bits).
* **Subtree lane:** `log2(max_subtrees)` bits (0 bits for `single_subtree`, 6 bits for `single_domain`, 12 bits for `multi_domain`).

At the default of 64 subtrees, 64 leaves per subtree, and 64 joblets per leaf:

```text
bits 17..12    bits 11..6    bits 5..0
subtree        leaf          joblet
```

At 8 leaves per subtree (512 joblets per subtree):

```text
bits 14..9     bits 8..6     bits 5..0
subtree        leaf          joblet
```

At 1 leaf per subtree, the leaf lane is 0 bits wide and `leaf_lane` returns 0. Because each level size is a power of 2, this layout matches the flat `m_joblets` index:

```text
subtree * (num_leaf_nodes_per_subtree * num_joblets_per_leaf_node)
    + leaf * num_joblets_per_leaf_node + joblet
```

Advancing the bias is `bias = entry_index + 1`. Carries step each lane automatically:

```text
5000 -> 5001    next joblet in the same leaf
5055 -> 5056    joblet wraps to 0; carry steps leaf 14 to 15
8191 -> 8192    joblet and leaf wrap to 0; carry steps subtree 1 to 2
```

Each accessor shifts and masks its lane, so bits above the subtree lane have no effect. A subtree lane past the last active subtree is safe because `scan_bit_from` wraps to the lowest set bit. In `multi_domain` trees, the subtree lane holds the flat subtree index, and the root scan maps it to a domain and local subtree index.

Because the bias lives in the thread context, scans never write to tree nodes.

## Codegen details

Six choices keep the bias scan fast:

* **Use mask-and-select (`scan_bit_from`), not `std::rotr` or hardware `ROR`.** `std::rotr` with a runtime shift emits shift-width guards and unpredictable branches. Hand-written rotates keep both the shift and its negation live per level, causing register spills across unrolled loops, and require rotating the isolated bit back afterwards (losing 10.8% to 12.4% on `bm_remove_hit` and 9.8% on `bm_remove_steal`). `scan_bit_from` masks off lower bits and branchlessly selects the full mask when empty.
* **Return the isolated bit rather than the bit index.** Both the reservation `fetch_and` and `clear_work_masks` use the bit mask, so deriving the index afterwards keeps it off the reservation dependency chain.
* **Track the reserved entry as an `int32_t` index (`-1` sentinel) instead of a pointer.** Testing `entry != nullptr` forces null checks on `m_joblets` in unrolled copies; an integer index tests a register directly (8% faster local removals).
* **Do not add a separate `bool` sentinel** across the priority loop; it blocks `JOBLET_FORCE_UNROLL` under `-Werror`.
* **Unroll only the priority tests, not the leaf drain.** Hoisting the leaf drain into one loop shrinks the function from 391 instructions to 228.
* **Enforce unrolling explicitly with `JOBLET_FORCE_UNROLL`** so compiler budget changes do not silently de-unroll the priority loop.

## Per-leaf residency bound (`k_max_leaf_residency`)

**Carrying out of the joblet lane stalls whenever entry 63 is empty.** Only removing entry 63 carries into the leaf lane. Because `scan_bit_from` wraps inside the leaf, a leaf missing entry 63 returns a lower entry, resets the bias to one past it, and traps the thread in that leaf while other leaves starve. This starved 15 of 24 runs of `bm_fairness_one_subtree`; see [bulk_steal.md](bulk_steal.md#residency-bias-interaction).

**`m_descent_residency` counts removals in the current leaf.** After `k_max_leaf_residency` (128) removals in one leaf, the advance sets the joblet lane to 63 before adding 1 (`(entry_index | 63) + 1`), forcing a carry regardless of occupancy. Starvation drops from 15 of 24 runs to 0 of 24.

Five design details of `m_descent_residency`:

* **Count removals per leaf, not globally.** The drain resets the counter when the bias starts at joblet lane 0 (after a carry or forced step). A global counter phase-locks with a population that contains one short leaf and starves the tail of a full leaf on every lap (31 of 120 runs starved on Zen+ vs 0 of 120 with per-leaf counting). Per-leaf counting also improves aliased `task_cv` 5x to 22x on Zen+ (0.125 to 0.0057).
* **Do not step on leaf wrap.** Under aliasing, a wrap means another thread took the higher bits, not that the leaf is done. Stepping on wrap slowed aliased `bm_fairness_one_subtree` from 5.57ns to 16.0ns and raised lost reservations 40x; see [leaf_lane_stepping_variants.md](../graveyard/leaf_lane_stepping_variants.md).
* **Increment at the drain head, test at the tail.** The head overlaps with mask loads and the reservation; counting at the tail slowed `bm_remove_hit` by 4.9% to 8.0%.
* **Keep `m_descent_residency` in its own field, not in upper bits of the bias.** Packing it into bits 18+ forced advancing the bias to load the old bias first, slowing `bm_remove_hit` by 13.2% to 14.7%.
* **Step via `(entry_index | 63) + 1`, not `entry_index + 1 + 64`.** Adding 64 enters the next leaf mid-way and breaks drain order.

128 and 1024 measure identically on every row; 128 gives tighter fairness.
