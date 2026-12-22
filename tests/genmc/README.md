# GenMC model-check suite

This directory holds C++11/RC11 stateless model checks for the real `joblet_tree_t` headers over
tiny tree geometries (2 subtrees, 2 leaves per subtree, 2 entries per leaf, 2 priorities;
1 subtree, 1 leaf, 2 entries, 2 priorities for spill counts; and a tree of one subtree with no root
level, `k_topology = single_subtree`, with 2 leaves and 2 entries per leaf).

## What each test proves

- `test_work_mask_strand.cpp`: `[Unconditional Parent Writes]` on work masks (leaf, subtree, and
  root) with deferred leaf clear off and on. No added joblet strands.
- `test_deferred_leaf_clear.cpp`: deferred leaf clear (`k_defer_cached_leaf_clear = true`) across
  two priorities and two subtrees. No joblet strands and no free entry leaks.
- `test_free_mask_strand.cpp`: `[Unconditional Parent Writes]` on free masks (`free_joblet_mask`,
  `free_leaf_mask`, and `m_free_subtree_mask`). Refilling to full capacity after join proves every
  free entry stays reachable.
- `test_spill_counts.cpp`: `[Spill Counts]` lazy spill mask clears with `fetch_add(0)` re-checks
  against guarded loads in `increase_spilled_count`. No spilled joblet strands.
- `test_park_event_count.cpp`: external event-count miss guarantee under both acquire and relaxed
  priority walks. Either the worker takes the joblet or the producer sees the waiter and wakes it.
- `test_park_masked_event_count.cpp`: masked `try_remove` under an external event count with
  `k_defer_cached_leaf_clear = true`. A deferred clear leaves a stale priority-0 bit in the
  worker's subtree. The worker retries masked `try_remove` up to `popcount(priority_mask) + 1`
  times and either takes the priority-1 joblet or observes the wake.
- `test_idle_wake.cpp`: built-in `k_idle_wake` protocol (`announce_idle`, `cancel_idle`, `add`, and
  `claim_idle_worker`) under both acquire and relaxed priority walks. No wakeup fails.
- `test_idle_wake_two_workers.cpp`: the two-worker `k_idle_wake` clear window. Setup leaves a
  stale deferred work bit on subtree 0 while the producer holds one entry of that leaf. Worker T
  opens a clear window over job J while worker W wakes, misses J, and sleeps again. With
  `contains()` (`idle_wake_two_workers`), T sees J after its window closes and stays awake.
  Without `contains()` (`idle_wake_two_workers_no_contains`), GenMC reports the expected
  assertion failure, which confirms that the test reaches the clear window.
- `test_single_subtree.cpp`: a tree of one subtree, where the subtree masks are the top of the
  tree. `single_subtree_strand` races an add against the removal that empties the same leaf, and
  the restore of the subtree mask must not strand the new joblet. The two `single_subtree_park`
  configurations run the event-count guarantee with a stale subtree bit of priority 0 that a
  deferred leaf clear leaves set, so the removal misses in the drain and must go on to priority 1.

Six configurations with the `_single` suffix build the work mask, deferred leaf clear, free mask,
spill count, masked event count park, and idle wake tests with `JOBLET_GENMC_SINGLE_SUBTREE=1`, which `genmc_common.h` turns
into `k_topology = single_subtree` for every tiny tree. The tree clamps its subtree count to 1, so the
two contexts of each test share the one subtree, and the same checks hold.

Eleven configurations with the `_domains` or `_one_domain` suffix build the work mask, deferred leaf
clear, free mask, spill count, event count park, masked event count park, and idle wake tests with `JOBLET_GENMC_MULTI_DOMAIN`,
which `genmc_common.h` turns into `k_topology = multi_domain`. At 1 each subtree has a domain of its
own, so every clear and every publish crosses the top level. At 2 both subtrees share one domain, so
the top bit stays set while the domain mask changes under it.

## How to run

With a local `genmc` installation:

```sh
python3 tests/genmc/run_genmc.py
```

With the official `genmc/genmc` Docker image:

```sh
python3 tests/genmc/run_genmc.py --docker
```

As a native C++20 smoke check (optionally with `tsan`, `asan`, or `ubsan`):

```sh
python3 tests/genmc/run_genmc.py --native
python3 tests/genmc/run_genmc.py --native --sanitizer tsan
```
