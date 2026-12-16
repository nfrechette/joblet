# Defer add publication to a local stash

## Purpose

A per-thread queue beats joblet on the add-remove pair by 2.2x. One hypothesis claimed that joblet advertises globally on every add through read-modify-writes on the subtree and root masks, while a queue advertises only to its own thread and defers the global step until a worker runs out of work. This proposal holds each new joblet locally and publishes a batch later, so the owner drains the work before the batch publishes.

We evaluated two forms. The second form fixes the first form's defects, then fails for other reasons.

## Why the premise fails

**An add already defers the global step.** `publish_entry` writes the subtree mask only when the leaf changes from empty, and writes the root mask only when the subtree changes from empty. A steady-state add runs two read-modify-writes, both on the leaf line in the owner's subtree. The deferral uses a data-dependent test instead of a counter, and costs nothing when it does not run.

**The gap it targets is 5.6%, and it is not in `add`.** From [benchmark_m1_max.md](../benchmark_m1_max.md), one thread, dispatch excluded:

| metric | joblet | tbb queue per thread |
| --- | ---: | ---: |
| atomics per publish | 2 | 2 |
| `add` / `push` | 9.16 | 8.67 |
| pair, other work resident | 27.36 | 12.63 |
| 1 to 8 thread scale | 7.60x | 7.39x |

Both arms run two atomics, and `add` is 5.6% slower. The 2.2x gap is in the pair. That document already shows the cause: standalone rows measure streams, while the pair measures a chain of four dependent atomics on two words. A queue's push and pop touch separate cache lines. The ratio is 2.24x at one thread and 2.19x at eight threads, so root mask traffic does not cause it.

**`bm_add_spill` refutes the whole family.** A spill takes no entry and touches no work mask, which removes everything both forms try to avoid. It costs **13.35ns against an ordinary add's 9.16ns**. When we remove entry allocation and both mask writes, the add slows down by 46%. The mask protocol is not where an add spends its time.

## Form one: a stash in the thread context

New joblets go on a plain stack in `joblet_thread_context_t` with no atomics, and flush to the tree when the count reaches N. The context holds 20 bytes of state on its own cache line, so a stack of four pointers and a count adds no memory footprint.

Four defects rule out this form:

* **It breaks liveness by construction, not by race.** A stashed joblet is a cleared bit over queued work at tree scope, which violates `[Joblet Publishing]`. A producer that adds a hundred jobs and then waits on a completion counter never calls `try_remove`, so a flush on removal never runs. Every caller must call an explicit flush, which breaks the contract in `joblet_thread_context.h`: "a thread may exit with joblets it added still pending".
* **The wind down slows down.** The mirror of this idea is [defer_work_mask_clear_variants.md](defer_work_mask_clear_variants.md#unconditional-work-mask-clear-deferral). That change slowed the burst rows by 16.7% at one thread and 41.7% at seven threads. A stale set bit costs a wasted descent, while a cleared bit lets a worker park while work exists.
* **The predicate sits on a contended line.** The rule "batch only when the subtree already advertises this priority" requires a load of `subtree.pending_work_mask[priority]` on every add. Today an add reads only the leaf line and never reads that line, which every thread that drains the subtree writes.
* **The predicate disables the change where it matters most.** In `bm_add_remove_pair`, the expensive cell is `resident:0` at 33.37ns, where the leaf empties and the subtree advertises nothing at that priority. The guard blocks the batch there and lets it run only at `resident:63`, which is the 27.36ns cell.

## Form two: a stash on the subtree, discovered on a miss

The stash moves into the tree on its own cache line, and other threads read it only when the masks advertise nothing. `realtime` and `high` publish at once, while `normal` and `low` enter the stash first.

This fixes both structural defects of form one. Every thread can reach the work, so liveness holds, and the priority check reads a register instead of memory. It fails on cost and on what the discovery rule does once `normal` uses it.

**This is the spill list, and the library already has it.** `spill_joblet` places a joblet on a per-subtree, per-priority intrusive list that takes no entry and touches no work mask. Discovery uses the proposed slow path: every descent miss runs `try_remove_spilled_joblet_on_miss`, which does one relaxed load of `m_num_spilled` and then calls `try_pop_spilled_joblet_anywhere`.

* **The measured costs go the wrong way.** `bm_add_spill` costs 13.35ns against `bm_add`'s 9.16ns, and `bm_remove_drains_spill` costs 11.92ns against `bm_remove_hit`'s 8.97ns. The first number is a lower bound because it adds from one contiguous pool, so the append store hits a warm cache line instead of a cold caller line.
* **FIFO order creates the cost, and the cheap version has a liveness bug.** The original plain stack pushed in **7.04ns**, which beat an ordinary add. We replaced it because under a steady backlog a consumer never reached the bottom of the stack. The FIFO fix added 90% cost. That liveness limit stays confined to a full tree today, while `normal` traffic makes a steady backlog the common case.
* **The pop cannot be cheap because it traverses user memory.** A pop reads the successor pointer from a joblet before it owns that joblet, and the user may destroy the joblet as soon as `try_remove` returns it. Hazard pointers do not fit because the user owns reclamation, so a claim flag removes the hazard and serializes list walks to one thread per subtree. The mask path avoids this problem because entry allocation uses indices into a tree-owned array.
* **The global write gets worse.** A spill runs two `fetch_add` operations on tree-global counters: `m_num_spilled_by_priority` and `m_num_spilled` (with release order). Every thread in the tree shares those words. The root mask that this form avoids is per-priority, sits on its own cache line, and changes only when a subtree moves from empty to occupied.
* **"Only during the wind down" does not hold for this split.** Every multi-thread benchmark in the suite except one adds at `normal`. If `normal` does not publish to the masks, the masks stay empty, the miss path becomes the only path, and `try_pop_spilled_joblet_anywhere` walks up to 64 subtrees on every removal. The tree then pays for the mask machinery on every miss and uses it for only two priorities.
* **Priority inversion becomes unbounded.** `try_pop_spilled_joblet_anywhere` picks the first subtree that holds any joblet instead of the highest priority across all subtrees, so a `low` joblet on the local list runs ahead of a `normal` joblet on a neighbor's list. The spill list section in [spill_list.md](../details/spill_list.md) accepts this only because the spill list is a cold path. This form makes it the normal scheduler behavior.
* **Scan latency delays urgent work.** A thread inside a scan of every subtree's stash does not see a `realtime` bit until the scan ends and the descent restarts. `bm_priority_latency` measures this delay.

## What survives

The requirement that `realtime` and `high` reach a worker at once is valid, and the library already meets it: every priority publishes at once, and the root mask enables prompt preemption.

The batch add is the form of amortization in the library. It merges the atomics of several publishes with no hidden state, no flush point, and no second discovery path. A caller that adds one joblet at a time neither gains nor pays. See [batch_add.md](../details/batch_add.md).

## What would revive this idea

The decisive numbers come from M1 Max, where two read-modify-writes on an owned cache line are cheaper than a link into cold user memory. A machine where an atomic costs much more relative to a cache line touch could change this balance. Zen+ is such a machine, and its "When the tree is full" rows **predate the drain list**, so the 46% slowdown is not verified there. Measure `bm_add_spill` against `bm_add` on Zen+ before you treat this as settled across platforms.
