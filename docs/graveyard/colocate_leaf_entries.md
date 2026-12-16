# Place Each Leaf's Joblet Entries Beside the Leaf

## Purpose

A removal reads its pointer from `m_joblets`, a flat array after the leaves in the tree's single allocation. If the tree places each leaf's 64 entries beside the leaf, the descent computes the entry address directly from the leaf pointer. That skips the `m_joblets` base load and puts the leaf and its entries on the same page to cut steal TLB misses. The risk is that leaves spread across more pages and take TLB misses instead.

## Entry Base Load Cost

[The growth experiment](void_pointers_and_growable_tree.md) added one dependent load before every entry access on M1 and slowed no removal row. Therefore, the removal of one base load saves no measurable time.

## TLB Miss Measurements

We measured Zen+ (4KB pages) with AMD uProf on `bm_task_graph` at weight 0 vs `bm_tbb_q_graph_dag`. `per_thread_queue_t` has no tree, so its misses show caller node traffic alone. Each cell gives the sum over all cores per node from one process:

| shape, threads | joblet: L1 DTLB miss / page walk | queue: L1 DTLB miss / page walk |
| --- | ---: | ---: |
| `stencil`, 1 | 0.018 / 0.0015 | 0.021 / 0.0021 |
| `random`, 1 | 0.019 / 0.0018 | 0.022 / 0.0020 |
| `stencil`, 16 | 0.335 / 0.032 | 0.769 / 0.044 |
| `random`, 16 | 0.884 / 0.093 | 0.955 / 0.091 |
| `stencil`, 32 | 0.686 / 0.148 | no data |
| `random`, 32 | 1.819 / 0.394 | 2.397 / 0.362 |

**joblet takes fewer L1 DTLB misses than the queue in every cell, and page walks stay within 0.033 per node of the queue.** At 16 subtrees, leaves and entries span ~160 pages (~640 at `k_max_subtrees`), which fits inside Zen+'s 1536-entry L2 DTLB. Even on `random` at 32 threads, 1.82 L1 misses and 0.39 page walks per node are small against 8917 team cycles per node. The 32-thread `stencil` queue run hit its 624ns/node slow mode, so the table omits it.

Counter events: `PMCx045` mask 0F (L1 miss / L2 hit), `PMCx045` mask F0 (L1+L2 miss), `PMCx046` mask 03 (data page walk), cycles, instructions, and `PMCx041` mask 01. A 256MB pointer chase verified the counters with 3.58M walks and 3.58M L2 misses. The test uses the same AMD uProf recipe as [two_step_removal.md](two_step_removal.md) with `--benchmark_min_time=3` and 32769 nodes per traversal.

## Conditions to Reconsider

Reconsider this layout for a CPU whose L2 DTLB holds fewer pages than the tree. Also reconsider it if a profile shows the `m_joblets` load on the critical path of removal.
