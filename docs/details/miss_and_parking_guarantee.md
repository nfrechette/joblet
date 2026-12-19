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

To park, a worker increments a waiter count with `seq_cst`, executes a `seq_cst` fence, calls `try_remove` once more, and sleeps only if no wake arrives after the increment. After an add returns, the producer executes a `seq_cst` fence, loads the waiter count, and wakes one worker if the count is non-zero. The wake must increment a generation under a mutex even when it wakes a sleeper, so every worker between its announce and its sleep aborts its wait.

Suppose every worker sleeps, no call is in flight, and a joblet J sits in the tree. Consider the add A of J, and the worker W asleep whose final fence `F_W` is last in the `seq_cst` total order:

* **If `F_W` precedes the fence of A**, then A reads W's increment or a later value. Because the count drops only when a worker stops its wait, A reads a non-zero count and wakes a worker. That worker is awake after A's fence, so either it stays awake or it parks again with a fence after `F_W`. Both contradict the choice of W.
* **If the fence of A precedes `F_W`**, then W's final removal must observe A. Because it missed J, another call X was in one of the four windows above. If X was a worker's final removal after its fence `F_X`, then `F_X` had to precede A's fence (otherwise X would observe A instead of an empty child). A's wake then incremented the generation and aborted that worker's sleep, so that worker ran a new removal and a new fence after the window closed. In every case, X's thread parked after the window closed, with a fence `F_X` sequenced after the end of the window. If `F_X` preceded `F_W`, W's removal would observe the end of the window rather than the window. Thus `F_X` follows `F_W`, contradicting the choice of W. If X is the producer's add, its own fence follows the window and the first case applies.

**Therefore, all workers cannot sleep while work remains in the tree.** Three rules apply to the caller:

* **Every thread that opens a window must check again or notify.** Workers check again in their loop, and producers fence after `add`. A heartbeat thread that calls `boost_n` does neither, so it must fence, load the waiter count, and wake when `boost_n` raises work. The same rule applies when a worker leaves its `try_remove` loop early. Examples are a standby worker that stops after one task and a worker that blocks inside a task with no replacement wake. Its prior `try_remove` can hold a bulk-steal, clear, or spill window while other workers park. Flush its context, execute a `seq_cst` fence, and notify a waiter before it stops.
* **A wake must abort every pre-waiter, not only wake one sleeper.** A worker T in its final `try_remove` (between announce and sleep) can hold a clear or spill window while a producer wakes another sleeper W. If W misses during T's window and sleeps, T must observe the generation increment before it sleeps so T calls `try_remove` again after its window closes. An event count that pops one sleeper without a generation change can strand work.
* **Both fences are required on AArch64.** The walk loads masks with `ldapr`, which an earlier release store does not block, so the worker's increment does not order its removal without the fence.
* **Event-count callers need a `seq_cst` fence after `add` when `k_idle_wake` is `false`, including on x86.** When `k_idle_wake` is `false`, the pure-spill exit ends on a plain release store of `spill_claim`, not on a locked read-modify-write. When `k_idle_wake` is `true`, every exit of `add` (single and batch, including pure spill) ends on a full barrier after the publish (`tree_t::k_add_ends_on_full_barrier` is `true`), so event-count callers can omit their fence.

## The idle-mask protocol

`claim_idle_worker` clears one subtree bit and aborts no other pre-sleeper. Without an extra check, two workers can strand a joblet J:

1. Worker T calls `announce_idle`, then starts its final `try_remove`, which opens a clear window on a mask bit above the leaf.
2. A producer adds J under that bit. The returned idle mask contains both T and a sleeping worker W. The producer claims W and wakes it.
3. W calls `try_remove` during T's window, misses J, announces again, misses again, and sleeps.
4. T restores the bit and returns `nullptr`. T's bit is still set and T has no token, so T sleeps with J in the tree.

To close this gap, the worker runs a read-only check (`contains(priority_mask)` or `contains_below(k_num_priorities)`) after its final `try_remove` (or `try_remove_final`) misses. It sleeps only if that read returns `false`. Otherwise, it calls `cancel_idle` and returns to its removal loop. The check must be read-only because a second `try_remove` can open a new clear window.

Suppose every worker sleeps, no call is in flight, and J sits in the tree. Some call X hid J from the last worker that checked. X closed its window before it returned. If X was a worker's final removal, that worker read `contains` after its window closed and saw J again (its own restore is sequenced before its read). A spilled J sets a spilled mask, and `contains` reads the spilled masks too. A bulk steal, eviction, or boost that holds J puts J back before it returns, and its thread then checks again or notifies under the rules above. `tests/genmc/test_idle_wake_two_workers.cpp` checks this two-worker interleaving under RC11.

## What the tests show

`"tree strands no work under parked workers"` checks this protocol directly: all workers asleep, no pending wake, producer waiting, and work still in the tree. On the M1 Max, removing the fence after `add` fails 10 of 10 runs in the first bursts. Skipping the final removal or the worker's fence leaves a window only a few nanoseconds wide (0 of 10 runs at default size, 2 of 10 at 2000 bursts).

On the M1 Max, the fence after `add` costs 0.02ns. On Zen+, it costs 6.2ns to 7.0ns (67% to 84% of an add) because `clang-cl` compiles the fence to `lock or $0, (%rsp)`. `k_idle_wake` removes that cost by reusing the locked read-modify-write that `add` already executes during publish; see [idle_subtree_mask.md](idle_subtree_mask.md).

## Conditions for the masked overload

The masked overload keeps this guarantee under two extra conditions:

1. **Clear local stale bits before the worker sleeps.** A miss in the local drain ends a masked call instead of a jump to the root scan; see [masked_removal.md](masked_removal.md). Two sources can leave a stale bit in `subtree.pending_work_mask[priority]` with no call in flight. The first source is a deferred clear (`k_defer_cached_leaf_clear = true`). The second source is a bottom-up publish race, even with `k_defer_cached_leaf_clear = false`: another thread adds to the subtree, and a thief takes that joblet before `add` finishes `publish_work_masks_above_leaf`.
   * **Exclusive subtree (no other thread adds to or removes from it):** One miss before the announce clears any deferred bit that the context left.
   * **Shared subtree (multiple contexts remove from it, or external threads add to it):** Call default `try_remove` after the announce if the worker accepts all priorities. If the worker must not take other priorities, call `try_remove_final(context, priority_mask, steal_mask)` (which retries masked `try_remove` up to `K + 1` times, where `K = std::popcount(priority_mask)`). Each local drain miss clears every empty leaf bit of one priority in the subtree. With no concurrent call in flight, call `K + 1` reaches the root scan and spill lists.
   * **Shared-subtree masks:** Keep priority masks nested when two threads that remove share a subtree (for example, foreground `0b00011` and background default `try_remove`). Otherwise, if one thread empties shared priority P while the other skips lower priority Q, notify a worker that covers Q.
2. **Worker masks and event counts must cover every thread that can inspect J.** A wake notifies one worker, and a worker whose priority mask or steal mask excludes J cannot remove J. Suppose a caller keeps separate event counts, such as foreground workers with a priority mask and background workers with default `try_remove`. An add at priority P must increment the generation of **every** event count whose workers can descend into priority P (or all classes must share one generation). Otherwise, a worker from another class can open a clear or spill window on priority P during its final `try_remove`. That window hides J from every worker of the target class, and the other worker sleeps because its event count received no wake.
