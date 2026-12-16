# Bulk Steal

When N consumers steal from one producer, all N contend on the same leaf work mask with N read-modify-writes, and all but one fail (`bm_scaling_steal`). Under contention, a thief now takes up to `k_bulk_steal_max_joblets` (32) joblets from one victim leaf in a single `fetch_and`, returns one joblet, and seats the rest in its own subtree.

Only `try_remove_from_root` calls `try_bulk_steal_from_subtree` and `seat_stolen_joblets`, so local removals and adds pay zero overhead (all non-stealing rows stay within 0.4%).

## Why stolen joblets seat in the thief's subtree

Migrated joblets stay in the tree at their original priority instead of in the thief's thread context:

* Work stays reachable if the thief stops its `try_remove` loop.
* Strict global priority order holds if higher-priority work arrives.
* Other thieves can steal from the thief's subtree, spreading a single-subtree batch across the tree. On `bm_fairness_one_subtree` (2048 joblets in one subtree, 8 threads), throughput jumps from 7.3e7 to 4.6e8 items/s and `thread_cv` drops from 2.22 to 0.15.

Bulk stealing reuses [single-bit reservation](reservation_memory_order.md) for a mask of bits and `publish_work_masks` for seating (any joblets that do not fit in the thief's subtree are republished in place in the victim leaf).

## Residency bias interaction

Initially, bulk stealing caused `bm_fairness_one_subtree` (2048 resident, 4 in flight) to fail coverage on 15 of 24 runs at 8 threads. Because bulk steals take wrapping runs of 32 bits, they frequently removed entry 63 from a leaf, stopping the victim's descent bias from carrying into the next leaf. Adding `m_descent_residency` dropped coverage failure to 0 of 24 runs; see [descent_bias.md](descent_bias.md#per-leaf-residency-bound-k_max_leaf_residency).

## Gates and thresholds

Five gates control when bulk stealing runs:

* **`m_bulk_steal_armed`:** set after a lost reservation on a contended leaf and cleared after one bulk steal. Without contention, bulk stealing adds seating overhead (-6.7% at 1 consumer); arming on a lost reservation recovers the 1-consumer cost.
* **`k_bulk_steal_min_leaves` (8):** checked on the victim's subtree mask. Stolen joblets are invisible until seated, so bulk stealing the last few leaves starves other thieves. Threshold 8 keeps weight-0 `bm_scaling_stream` flat (-2.3% to +2.9%) while retaining two-thirds of the steal gain.
* **`k_bulk_steal_min_joblets` (8):** checked on the leaf mask to skip sparse leaves where single removal is cheaper (preventing a 17% loss at 2 to 3 consumers). Refusal does not disarm `m_bulk_steal_armed`; see [bulk_steal_tuning_variants.md](../graveyard/bulk_steal_tuning_variants.md#disarm-bulk-steal-on-refusal).
* **`k_bulk_steal_max_joblets` (32):** caps the batch for fairness so thieves still visit the victim.
* **`victim != own_subtree` and `!has_spilled_work()`:** the root scan reloads the full root mask when it drops a priority, so testing `victim != own_subtree` eliminates 78% of self-steal calls (see [single_priority_root_scan.md](../graveyard/single_priority_root_scan.md)). Standing down when spilled work exists keeps freed victim entries available for spilled joblets.

Rejected variants live in [bulk_steal_tuning_variants.md](../graveyard/bulk_steal_tuning_variants.md).

## Measurements

Best of four interleaved rounds on M1 Max against the tree without bulk stealing:

| row | change |
| --- | --- |
| `bm_fairness_one_subtree` (2048 resident in one subtree) | +60% to +520% at 4 and 8 threads, `thread_cv` 2.22 -> 0.15 |
| `bm_fork_join` | +7.7% to +33.8% at 4 and 8 threads, flat at 1 |
| `bm_scaling_steal`, 3 to 7 consumers | +11% to +24% |
| `bm_scaling_steal`, 2 consumers | -24% |
| `bm_scaling_steal`, 1 consumer | -4% |
| `bm_scaling_stream`, weight 0 | flat (-2.3% to +2.9%) |
| `bm_scaling_burst`, `bm_task_graph`, `bm_fairness` | flat |
| every non-stealing row | flat within 0.4% |
