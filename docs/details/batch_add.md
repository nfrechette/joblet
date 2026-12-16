# Batch Add

`add` provides a batch overload that takes `joblet_t* const*` (or `const joblet_ptr_t*` when tags are active) and a count at one priority. A loop of single adds executes two read-modify-writes plus subtree and root checks per joblet. When one leaf fits the batch, the batch overload executes two read-modify-writes for the entire run and checks the subtree and root at most once.

## Protocol

**Batching reuses the existing mask protocol with no new state or invariants:**

* One `fetch_and` reserves a run of free bits from a leaf's free mask under [single-bit reservation](reservation_memory_order.md): every bit set in the returned value belongs to this thread.
* Unlike single reservation, batch reservation keeps partial wins. It records every bit it won and requests only the remaining count against the returned mask, so contention adds a pass rather than discarding the run.
* One `fetch_add` publishes the entire run to the leaf's work mask (see [owned bit publish](descent_and_tail_calls.md#owned-bit-publish)), and the empty-to-non-empty cascade check stays identical whether it sets one bit or forty.
* Runs longer than one leaf span multiple leaves (one reservation and publish per leaf).
* Runs longer than the subtree fall back to single `add` one joblet at a time for borrowing, eviction, and spilling. Those overflow paths are inherently per-joblet and already dominate atomic cost, and falling back keeps overflow and eviction semantics identical between single and batch adds.

## Measurements

`bm_add_batch` measures per-joblet cost across run lengths against `bm_add`; see [benchmarks/one_operation.md](../benchmarks/one_operation.md#m1-max-batch-add):

* **A batch of 1 costs ~4% more than single `add`** due to the extra pointer-array indirection, so single `add` stays a separate overload.
* **A batch of 2 saves 43%, a batch of 8 saves 75%, and cost plateaus near 2ns per joblet from 16 upward.** Per-joblet pointer loads, bit scans, and stores into `m_joblets` set the 2ns floor.
* **Batching amortizes more than atomics.** It also amortizes dependent acquire loads, hint decoding, registration checks, and parent checks.

## No internal batch cap

Because a batch publishes in one write, no joblet in the run becomes visible until all entries are stored. **The library does not cap batch size because only the caller knows whether workers are waiting.**

* `bm_fork_join` already has all joblets ready and wins with batching at every thread count.
* `bm_task_graph` cannot know ready successors until all dependency decrements finish, so batching delays the first publish -- winning on one shape and losing where nothing batches.

Any fixed cap helps one pattern and hurts the other, so `joblet_tree.h` leaves chunking to the caller.

## Publish-group distributions

`bm_task_graph`, `bm_fork_join`, and `bm_task_graph_overflow` report publish-group distributions; see [benchmark.md](../benchmark.md#publish-groups-and-the-batched-axis) and [benchmarks/publish_groups.md](../benchmarks/publish_groups.md#m1-max-publish-runs). Measurements match the pre-implementation model (`all_to_all`: 25.0% of atomics capped at 4 and 1.57% uncapped; balanced fork-join branching 8: 33.3% and 22.2%).

**Atomic reduction alone does not predict wall time.** `all_to_all` batches 100% of publishes into runs of 64 yet is bound by its layer barrier rather than add cost, so delaying publishes can slow a shape even when atomics drop by half.
