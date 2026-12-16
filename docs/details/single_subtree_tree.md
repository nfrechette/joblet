# Single-Subtree Tree

Setting `k_topology` to `single_subtree` builds a two-level tree: leaf and subtree. It fits workloads where one consumer drains work from many producers (such as a render thread) and targets where multiple subtrees add no benefit. The default, `single_domain`, is a three-level tree, and `multi_domain` builds a four-level tree; see [multi_domain_tree.md](multi_domain_tree.md).

## What the setting removes

`k_max_subtrees` is 1 and the root level disappears:

* The root work masks, both spilled-subtree masks, and the free-subtree mask become empty types with distinct tags so `JOBLET_NO_UNIQUE_ADDRESS` gives them zero size and alignment 1. Members of the default tree keep their offsets.
* The single subtree sits inline at the start of the tree object as `m_inline_subtree`, and `m_subtrees` points to it so loops over subtrees need no change. The heap payload holds only leaf nodes and the joblet array, and the destructor frees the leaf-node buffer.
* The tree clamps any requested subtree count above 1 to 1 to prevent silent corruption.
* The descent bias uses a 0-bit subtree lane. `bias_layout_t` takes the tree's subtree count, so carries out of the leaf lane overflow above all lanes and the subtree lane evaluates to 0 at compile time.
* Every function that accesses a root member carries `requires (!joblet_impl::k_is_single_subtree<settings_t>)`, so explicit instantiation of a single-subtree tree omits them. `get_subtree` and `subtree_index_of` fold the index to constant 0, and the packed descent unpacks it as 0.

## What each path does

* **Publish:** an add stops after the subtree `fetch_or` and ignores its return value.
* **Clear:** a clear that finds new work restores the subtree bit and stops, because subtree masks sit at the top of the tree. [Unconditional parent writes](work_mask_invariant.md#unconditional-parent-writes) still hold one level lower.
* **Local walk:** it checks the four subtree masks and jumps to the spill test if all are empty. On Zen+ at v3, that compiles to four loads from fixed offsets of `this` and a jump.
* **Local drain miss:** it jumps to `try_remove_from_priorities`, which drains each lower priority through the root-scan drain and ends at the spill lists. This step is mandatory: deferred leaf clears intentionally leave a subtree bit set over an empty leaf, so an uncontended call can miss in the drain and must continue to lower priorities. Returning immediately on a miss would break [the miss and parking guarantee](miss_and_parking_guarantee.md).
* **Masked removal:** it ignores the steal mask because every context owns subtree 0. The search checks the subtree masks selected by the priority mask and jumps to the drain, with no root walk and no held test. If only spilled work matches, it jumps to `try_remove_masked_spilled`. A drain miss ends the call, just as in a rooted tree.
* **Full tree:** a full subtree is a full tree, so an add with an empty cache goes straight to eviction and spill with no borrow scan.
* **Spill lists:** the subtree's spill counts replace both spilled-subtree masks, because a 1-bit mask beside those counts adds no information. A push increments the counts before the push, and readers (`has_spilled_work`, `contains_below`, boost, and starved removal) read them directly; see [spill_list.md](spill_list.md#per-subtree-spill-counts-and-masks).
* **Boost and starved removal:** both walk subtree 0 without a root mask. The resident half of a starved turn drains the served priority or calls `try_remove_from_priorities` from it, using the priority's cursor in the context as in a rooted tree.

## Verification

`joblet/codegen/joblet_codegen_single_subtree.cpp` instantiates this tree, and `joblet_codegen_tail_calls` checks its object alongside the default tree. `add`, `try_remove`, masked `try_remove`, `drain_local`, and `try_remove_spilled_joblet_on_miss` stay frameless and end in tail jumps on Win64 at v3 and on AArch64. Unit tests live in `test_joblet_tree_single_subtree.cpp` and run across all nine setting variants. GenMC runs `test_single_subtree.cpp` in three configurations plus five rooted-tree tests rebuilt for it. See [benchmarks/topology.md](../benchmarks/topology.md) for benchmark rows and commands.
