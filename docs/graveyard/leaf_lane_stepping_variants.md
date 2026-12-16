# Four leaf lane step variants

The descent bias advances its leaf lane only on carry out of entry 63. A leaf without entry 63 can hold a thread in that leaf forever. The library solves this problem with `m_descent_residency` in the context; see [descent_bias.md](../details/descent_bias.md#per-leaf-residency-bound-k_max_leaf_residency).

We tested four alternatives. All four solve the stuck-leaf problem, but each fails on another metric. We measured these variants against an earlier global removal counter before we changed `m_descent_residency` to count removals within one leaf (to fix starvation on static populations). We did not re-test these four variants on static populations.

Unless stated otherwise, all numbers below come from the aliased cell of `bm_fairness_one_subtree` (8 threads on 1 subtree, 2048 resident joblets).

## Step the leaf lane when the joblet scan wraps

This variant steps the leaf lane whenever `scan_bit_from` wraps. It fixes the stuck-leaf problem (0 failed runs of 24, down from 15).

However, it slows removals from 5.57ns to 16.0ns and multiplies lost reservations by 40x (0.011 to 0.465 per removal). Wraps happen on only 1.1% of removals. A 1.1% event cannot cause a 3x slowdown by its direct cost, so the trigger itself is wrong.

A wrap has two meanings. When a thread is alone in a leaf, a wrap means the thread finished the leaf. In a shared leaf, a wrap means another thread took the entries above it. This trigger moves a thread out of a contended leaf and into another occupied leaf. The library counter fires at a similar rate (0.78% vs 1.1%) yet costs -9.4% instead of -200% because a counter has no correlation with contention.

We ruled out two other causes:
* It is not a cascade, because the wrap rate stays at 1.1%.
* It does not depend on a zeroed joblet lane, because a variant that keeps the joblet lane still measures 16.5ns against 16.0ns.

## Increment the bias by one per descent

This variant uses `context.m_descent_bias += 1` instead of `= entry_index + 1`. Every entry becomes lowest once every 64 descents, so no leaf can hold a thread forever. It fixes coverage completely (0 of 24 failed runs, all 0.00%).

It beats the library on every uncontended row because the bias update leaves the dependency chain of the reservation:
* `bm_remove_hit`: -1.6% to -8.9%
* `bm_remove_miss`: -0.1%
* `bm_add_remove_pair`: -0.5% and -1.0%
* `bm_remove_steal`: -0.8%

On aliased cells, it slows by 11.5x, from 5.17ns to 59.66ns per operation. `task_cv` rises from 2.09e-3 to 2.78, while coverage stays at 0.00%.

A partially full subtree creates empty lane space. 2048 joblets fill 32 of 64 leaves (`0x00000000FFFFFFFF`). A bias that increments by one spends half its time above leaf 31, where `scan_bit_from` wraps directly to leaf 0. Eight threads collapse onto three distinct leaves, with six threads on leaf 0, instead of eight separate leaves. In contrast, `entry_index + 1` never enters empty lane space because it always starts from a leaf that just held work.

Two fixes failed:
* A Fibonacci hash on the initial seeds changed nothing (0.206 lost reservations per removal vs 0.202).
* A variant that anchors the leaf lane and increments only the joblet lane recovered only to 9.17ns (7 distinct leaves, 0.043 lost per removal, still 1.64x slower). When threads do not skip holes made by other threads, threads in one leaf move forward together and collide.

## Fold the count into the spare bits of the bias

Lane reads shift and mask out bits 18 and above. This variant stores the residency count in those spare bits. It keeps one load/store word and saves three instructions (150 vs 153).

However, it runs slower: 14.7% and 13.2% overhead on `bm_remove_hit`, compared to 8.5% and 7.6% for the library. An update to the combined word must read the old bias before it stores the new value, whereas `entry_index + 1` needs no prior load. That tail is dependency-bound, not instruction-bound.

## Add 64 instead of a mask to step the leaf lane

`entry_index + 1 + 64` saves one instruction over `(entry_index | 63) + 1` and needs no live mask.

However, it keeps the old joblet lane, so the thread enters the next leaf at a non-zero offset. That breaks FIFO drain order and fails three checks in `test_joblet_tree_spill_order`. The new leaf must start at joblet lane 0, which the mask form guarantees.
