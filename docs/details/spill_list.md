# The Spill List

`add` never fails when the tree is full. A full subtree borrows a free entry from a neighbour; only when the entire tree is full does a joblet spill, trading throughput for unbounded capacity.

## Eviction and local-only search

When the tree is full, `add` does not spill the newcomer automatically. Instead, it searches its own subtree for a lower-priority joblet, claims that slot, and spills the displaced joblet; only if no lower-priority joblet exists in its subtree does the newcomer spill. Spilling newcomers unconditionally would park a `realtime` joblet behind `low` work. Reclaiming a slot reuses leaf-mask reservation and priority-agnostic entries. The displaced joblet keeps its added bit set throughout (blocking duplicate adds) and is pushed onto the spill list before its slot changes hands so it is never invisible.

**Eviction searches only the local subtree's masks.** Evicting from a neighbour writes a remote leaf line when all threads overflow together, creating a hotspot on the lowest-numbered subtree. On `bm_add_evict_contended` at 8 threads, restricting eviction to the local subtree cut cost from 304ns to 99ns (and 298ns to 95ns with no local victim). Moving spill counts to subtrees and adding `m_free_subtree_mask` reduced that further to 2.70ns aggregate at 8 threads.

Priority ordering across the tree limits the downside: if all 4096 local entries hold work at least as important as the newcomer, workers drain that work first and free entries quickly. The trade-off is bounded priority inversion on spill lists: `try_pop_spilled_joblet_anywhere` takes the first non-empty subtree rather than the global highest priority, so a local `normal` spilled joblet can receive a freed entry ahead of a neighbour's spilled `realtime` joblet until overload subsides.

## Intrusive spill lists

Each subtree and priority keeps two intrusive lists threaded through `joblet_t::m_state` (requiring no extra allocation):

* **`spill_head`:** a lock-free LIFO stack pushed by producers with a CAS loop so a stalled producer never blocks a priority.
* **`spill_drain_head` / `spill_drain_tail`:** a FIFO drain list (oldest first) accessed only under `spill_claim`.

Threading user memory is hazardous on pops because the caller may destroy a joblet right after `try_remove` returns it. Pushes are safe because the producer owns the joblet it writes into and reads `spill_head` only as an address. Hazard pointers do not fit because the caller, not the library, reclaims joblets. Instead, a per-subtree `spill_claim` flag serializes drain-list walks. A thread that loses the claim skips draining and never blocks; a missed drain fits `try_remove`'s best-effort contract.

Consumers avoid ABA because they take the entire `spill_head` stack with one unconditional `exchange`. Producers avoid ABA because they read `spill_head` only as a value to store in their own successor; a joblet can reappear at `spill_head` only after a drain unlinks it.

**Reversing `spill_head` into the FIFO drain list restores liveness.** Under steady overload, a bare LIFO stack strands joblets at the bottom of the stack until the tree drains completely. When a drain list is empty, the claim holder takes `spill_head` with one exchange, reverses the batch into CAS push order, and appends it to `spill_drain_tail`. `spill_drain_tail` resets to 0 when the list empties so a later append never writes into a joblet already returned to the caller.

Producers also attempt this reversal on each spill to keep `spill_head` short (typically length 1) so consumers do not traverse thousands of cold user joblets on one `try_remove`. Correctness rests on the lock-free push alone; producer reversal is best-effort. Note that the public API gives no ordering guarantee among equal-priority spilled joblets; FIFO order is an implementation detail for liveness.

On the M1 Max, producer reversal raised `bm_add_spill` from 7.04ns to 13.35ns (+90%, a lower bound when joblets sit in a contiguous pool) and improved `bm_remove_drains_spill` from 12.21ns to 11.88ns. Three alternatives were rejected: MPSC queues (Vyukov / Michael-Scott) block a priority when a producer stalls mid-link, a doubly linked list doubles `joblet_t` from one word to two, and appending directly to the drain tail forces producers to wait for the claim.

Two paths drain spilled joblets:

1. A successful removal offers its entry to a spilled joblet *before* releasing the free bit (releasing first would let a concurrent add take the slot), seats the spilled joblet, and returns the removed joblet.
2. An empty removal pops a spilled joblet and returns it directly so spill lists drain even when all resident entries are empty.

## Per-subtree spill counts and masks

Previously, global spill counts shared the gate's cache line, causing four writes per operation from every thread onto the line every removal reads. On `bm_priority_boost`'s overflow row on the M1 Max, 7 workers had lower total throughput than 1.

**Each subtree now holds per-priority spill counts (`num_spilled_by_priority`) on its own spill cache line, and the tree holds union and per-priority spilled subtree masks** (or domain and top masks in `multi_domain`). Single-subtree trees keep no spilled masks and read the subtree's counts directly.

Both drain paths sit behind a relaxed gate on `m_spilled_subtree_mask`, which costs two instructions and ~0.05ns on an unmodified cache line; see [remove_spilled_work_gate.md](../graveyard/remove_spilled_work_gate.md).

**Spilled masks clear lazily because eager clears thrash at zero.** Eagerly clearing on every zero crossing caused 7-worker overflow runs to swing between 23M and 8M ops/s. Now decrements leave mask bits alone; only a claim holder that finds a list empty clears the bit.

**Invariant: a set bit may lie, a cleared bit may not.** Unlike work masks (see [unconditional parent writes](work_mask_invariant.md#unconditional-parent-writes)), a push guards its parent mask write with a load. This is sound because the clearer re-checks the count with `fetch_add(0, acq_rel)` (or `fetch_or(0, acq_rel)` on a domain mask) instead of a plain load, and the push increments the count with `fetch_add(n, acquire)`:

* If the increment precedes the re-check in modification order, the re-check sees a non-zero value and restores the bit.
* If the increment follows the re-check, it synchronizes with the re-check so the push observes the cleared bit and sets it.

Only the claim holder decrements counts, so no decrement can interleave with the clearer's check. `"tree strands no spilled joblet when a spill count crosses zero"` verifies this protocol and fails 10 of 10 runs without the restore.
