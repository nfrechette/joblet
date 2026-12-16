# Miss and Parking Guarantee

`try_remove` is best-effort. A caller that parks idle workers needs a precise bound on missed work: if the final removal before a worker sleeps misses a joblet, an awake thread must still be responsible for that joblet. This document states the guarantee, explains why every miss path keeps it, and derives a safe event-count protocol. **This guarantee applies to the default overload.** The masked overload keeps it under two extra conditions listed at the end.

## The guarantee

Suppose a call to `try_remove` misses a joblet whose add it must observe: either the add happens before the call, or a `seq_cst` fence after the add precedes a `seq_cst` fence before the call. Then at some point during the call, at least one of these four conditions holds:

1. **Another removal took the joblet.**
2. **Another in-flight call holds the joblet outside all masks and lists:** a bulk steal between take and seat, an eviction between reservation and push, a spill drain between pop and publish, or a boost between reservation and publish.
3. **Another in-flight removal cleared a mask bit above the joblet** and has not yet re-checked the child.
4. **Another in-flight call holds the spill claim** of the joblet's subtree.

When that other call returns, either it removed the joblet or the joblet is back in a mask or list.

## Why every miss path keeps it

A call that must observe the add reads, at each level, the value written by the add or a later value. Only a removal clears a bit, and every clear executes a read-modify-write followed by a re-check and restore. Therefore, a bit above the joblet reads clear only during the window of an in-flight call. Each exit path keeps this property:

* **The local walk** reads the root mask of each priority above the one it drains, and switches to the root scan at the first priority where another subtree has work. If every mask reads empty, it read all of them.
* **A lost reservation** rescans the leaf with the value returned by its `fetch_and`, so it exits only when the leaf mask is empty (condition 1).
* **An empty leaf** is cleared and the drain continues to other leaves. A local drain miss switches to the root scan, which checks every subtree in its mask before it drops to lower priorities.
* **A stale set bit**, including one from a deferred clear, triggers a clear and rescan and hides no work.
* **The spill lists** are checked on every miss. A lost claim is condition 4. A spill bit clear over a non-empty list falls inside its clear window; see [spill_list.md](spill_list.md#per-subtree-spill-counts-and-masks).
* **Bulk steals, evictions, boosts, and spill hand-overs** each hold a joblet temporarily between two locations (condition 2).

**Therefore, a call that overlaps no other call never misses work.** No window is open, so the call returns a joblet whenever the tree holds one. `"tree misses no work when no other call runs"` checks this across single-threaded states, and `"tree strands no work under oversubscription"` checks it after concurrent workers join.

## The event count it makes safe

To park, a worker increments a waiter count with `seq_cst`, executes a `seq_cst` fence, calls `try_remove` once more, and sleeps only if no wake arrived after the increment. After an add returns, the producer executes a `seq_cst` fence, loads the waiter count, and wakes one worker if the count is non-zero. The wake increments a generation under a mutex so a worker between its check and its wait cannot miss it.

Suppose every worker sleeps, no call is in flight, and a joblet J sits in the tree. Consider the add A of J, and the sleeping worker W whose final fence `F_W` is last in the `seq_cst` total order:

* **If `F_W` precedes the fence of A**, then A reads W's increment or a later value. Because the count drops only when a worker stops waiting, A reads a non-zero count and wakes a worker. That worker is awake after A's fence, so either it is still awake or it parked again with a fence after `F_W`. Both contradict the choice of W.
* **If the fence of A precedes `F_W`**, then W's final removal must observe A. Because it missed J, another call X was in one of the four windows above. Because X's thread now sleeps, it parked after the window closed, with a fence `F_X` sequenced after the window's end. If `F_X` preceded `F_W`, W's removal would observe the end of the window rather than the window. Thus `F_X` follows `F_W`, contradicting the choice of W. If X is the producer's add, its own fence follows the window and the first case applies.

**Therefore, all workers cannot sleep while work remains in the tree.** Two rules apply to the caller:

* **Every thread that opens a window must check again or notify.** Workers re-check in their loop, and producers fence after `add`. A heartbeat thread that calls `boost_n` does neither, so a caller that uses `boost_n` must fence, load the waiter count, and wake when `boost_n` raises work.
* **Both fences are required on AArch64.** The walk loads masks with `ldapr`, which an earlier release store does not block, so the worker's increment does not order its removal without the fence.

## What the tests show

`"tree strands no work under parked workers"` checks this protocol directly: all workers asleep, no pending wake, producer waiting, and work still in the tree. On the M1 Max, removing the fence after `add` fails 10 of 10 runs in the first bursts. Skipping the final removal or the worker's fence leaves a window only a few nanoseconds wide (0 of 10 runs at default size, 2 of 10 at 2000 bursts).

On the M1 Max, the fence after `add` costs 0.02ns. On Zen+, it costs 6.2ns to 7.0ns (67% to 84% of an add) because `clang-cl` compiles the fence to `lock or $0, (%rsp)`. `k_idle_wake` removes that cost by reusing the locked read-modify-write that `add` already executes during publish; see [idle_subtree_mask.md](idle_subtree_mask.md).

## Conditions for the masked overload

The masked overload keeps this guarantee under two extra conditions:

1. **Each worker needs its own subtree and must observe one miss before it announces.** A miss in the local drain ends a masked call instead of switching to the root scan; see [masked_removal.md](masked_removal.md). A local drain can miss on a stale subtree bit left by a deferred clear. If the current context left that stale bit, its next miss clears it. If another context on the same subtree left it, that call has already returned.
2. **Worker masks must cover the work that a wake targets.** A wake notifies one worker, and a worker whose priority mask or steal mask excludes J cannot remove J. A caller with multiple mask classes must keep one event count per class or wake every worker.
