# Benchmarks: one operation

This document measures what one operation costs on one thread. It covers the bare structure, dispatch overhead, a batch add, a remove-and-add pair, and the overflow paths of a full tree. Each question has one subsection per machine and one subsection that compares both machines.

See [benchmark.md](../benchmark.md) for how to read a cell. The platform documents describe each machine: [the M1 Max](../benchmark_m1_max.md#the-machine) and [Zen+](../benchmark_zen_plus.md#the-machine). Those documents also measure the cost of an atomic read-modify-write, which causes most differences between the two machines: [the M1](../benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough) and [Zen+](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document). **Do not compare a number in one machine's subsection with a number in the other's.**

| question | M1 Max | Zen+ |
|---|---|---|
| [The structure on its own](#the-structure-on-its-own) | [joblet leads their default descent 9.60 to 12.31ns](#m1-max-structure) | [9.81 to 14.36ns](#zen-structure) |
| [What a caller pays](#what-a-caller-pays) | [joblet leads every `execute_hit` column](#m1-max-caller-pays) | [the same, by more](#zen-caller-pays) |
| [A run of adds at once](#a-run-of-adds-at-once) | [`run 1` costs 23% over a single add](#m1-max-batch-add) | [149%](#zen-batch-add) |
| [What an add costs as the subtree fills](#what-an-add-costs-as-the-subtree-fills) | [flat](#m1-max-add-occupancy) | [flat](#zen-add-occupancy) |
| [When the tree is full](#when-the-tree-is-full) | [the worst path is 2.36x an add](#m1-max-overflow) | [5.66x](#zen-overflow) |
| [Their tree size under load](#their-tree-size-under-load) | [joblet leads their best size by 2.19x](#m1-max-their-tree-size) | [2.52x](#zen-their-tree-size) |
| [How long a full subtree lasts](#how-long-a-full-subtree-lasts) | [39.3us empty, 2.0ms at weight 256](#m1-max-full-subtree) | [41.8us, 3.2ms](#zen-full-subtree) |

## The structure on its own

**Result: joblet leads the descent at the Work Contracts default size on both machines. Its empty poll stays flat, while Work Contracts moves by 11x to 26x with a compile-time constant.** A plain FIFO queue is faster than the tree on most single-thread rows, and loses that lead when it supports priorities.

All rows run on one thread, report nanoseconds (`best_ns_per_op`), and exclude dispatch. Every structure holds **4096 units of work**, one joblet subtree, so the columns compare equal capacities. Work Contracts exposes `signal_set` publicly and measures it without callables, which matches joblet's `bm_add` and `bm_remove_hit`. The hit and miss rows use the highest priority, which every arm supports; see [What priorities cost](priorities.md#what-priorities-cost) for the lowest priority. One command fills all cells: joblet and the queues pivot on `priority` (read `priority 0`), Work Contracts pivots on `subtree`, and rows without a sweep key appear in `(no sweep)`.

### What the atomics rows count

The two atomics rows come from source inspection, not measurement, so both machines share the same values. They count atomic read-modify-writes over one publish or removal on each arm; atomic loads and plain stores do not count.

- **joblet's publish** issues one `fetch_add` on the leaf work mask. When a leaf transitions from empty to occupied, it adds a subtree `fetch_or`. When a subtree does the same, it adds a root `fetch_or`, for a total of 3. The add uses an entry from the context's free entry cache, so entry allocation costs no atomic. A cache refill uses one `fetch_and` for `k_num_cached_free_entries` (8 entries), or one atomic per eight adds.
- **joblet's removal** issues one `fetch_and` to clear the entry's bit in the leaf work mask. That write is the reservation itself; see [work_mask_invariant.md](../details/work_mask_invariant.md). An empty leaf adds a subtree `fetch_and`, and an empty subtree adds a root `fetch_and`. The removal puts the entry in the free entry cache, so release costs no atomic. When a drain moves to a new leaf, it returns the cached entries in one `fetch_or`, one atomic per leaf.
- **The first three queue columns use one container**: a `tbb::concurrent_queue` push issues one `fetch_add` on the shared ticket counter and one on the tail counter of one of eight micro-queues. One push in 32 also allocates a page under a spin mutex. A pop claims its ticket with a compare-exchange and commits with a plain release store, so it issues 1 read-modify-write against 2 for push.
- **`q masked` adds joblet's cascade one level shallower**: each push issues a `fetch_add` on the queue's count, and a `fetch_or` on the priority's mask when the count starts at zero. Each pop issues a `fetch_sub` on the count. The pop that empties a queue leaves the mask set; a later pop that sees an empty queue clears the bit. Thus joblet clears on the removal that empties the leaf, while `masked` clears on a later miss.
- **The task arm has no fixed count**: `spawn` binds the context, pushes to the slot's deque, and advertises work to the arena. That last step issues an atomic or wakes a thread, based on pool state.
- **Each removal column can retry, while publish columns cannot.** A reservation can fail and require another read-modify-write. A `fetch_or` or `fetch_add` always succeeds. The row counts only the successful attempt.

**joblet ties the lowest publish count in the table**, along with `wc 64` and `wc chart`, but does not tie the lowest removal count. A queue has no parent mask to clear, so its removal count stays at 1, while joblet stays at 1 only while the leaf remains occupied. That conditional work lets joblet serve four priorities across the whole tree in a bounded scan. When two rows share the same atomic count but differ in time, another factor causes the gap.

### M1 Max: structure
<!-- machine: benchmark_m1_max.md -->

|  | joblet | q shared | q thread | q prio | q masked | tbb task | wc 64 | wc 512, default | wc 2048 | wc 8192 | wc chart |
|---|---|---|---|---|---|---|---|---|---|---|---|
| trees per 4096 capacity | 1 subtree | n/a, unbounded |  |  |  |  | 64 | 8 | 2 | 1 | 4096, over 262144 |
| atomics per publish | **1**, 3 on transition, and one a refill | 2 | 2 | 2 | 3, 4 on transition | see above | **1** | 2 | 3 | 4 | **1** |
| atomics per removal | **1**, 3 on transition, and one a leaf change | **1** | **1** | **1** | 2, and a third on a later miss | n/a | **1** | 2 | 3 | 4 | **1** |
| `add` / `set` / `push` / `submit` | 7.14 | 8.67 | 8.67 | 8.67 | 9.95 | 12.76 | 6.71 | 6.79 | 7.10 | 9.28 | **6.57** |
| `remove_hit` / `select_hit` / `pop_hit` | 9.60 | **7.93** | 8.12 | 8.24 | 9.60 | n/a | 8.71 | 12.31 | 20.81 | 26.65 | 8.38 |
| `remove_miss` / `execute_miss` / `pop_miss` | 5.49 | **0.85** | 7.63 | 33.39 | 9.50 | n/a | 87.57 | 22.34 | 12.00 | 3.40 | 6432 |

```
bench/report.py --filter 'bm_(add|remove_hit|remove_miss|wc_set|wc_select_hit|wc_execute_miss|tbb_q_push|tbb_q_pop_hit|tbb_q_pop_miss|tbb_task_submit)/' \
    --cols priority,subtree,queues --rounds 3
```

**Work Contracts trades hit cost against miss cost; joblet stays flat.** Each level of a Work Contracts tree adds one atomic on `set`, because `set` increments a counter in every parent lane. As tree depth grows, `set` rises from about 6.8ns to 9.3ns, and `select` rises from 8.7ns to 26.7ns. Shallower trees require more trees per group, and `select` scans every tree before it reports empty. Over the same span, miss time drops from 87.7ns to 3.4ns, a 26x spread from one compile-time constant. joblet uses one bit per child instead of a counter, so 64 children fit in one word against 4 or 8 in Work Contracts. Thus 4096 joblets fit in two mask levels instead of four, and a parent bit changes only when a leaf transitions between empty and occupied.

**At the Work Contracts default size, joblet leads the descent 9.6ns to 12.3ns and leads the miss by 4.1x.** joblet beats both deeper settings and trails only `subtree:64` at 8.7ns, which needs 64 trees for 4096 slots and pays 87.7ns on a miss. A caller with workers that poll before they park must choose between fast hits and fast misses.

**joblet's miss stays flat, but depth-3 Work Contracts beats it 3.4ns to 5.5ns with one tree.** Two factors cause that gap, neither of which is tree shape:

- **Four priorities at two levels.** An empty `try_remove` loads the subtree mask and root mask once per priority, plus a relaxed load of the spill counter: eight acquire loads against one. The root scan does not run because the loop already read all four root masks. Those four masks sit on four cache lines; with one priority active, the other three lines stay shared and clean.
- **Acquire loads against relaxed loads.** `signal_tree::select` uses relaxed loads and pays `acq_rel` only on the compare-exchange that claims a signal, which a miss skips. On this core, `ldapr` pipelines worse than `ldr`. joblet keeps acquire loads because the scan enforces the rule that a set bit may lie while a cleared bit may not.

**The `wc chart` column shows both extremes.** Its `select` hits in 8.41ns, matching `wc 64`, because it has depth zero: one atomic and one bit scan. Its miss takes **6.4us**, 73x the slowest of the other four sizes and over 1000x joblet's miss. A group stores a flat vector of trees with no index above them, so `select` walks every tree to prove the group is empty. Their published chart hides this cost because its workload reschedules every signal and never empties.

**`wc 64` `set` is bimodal**: across sessions it measures between 3.9ns and 6.8ns, while staying in one mode within a session. It has no variance flag here; read it as a range. `wc chart` has the same depth and atomic count and does not show this split.

**Add is the one row where joblet trails Work Contracts, by 7%**: 7.2ns against 6.8ns at depth 0 and 6.9ns at default depth. joblet leads at depth 3, 7.2ns against 9.3ns. Work Contracts allocates a contract slot once in `create_contract`, while joblet allocates an entry on each add, amortized by the free entry cache to one `fetch_and` in eight adds.

**A plain FIFO queue beats the tree on every single-thread row except add**: 1.2x on hit and 6.5x on miss. A push increments a tail counter and stores, and an empty `try_pop` compares two counters. That queue has no priorities, no thread-local home, and no capacity bound. **Those features remove the lead.** Four priorities raise pop from 8.24ns to 31.92ns at the lowest priority (against joblet's 9.60ns) and raise miss from 0.85ns to 33.39ns (against 5.49ns). A per-thread queue pays O(queues) on a miss, 7.63ns at eight queues. The `masked` policy puts joblet's index over the queues and misses in 9.50ns. The queue's advantage comes from the absence of the tree's features, not from its implementation.

### Zen+: structure
<!-- machine: benchmark_zen_plus.md -->

|  | joblet | q shared | q thread | q prio | q masked | tbb task | wc 64 | wc 512, default | wc 2048 | wc 8192 | wc chart |
|---|---|---|---|---|---|---|---|---|---|---|---|
| trees per 4096 capacity | 1 subtree | n/a, unbounded |  |  |  |  | 64 | 8 | 2 | 1 | 4096, over 262144 |
| atomics per publish | **1**, 3 on transition, and one a refill | 2 | 2 | 2 | 3, 4 on transition | see above | **1** | 2 | 3 | 4 | **1** |
| atomics per removal | **1**, 3 on transition, and one a leaf change | **1** | **1** | **1** | 2, and a third on a later miss | n/a | **1** | 2 | 3 | 4 | **1** |
| `add` / `set` / `push` / `submit` | 8.84 | 14.45~[17.29] | 16.11~[21.34] | 15.14~[18.16] | 22.41~[26.86] | 27.73 | **7.03** | 12.74~[13.82] | 19.34~[20.36] | 26.03 | 7.15 |
| `remove_hit` / `select_hit` / `pop_hit` | 9.81 | 8.15~[9.23] | 8.74 | 115.2~[132.0] | 17.14~[18.07] | n/a | 6.35 | 14.36 | 27.88 | 38.23 | **6.25** |
| `remove_miss` / `execute_miss` / `pop_miss` | 2.39 | **0.8789** | 33.11 | 244.9 | 11.62 | n/a | 100.0 | 57.86 | 14.16 | 9.13~[9.86] | 6343 |

```
bench/report.py --filter 'bm_(add|remove_hit|remove_miss|wc_set|wc_select_hit|wc_execute_miss|tbb_q_push|tbb_q_pop_hit|tbb_q_pop_miss|tbb_task_submit)/' \
    --cols priority,subtree,queues --rounds 3
```

**joblet's `add` measures 8.79ns to 8.84ns at every priority, with no variance flag.** [The caller table](#zen-caller-pays) measures the same 8.79ns to 8.84ns with no flag.

**joblet leads the descent at the Work Contracts default size by 1.46x**, 9.81ns against 14.36ns. joblet measures 9.77ns to 9.81ns at every priority because the drain split removed the stack frame from a removal. joblet beats three of the five `select_hit` columns and trails only the two depth-zero columns: `subtree:64` at 6.35ns and `wc chart` at 6.25ns.

**The empty poll shows a larger gap.** joblet stays at 2.39ns regardless of tree state. Work Contracts spans 9.13ns to 100.0ns across four compile-time sizes, an 11.0x spread, and trails joblet by 41.8x at its fastest hit setting. A scan of every tree in a group costs more when atomics are expensive.

**On Zen+, the extra atomic in `q masked` saves a scan that costs 21x more.** `q masked` hits in 17.14~[18.07]ns against 115.2~[132.0]ns for `per_priority`, while pushes cost 22.41~[26.86]ns against 15.14~[18.16]ns. **Its `pop_miss` takes 11.62ns against 244.9ns for `per_priority`**, a 21.1x gain. `per_priority` probes every queue at all four priorities, while `masked` loads one mask per priority. An expensive atomic penalizes the scan far more than the index.

**`wc chart` is again three orders of magnitude slower on a miss**, 6343ns, for the reason given in [the M1 subsection](#m1-max-structure). That miss cost comes from the same flat layout that gives the fastest `select_hit` at 6.25ns.

### Both machines: structure

- **joblet leads the descent at the Work Contracts default size on both machines**: [9.60ns against 12.31ns](#m1-max-structure) (1.28x) on the M1 Max, and [9.81ns against 14.36ns](#zen-structure) (1.46x) on Zen+. The drain split increased the Zen+ margin.
- **The Work Contracts miss moves with tree size on both machines**, by [26x](#m1-max-structure) and [11.0x](#zen-structure), while joblet stays flat. Deeper Work Contracts trees cost more on Zen+, where each level adds an atomic at about 6.5ns.
- **The empty poll (`bm_remove_miss`) uses no read-modify-write and stays flat on both machines**: [5.49ns on the M1 Max](#m1-max-structure) and [2.39ns on Zen+](#zen-structure). On Zen+, the frameless removal keeps `bm_remove_hit` flat across priorities.
- **An index over the queues cuts miss time on both machines**: `masked` beats `per_priority` by [3.5x on the M1 Max](#m1-max-structure) and [21.1x on Zen+](#zen-structure). Expensive atomics make the linear scan costlier.

## What a caller pays

**Result: joblet leads every `execute_hit` column on both machines.** Its dispatch is one indirect call, while Work Contracts `execute` adds the contract state machine. The Work Contracts depth curve and the `wc chart` walk appear again in the pair rows.

All rows run on one thread and include dispatch on every arm. The pair rows sweep `resident` at `63` (other work resident) and `0` (structure empty). \* joblet's last two rows repeat the same measurement because every add allocates an entry and every removal frees one; the second row provides a baseline for Work Contracts and TBB task.

**In joblet, an add includes no dispatch**, so `bm_add` repeats the value from the structure table. In Work Contracts, `schedule` differs from `set` because it adds the contract state machine on top of the signal tree.

**`bm_wc_pair` and `bm_wc_create_pair` differ only in slot allocation.** `bm_wc_pair` creates one contract before the timer starts and reschedules it, so it skips slot allocation. `bm_wc_create_pair` creates and destroys a contract on every pair, which is required when a caller cannot hold a handle per work item. **joblet has no slot-reuse mode**: `add` takes an entry from the free mask and `try_remove` returns it, so every joblet row includes storage management. Thus `bm_wc_pair` charges joblet for work that Work Contracts skips, while `bm_wc_create_pair` charges both sides for allocation. Work Contracts creation costs more for three reasons:

- **A second signal tree.** The group tracks free slots in an `available_` set of the same depth, so creation runs a `select` on it. joblet allocates with a bit scan on a leaf it already touches.
- **Three `std::function` assignments** for work, release, and exception callbacks, stored in three vectors by contract ID. These benchmark bodies capture nothing and do not allocate; real callbacks may allocate.
- **Deferred slot release.** Contract destruction sets a release flag and signal. A worker returns the slot to `available_` only when it selects that signal and runs `process_release`. A freed contract therefore requires an extra `execute_next_contract` call that runs no work, which adds a second full descent to each pair.

**The `resident` parameter means different things on the two arms.** In `bm_wc_create_pair`, resident contracts are created but not scheduled, so they occupy `available_` rather than the signal set. If they were scheduled, the two `execute_next_contract` calls could run a resident contract instead of the benchmark's own contract. Thus joblet compares a leaf that empties against a leaf that stays occupied, while Work Contracts compares a nearly full `available_` set against a nearly empty one.

**Work Contracts fails when full**: `create_contract` returns an invalid contract when `available_` is empty. A joblet tree evicts or spills and never fails an add.

### M1 Max: caller pays
<!-- machine: benchmark_m1_max.md -->

|  | joblet | q shared | q thread | q prio | q masked | tbb task | wc 64 | wc 512, default | wc 2048 | wc 8192 | wc chart |
|---|---|---|---|---|---|---|---|---|---|---|---|
| `dispatch`, the invoke alone | **0.90** | shared with joblet |  |  |  |  | ~4.7, derived |  |  |  |  |
| `remove_hit` + dispatch / `execute_hit` | **10.50** | n/a |  |  |  |  | 13.26 | 19.23 | 22.24 | 26.29 | 13.47 |
| `add` / `schedule` | 7.14 |  |  |  |  |  | 6.92 | **6.84** | 9.09 | 15.08 | 7.13 |
| steal, a structure we do not own | 13.49 | n/a | **9.03** | 13.37 | 15.81 | n/a | n/a, no home tree |  |  |  |  |
| pair, other work resident | 13.06 | **12.61** | 12.63 | 34.20 | 20.10 | 24.58 | 27.89 | 39.41 | 48.26 | 55.87 | 6419 |
| pair, structure empty | 18.92 | **12.63** | 12.65 | 34.30 | 21.16 | 24.58 | 27.91 | 39.41 | 48.26 | 55.89 | 6577 |
| pair, slot allocated per pair | **18.92**\* | n/a |  |  |  | 24.58 | 65.53~[75.18] | 100.2 | 124.0 | 147.9 | 13197 |

```
bench/report.py --filter 'bm_(add|remove_hit|dispatch|remove_steal|add_remove_pair|wc_schedule|wc_execute_hit|wc_pair|wc_create_pair|tbb_q_steal|tbb_q_pair|tbb_task_pair)/' \
    --cols resident,priority,subtree,queues --rounds 3
```

**Dispatch puts joblet ahead on every `execute_hit` column.** Work Contracts `execute` adds about 4.7ns over `select` for `std::function` and contract state, against 0.90ns for joblet dispatch. That margin puts joblet ahead even where `wc 64` has a faster bare descent.

**On `bm_wc_create_pair`, joblet beats the fastest Work Contracts size by 3.5x and the default size by 5.3x.** Creation adds 37.6ns at `subtree:64`, 60.8ns at 512, 75.7ns at 2048, and 92.0ns at 8192 over the slot-reuse pair. A caller that reuses contracts pays 28.0ns, 2.1x joblet's resident pair; a caller that allocates per item pays 66.5ns, 3.4x joblet's empty pair.

**A resident pair costs less than its parts, while an empty structure adds +5.86ns (+45%, 13.06ns to 18.92ns).** `bm_add` (7.14ns), `bm_remove_hit` (9.60ns), and `bm_dispatch` (0.90ns) sum to 17.64ns, so the pair saves 4.58ns (matching the shared queue's 4.9ns overlap) because the free entry cache hands each removed entry directly to the next add. Only indexed arms change between resident and empty: `bm_wc_pair` stays within 0.5% and the three unindexed queues stay within 0.3%, while `masked` moves 5.3%. That 5.86ns swing is the cost of `clear_work_masks` after deferred clear; see [the idea graveyard](../graveyard/two_step_removal.md) for why a two-step removal cannot save it.

**`wc chart` pair cells are three orders of magnitude slower** because `select` walks 4096 trees with no index when the group is sparse (see [the structure subsection](#m1-max-structure)). `schedule` takes 7.17ns, and `execute_next_contract` takes the rest.

### Zen+: caller pays
<!-- machine: benchmark_zen_plus.md -->

|  | joblet | q shared | q thread | q prio | q masked | tbb task | wc 64 | wc 512, default | wc 2048 | wc 8192 | wc chart |
|---|---|---|---|---|---|---|---|---|---|---|---|
| `dispatch`, the invoke alone | **1.42** | shared with joblet |  |  |  |  | ~20, derived |  |  |  |  |
| `remove_hit` + dispatch / `execute_hit` | **11.23** | n/a |  |  |  |  | 23.00~[27.15] | 34.81 | 43.60 | 54.39 | 27.37 |
| `add` / `schedule` | **8.84** |  |  |  |  |  | 12.50 | 20.17 | 27.39 | 32.62 | 13.59 |
| steal, a structure we do not own | 14.11 | n/a | **10.45** | 19.24 | 17.97 | n/a | n/a, no home tree |  |  |  |  |
| pair, other work resident | **14.55~[15.43]** | 25.83 | 24.51 | 134.5 | 38.67 | 51.81 | 37.74~[40.48] | 53.12 | 66.89 | 84.28 | 6169 |
| pair, structure empty | **21.58~[23.68]** | 25.54 | 23.83~[26.27] | 134.0~[143.8] | 45.90 | 51.81 | 37.74~[40.43] | 53.12 | 66.89~[71.73] | 81.88 | 6298 |
| pair, slot allocated per pair | **21.58~[23.68]**\* | n/a |  |  |  | 51.81 | 114.6 | 171.9 | 210.4 | 261.3 | 12719 |

```
bench/report.py --filter 'bm_(add|remove_hit|dispatch|remove_steal|add_remove_pair|wc_schedule|wc_execute_hit|wc_pair|wc_create_pair|tbb_q_steal|tbb_q_pair|tbb_task_pair)/' \
    --cols resident,priority,subtree,queues --rounds 3
```

**joblet leads `execute_hit` at the Work Contracts default size by 3.10x**, 11.23ns against 34.81ns. Work Contracts `execute` adds 16ns to 21ns over `select_hit` across all sizes (16.7, 20.5, 15.7, 16.2, and 21.1ns on `wc chart`), roughly three atomics for claim, run, and release. joblet's `bm_dispatch` takes **1.42ns**, one indirect call with no atomic. joblet leads every `execute_hit` column.

**`bm_wc_create_pair` shows the cost of Work Contracts slot allocation.** Creation runs a `select` on a second signal tree of the same depth: 114.6ns at `subtree:64` against 37.74~[40.43]ns with slot reuse, and 261.3ns against 81.88ns at `subtree:8192`. On this row, joblet leads the fastest Work Contracts size by **5.31x** and the default size by **7.97x**.

**A resident pair costs less than its parts, while an empty structure adds +7.03ns (+48%, 14.55~[15.43]ns to 21.58~[23.68]ns).** `bm_add` (8.84ns), `bm_remove_hit` (9.81ns), and `bm_dispatch` (1.42ns) sum to 20.07ns, so the pair saves ~5.5ns because the free entry cache cancels refill and release atomics across the pair. `masked` also rises (+19%, 38.67ns to 45.90ns), while unindexed queues and Work Contracts stay nearly flat. At 6.5ns per atomic, joblet's empty-structure swing is about one locked write: AMD uProf confirms +27.5 cycles and +35.7 instructions for one subtree `cmpxchg` with zero root writes; see [two_step_removal.md](../graveyard/two_step_removal.md).

**`wc chart` is again three orders of magnitude slower on every row with a miss**: 6298ns on an empty pair and 12719ns on a create pair.

### Both machines: caller pays

- **joblet leads every `execute_hit` column on both machines**: by [1.83x at the default size on the M1 Max](#m1-max-caller-pays) and [3.10x on Zen+](#zen-caller-pays). Work Contracts `execute` adds [4.7ns](#m1-max-caller-pays) on the M1 Max and [16ns to 21ns](#zen-caller-pays) on Zen+ over `select`, which equals three atomics at each machine's price.
- **On `bm_wc_create_pair`, joblet leads by [3.5x and 5.3x on the M1 Max](#m1-max-caller-pays) and by [5.31x and 7.97x on Zen+](#zen-caller-pays).** Work Contracts creation is atomic-bound, so the margin widens on Zen+ where atomics cost more.
- **A resident pair costs less than its parts on both machines**, while an empty structure adds about one atomic after deferred clear: [+5.86ns (+45%) on the M1 Max](#m1-max-caller-pays) and [+7.03ns (+48%) on Zen+](#zen-caller-pays). Only indexed arms (`joblet` and `masked`) pay this empty-structure swing.

## A run of adds at once

**Result: a batch add amortizes cost to about 2ns per joblet on both machines.** A run of 1 costs more than a single add on both: 23% on the M1 Max and 149% on Zen+. Callers with one joblet must use the single add, and on Zen+ a batch needs four joblets to break even.

`add` provides a batch overload that inserts a run of joblets at one priority. `bm_add_batch` sweeps the run length and reports time per joblet, so each cell compares directly with `bm_add` in the last column. All rows run on one thread, one subtree, with no other resident work. One command fills the row: `bm_add_batch` pivots on `run` and `bm_add` pivots on `priority` (`priority 2`). See [batch_add.md](../details/batch_add.md) for how the two atomics and the leaf split work, and [publish_groups.md](publish_groups.md) for what batch add saves on full traversals.

**A batch amortizes more than atomics.** `bm_add_spill` skips entry allocation and both mask writes yet still costs more than an ordinary add on both machines. A batch also amortizes hint decode, the registration guard, the leaf load, and both parent checks. **The plateau is the per-joblet work that cannot batch**: the store into `m_joblets`, the bit scan over the reserved mask, and the load of each caller pointer. A run over 64 joblets splits across multiple leaves, which adds a reservation and publish per extra leaf and is negligible at that length.

### M1 Max: batch add
<!-- machine: benchmark_m1_max.md -->

|  | run 1 | run 2 | run 4 | run 8 | run 16 | run 32 | run 64 | run 128 | run 256 | single add |
|---|---|---|---|---|---|---|---|---|---|---|
| `bm_add_batch` | 8.79 | 4.84 | 2.95 | 2.16 | **1.95** | 1.97 | 2.01 | 2.01 | 1.99 | 7.14 |

```
bench/report.py --filter 'bm_(add_batch/|add/priority:2/)' --cols run,priority --rounds 3 --markdown
```

**`run 1` is the control and costs 23% more than a single add**, 8.79ns against 7.14ns. The free entry cache causes that gap. A single add uses a cached entry and refills with one `fetch_and` in eight adds, averaging **1.125** atomics. **A batch add drains the cache without refill**, so after the first eight entries each call issues **2** atomics. The difference is 0.875 atomics; at [2.20ns per leaf atomic](../benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough), that predicts 1.93ns against 1.71ns measured (13% over). A load from an array of `joblet_t*` instead of a single reference adds a smaller term. **A caller with one joblet must call the single add.**

**The batch saves 45% at `run 2` and 75% at `run 8`, then stays near 2ns per joblet from `run 16` onward.** An atomic count predicts a larger drop: 50% at `run 2`, 87.5% at `run 8`, and 98% at `run 64`, against 45%, 75%, and 77% measured. The atomic model is an upper bound that loosens as the per-joblet plateau dominates. `bm_add_spill` costs [12.12ns](#m1-max-overflow) against 7.18ns.

### Zen+: batch add
<!-- machine: benchmark_zen_plus.md -->

|  | run 1 | run 2 | run 4 | run 8 | run 16 | run 32 | run 64 | run 128 | run 256 | single add |
|---|---|---|---|---|---|---|---|---|---|---|
| `bm_add_batch` | 21.92 | 11.52 | 6.59 | 4.25 | 3.12 | 2.39 | 2.29 | 2.29 | **2.25** | 8.79 |

```
bench/report.py --filter 'bm_(add_batch/|add/priority:2/)' --cols run,priority --rounds 3 --markdown
```

No cell is flagged, and the last three cells sit within one clock tick of each other. The row measures a short region, and the harness reads the caller's tree before the timer starts; see [What this machine does to a number](../benchmark_zen_plus.md#what-this-machine-does-to-a-number).

**`run 1` is the control and costs 149% more than a single add**: 21.97ns against 8.84ns (2.49x). Both paths use a cached entry and issue one read-modify-write, so [the atomic model](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document) does not explain a gap of 2.5 atomics. **The row shows the cost and points to the cause.** The loop adds 2048 joblets to one subtree while the hint moves only on removal, so 97% of adds outrun the hint and enter the scan. The batch add reaches that scan through an out-of-line call to `add_batch_to_full_leaf`, whereas the single add inlines the scan. **On Win64, that call cannot tail-jump**: the batch add passes eight arguments against four register parameters, so it keeps a stack frame and saves eight registers.

**A higher ISA level shrank the gap but did not close it.** The batch path uses `POPCNT` and the single add does not, so `-isa v3` cut `run 1` by 12.3% against 7.3% for the single add.

**Against its own control, the row follows the atomic model.** One atomic per run predicts cuts of 50% at `run 2`, 75% at `run 4`, and 87.5% at `run 8`. Against 21.97ns at `run 1`, the batch measures 47.3%, 69.8%, and 80.7%.

**Against the single add, `run 2` is 31% slower**, and `run 4` saves 24.9%. The high `run 1` control causes that break-even point, not the batch loop.

**At `run 64`, the batch saves 89.8% and settles at 2.25ns to 2.29ns per joblet.** That cost is far below one read-modify-write on Zen+, so both atomics amortize away. `bm_add_spill` costs [37.40ns](#zen-overflow) against 8.84ns.

### Both machines: batch add

- **`run 1` costs more than a single add on both machines**: [+23% on the M1 Max](#m1-max-batch-add), explained to 13% by the free entry cache, and [+149% on Zen+](#zen-batch-add), caused by the out-of-line Win64 call frame. That is the largest single-thread disagreement between the two machines.
- **Thus `run 2` saves time on the M1 Max (-32%) and adds time on Zen+ (+31%).** On Zen+, `run 4` saves 24.9%. The control cost causes the difference, not the batch loop.
- **The plateau is near 2ns per joblet on both machines**, [1.99ns](#m1-max-batch-add) and [2.25ns](#zen-batch-add). Against its own control, the curve follows the atomic model on both machines as an upper bound.

## What an add costs as the subtree fills

**Result: add cost stays flat on both machines to the resolution of the clock.** An allocation that takes a leaf's last entry does not clear the leaf's bit in `free_leaf_mask`, and the scan probes from that choice do not accumulate as the subtree fills.

Other rows run on an almost empty or completely full subtree. This row adds a batch of 256 joblets into a subtree that already holds `resident` joblets, then removes the batch outside the timer. Each cell is the mean of those 256 adds at one fill level; 3584 is the highest fill that keeps the batch inside one subtree. All cells report `best_ns_per_op` at `normal` priority on one thread.

**This row tests whether stale `free_leaf_mask` bits accumulate.** A set bit over a full leaf forces a later scan to probe that leaf. The cost does not grow with occupancy because each scan clears every stale bit it probes, so a subtree pays at most one 64-probe sweep across all adds that follow; see [free_mask_invariant.md](../details/free_mask_invariant.md).

**This row also shows the cost of the allocation hint.** An add checks the hinted leaf before any parent mask, and adds do not advance the hint. Once that leaf fills, every later add in the 256-item batch misses the hint and enters the scan, where the extra load hides behind the scan. The hint pays off when removals and adds alternate.

### M1 Max: add occupancy
<!-- machine: benchmark_m1_max.md -->

| resident, of 4096 | 0 | 1024 | 2048 | 3072 | 3584 |
|---|---|---|---|---|---|
| `bm_add_occupancy` | 6.84 | 7.00 | 7.00 | 6.84 | 6.84 |

```
bench/report.py --filter 'bm_add_occupancy/' --cols resident --rounds 3
```

The five cells take two values separated by one clock tick. `steady_clock` ticks at 41.67ns, so one tick over 256 operations is 0.163ns, which matches the 0.16ns gap between 6.84ns and 7.00ns. `bm_add` confirms this over a longer run where 64 of 2048 adds hit the hint.

### Zen+: add occupancy
<!-- machine: benchmark_zen_plus.md -->

| resident, of 4096 | 0 | 1024 | 2048 | 3072 | 3584 |
|---|---|---|---|---|---|
| `bm_add_occupancy` | 8.20 | 7.81~[8.59] | 8.59 | 7.81~[8.59] | 7.42~[8.59] |

```
bench/report.py --filter 'bm_add_occupancy/' --cols resident --rounds 3
```

The five cells span 7.42ns to 8.59ns with three cells flagged. On Windows, `steady_clock` uses QPC with a 100ns tick, which is 0.391ns per operation over 256 adds, so the whole spread is within three ticks.

**Even with a more expensive atomic, the row stays flat.** A clear of `free_leaf_mask` on allocation would add one read-modify-write, about three quarters of this 8.20ns add (against one fifth on the M1 Max). That makes the previously measured 37% penalty from eager clear a lower bound on Zen+.

### Both machines: add occupancy

- **Flat on both machines**, within clock resolution: [0.163ns per tick on the M1 Max](#m1-max-add-occupancy) and [0.391ns per tick on Zen+](#zen-add-occupancy). Neither sweep shows a trend with fill level.

## When the tree is full

**Result: an add never fails when full; it only takes a slower path.** The slowest of the three overflow paths costs 2.36x an ordinary add on the M1 Max and 5.66x on Zen+.

These rows measure borrow, eviction, and spill in joblet only. The `n/a` columns reflect the design trade-off: `work_contract_group` has a fixed capacity and returns an invalid contract when full, while a queue is unbounded, so neither has an overflow path. The four rows do not sweep an axis and appear under `(no sweep)`.

- **Borrow** starts on the fast path: the cache is empty, refill from the thread's exhausted subtree fails, and the add borrows from a neighbor. One tree-wide mask tracks subtrees with free slots, so a full neighbor costs nothing after one borrow marks it full.
- **Spill** takes no entry and skips the work masks. Both spill rows include the FIFO drain list: one compare-exchange to claim the subtree, one exchange to take the pushed list, one release store to drop the claim, and a walk to reverse the batch. `bm_add_evict` also pays this because eviction spills the displaced joblet. See [spill_list.md](../details/spill_list.md) for the A/B comparison against the old stack.
- **The free entry cache does not help overflow paths** because each starts with an empty cache by construction. The fast path gains the full cache benefit while overflow paths gain none.

### M1 Max: overflow
<!-- machine: benchmark_m1_max.md -->

| benchmark | joblet | oneTBB | work contracts |
|---|---|---|---|
| `bm_add_borrow`, own subtree exhausted | 9.16 | n/a | n/a |
| `bm_add_evict`, tree full, displaces lower priority | 16.85 | n/a | n/a |
| `bm_add_spill`, tree full, nothing to displace | 12.17 | n/a | n/a |
| `bm_remove_drains_spill`, removal feeds a spilled joblet | 11.43 | n/a | n/a |

```
bench/report.py --filter 'bm_(add_borrow|add_evict|add_spill|remove_drains_spill)/' --cols priority,resident --rounds 3
```

Against a 7.14ns ordinary add, eviction is 136% slower. **A borrow costs 28% more** because an ordinary add uses a cached entry while a borrow must scan another subtree. **A spill costs 70% more.** When spill counts moved into the subtrees, both spill and eviction lost two tree-level read-modify-writes; see [spill_list.md](../details/spill_list.md#per-subtree-spill-counts-and-masks).

### Zen+: overflow
<!-- machine: benchmark_zen_plus.md -->

| benchmark | joblet | vs an ordinary add | oneTBB | work contracts |
|---|---|---|---|---|
| `bm_add_borrow`, own subtree exhausted | 28.12 | 3.18x | n/a | n/a |
| `bm_add_evict`, tree full, displaces lower priority | 50.00 | 5.66x | n/a | n/a |
| `bm_add_spill`, tree full, nothing to displace | 37.40 | 4.23x | n/a | n/a |
| `bm_remove_drains_spill`, removal feeds a spilled joblet | 32.71 | 3.33x vs `remove_hit` | n/a | n/a |

```
bench/report.py --filter 'bm_(add_borrow|add_evict|add_spill|remove_drains_spill)/' --cols priority,resident --rounds 3
```

The ratios divide by the 8.84ns `normal` add from [the batch table](#zen-batch-add) and the 10.01ns `normal` `remove_hit` from [the structure table](#zen-structure). Because those baselines come from separate commands, read the ratios as approximate. No cell is flagged.

**The fast denominator widens the ratios, not slow overflow code.** The fast path benefits from the free entry cache, while each spill read-modify-write costs 6.5ns on Zen+.

### Both machines: overflow

- **Eviction costs [2.36x an ordinary add on the M1 Max](#m1-max-overflow) and [5.66x on Zen+](#zen-overflow)**, and spill costs [1.70x](#m1-max-overflow) and [4.23x](#zen-overflow).
- **Atomic price explains most of the larger overflow ratios on Zen+.** The FIFO drain list issues several atomics on the same claim and head words. On the M1 Max, repeated atomics on one word hit the [6.89ns case rather than the 2.20ns case](../benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough), while the ordinary add hits the 2.20ns case.

## How long a full subtree lasts

**Result: one thread drains a full subtree of empty joblets in about 40us on both machines.** Real payloads stretch that window to milliseconds, and that window determines how long overflow paths remain active.

One thread drains its own full subtree (4096 joblets) with dispatch included and no other thread active. `weight` sets the payload from [The contention weight](calibration.md#the-contention-weight). At `weight:0`, the drain measures pure tree overhead; at `weight:64` and `weight:256`, the payload dominates and `drain_us` measures subtree capacity in time. The third table row divides weight-0 per-joblet time by each column's per-joblet time. The second command interleaves the drain with `bm_remove_hit` for a direct comparison.

This test also hits the worst case of [Leaf density](../benchmark.md#leaf-density): every leaf is full, so all 4096 releases write `free_leaf_mask`.

**Subtree capacity is per thread and does not scale in wall-clock time with tree size.** N threads drain N full subtrees in the same wall-clock time as one thread drains one, so extra subtrees add throughput rather than runway. This row is an upper bound because idle peers steal from full subtrees at the cost of `bm_remove_steal`. **A tree full of 500ns jobs stays over capacity for milliseconds, during which every add pays borrow, eviction, or spill.** Cheap overflow paths make overload survivable, not a target steady state.

### M1 Max: full subtree
<!-- machine: benchmark_m1_max.md -->

| a full subtree, 4096 joblets | weight 0 | weight 64 | weight 256 |
|---|---|---|---|
| drain to empty, us | 39.33 | 451.7 | 1976 |
| per joblet, ns | 9.60 | 110.3 | 482.5 |
| the tree's share of an op | 100% | 8.7% | 2.0% |

```
bench/report.py --filter 'bm_drain_full_subtree/' --cols weight --metrics drain_us,best_ns_per_op --rounds 3

# backs the comparison against an ordinary removal below, interleaved so that the two are comparable
bench/report.py --filter 'bm_(drain_full_subtree|remove_hit)/' --cols weight,priority --rounds 3
```

**One thread drains a full subtree in 39.3us (9.60ns per joblet), matching an ordinary removal.** Interleaved with `bm_remove_hit` at `normal`, the two measure 9.61ns and 9.60ns. **A full subtree adds 0.1% to a removal** because the descent reads the same set root bit regardless of population.

**A full subtree holds 0.45ms of work at weight 64 and 2.0ms at weight 256.** At 60Hz, one subtree holds 2.7% of a frame at weight 64 and 11.9% at weight 256.

### Zen+: full subtree
<!-- machine: benchmark_zen_plus.md -->

| a full subtree, 4096 joblets | weight 0 | weight 64 | weight 256 |
|---|---|---|---|
| drain to empty, us | 41.80 | 746.8 | 3229 |
| per joblet, ns | 10.21 | 182.3 | 788.4 |
| the tree's share of an op | 100% | 5.6% | 1.3% |

```
bench/report.py --filter bm_drain_full_subtree/ --cols weight --metrics drain_us,best_ns_per_op --rounds 3
```

```
# backs the comparison against an ordinary removal below, interleaved so that the two are comparable
bench/report.py --filter 'bm_(drain_full_subtree|remove_hit)/' --cols weight,priority --rounds 3
```

**A full subtree adds about 4.5% to a removal.** Interleaved with `bm_remove_hit` at the same priority, the drain measures 10.25ns against 9.81ns with no flagged cell. All 4096 releases into full leaves pay the extra 6.5ns write to `free_leaf_mask`.

**A full subtree holds 0.75ms of work at weight 64 and 3.2ms at weight 256.** At 60Hz, one subtree holds **4.5%** of a frame at weight 64 and **19.4%** at weight 256.

### Both machines: full subtree

- **A drain of empty joblets takes about 40us on both machines**: [39.3us on the M1 Max](#m1-max-full-subtree) and [41.8us on Zen+](#zen-full-subtree).
- **A full subtree adds [0.1% to a removal on the M1 Max](#m1-max-full-subtree) and [about 4.5% on Zen+](#zen-full-subtree).** The extra `free_leaf_mask` write explains the Zen+ cost, but does not explain why the M1 Max stays flat: 4096 writes to one word by one thread hit the M1 Max's [6.89ns case](../benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough), within ~10% of Zen+. The cause of the flat M1 Max result is unknown.

## Their tree size under load

**Result: at one thread on Work Contracts' own workload, joblet leads their best tree size by 2.19x
on the M1 Max and 2.52x on Zen+, and still leads at weight 64.** Tree count is free while work is
present and dominates cost when the tree is empty.

This one-thread loop sweeps Work Contracts' compile-time tree size, a parameter joblet does not
have. Work Contracts runs its driver's 8192 self-scheduling contracts; joblet keeps 64 joblets
resident. For a fixed 4096-capacity comparison, see
[What one operation costs](#the-structure-on-its-own). The two commands run
separately, so treat the joblet column as a magnitude comparison.

**Depth is a pure loss under load.** Because contracts reschedule immediately, nothing is ever
empty; every `select` hits in the first tree and tree size adds only traversal levels. This is the
reverse of [the miss row](#the-structure-on-its-own), where a single deep tree
minimizes empty scans. **The `chart` arm matches `subtree:64`**: 64x more trees over 8192 contracts
adds no cost while the hint hits immediately, in contrast to its 6.4us miss cost. `subtree:8192`
uses one tree for the full population, isolating depth cost at one thread.

### M1 Max: their tree size
<!-- machine: benchmark_m1_max.md -->

| | joblet | wc 64 | wc 512, default | wc 2048 | wc 8192 | wc chart |
|---|---|---|---|---|---|---|
| structures over the population | 1 subtree | 128 | 16 | 4 | 1 | 4096 |
| weight 0 | **13.4** | 29.3 | 36.6 | 45.3 | 51.0 | 29.9 |
| weight 64 | **129.8** | 151.4 | 156.3 | 161.1 | 164.3 | 151.5 |

```
bench/report.py --filter 'bm_wc_scaling_local/.*threads:1/' --cols subtree --rounds 3
bench/report.py --filter 'bm_scaling_local/threads:1/.*joblets:64/' --cols weight --rounds 3
```

**joblet leads their shallowest tree by 2.19x at weight 0** (13.4ns versus 29.3ns) and by 1.17x at
weight 64, where payload dominates. Their default `subtree:512` costs 25% more than `subtree:64` at
weight 0. The `chart` arm reads 29.9ns versus 29.3ns and 151.5ns versus 151.4ns.

Weight 0 is joblet's least favorable case: 64 joblets per thread fill one leaf and pay the release
atomic from [Leaf density](../benchmark.md#leaf-density), whereas `subtree:64` is Work Contracts'
best size for a saturated group.

Population differences also explain why the scaling table shows a different gap: there joblet uses
64 items per thread versus their 8192, and their larger tree count drives their scaling curve.

### Zen+: their tree size
<!-- machine: benchmark_zen_plus.md -->

| one thread, ns per op | joblet | wc 64 | wc 512, default | wc 2048 | wc 8192 | wc chart |
|---|---|---|---|---|---|---|
| weight 0 | **15.84** | 39.86 | 52.41 | 68.58 | 80.91 | 40.75 |
| weight 64 | **188.3** | 214.6 | 242.1 | 256.9 | 267.8 | 213.1 |

```
bench/report.py --filter 'bm_wc_scaling_local/.*threads:1/' --cols subtree --rounds 3
```

```
bench/report.py --filter 'bm_scaling_local/threads:1/.*joblets:64/' --cols weight --rounds 3
```

**Work Contracts slows by 2.0x across tree sizes at weight 0, and joblet leads their best size by
2.52x** (15.84ns versus 39.86ns) and their default by 3.31x.

**joblet also leads at weight 64 (188.3ns versus 214.6ns)**, even though Zen+ charges joblet ~174ns
of payload versus their 148.6ns ([the calibration](calibration.md#zen-contention-weight)), meaning
joblet leads while doing ~25ns more arithmetic per operation.

**The `chart` arm stays within 2.2% of `subtree:64` on both rows** (40.75ns versus 39.86ns, and
213.1ns versus 214.6ns).

### Both machines: their tree size

- **joblet leads their best size at weight 0 on both machines** ([2.19x](#m1-max-their-tree-size)
  and [2.52x](#zen-their-tree-size)), and at weight 64 on both ([1.17x](#m1-max-their-tree-size)
  and [1.14x](#zen-their-tree-size)), even with Zen+'s heavier payload on joblet.
- **The `chart` arm matches `subtree:64` on both machines**, confirming that tree count is free
  while work is present.
