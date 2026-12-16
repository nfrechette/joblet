# Priority Mask That Skips Steal Tiers for Idle Workers

## Purpose

Masked `try_remove` enforces priority order under a steal mask: a call can miss, and it cannot take lower-priority work than the default walk would take. A busy worker therefore takes urgent remote work on its next call. Because an idle worker has no lower-priority work to compare against, we expected it to miss until its tiers widened (~500ns at 250ns per tier).

The proposal placed an exempt-from-steal-mask priority mask in the upper half of the priority mask argument so the held path takes urgent work immediately. A fifth argument was not an option because it adds a stack frame on Win64.

## Measurement Setup

We changed nothing in the tree. We measured the wait with `bm_priority_latency_steal_idle`. Each loader runs one `low` job, and the prober adds a probe before that job finishes. Loaders then go idle with the probe already present in a remote producer's subtree, reachable only on the widest tier. See [priorities.md](../benchmarks/steal_policy.md#how-long-urgent-work-waits-under-a-steal-mask).

## Measurements

* **Under default settings, every column takes a `realtime` or `normal` probe in 700ns to 800ns median on Zen+** at 15 and 31 loaders, for tiers and default walk alike. When a loader empties its leaf, deferred leaf clear leaves a stale bit at `low`. That bit counts as lower-priority local work against an urgent probe, so the held check triggers and takes the probe at once.
* **Without deferred leaf clear, tiers add 500ns to 800ns** (1.2us to 1.6us vs 700ns to 800ns in controls at every priority). The caller-side urgent guard (`steal 7`) takes `realtime` and `normal` immediately.
* **When the probe arrives after loaders go idle, `add` takes longer than the tiers.** An earlier version added the probe at the start of the wait. `add` took 800ns to 1200ns at p50 while idle loaders read the root lines. That exceeded the 500ns of two tiers, so loaders already scanned every subtree when the probe became visible.

## Why We Rejected It

The 500ns to 800ns wait occurs only when deferred leaf clear is off or when urgent work matches the worker's last job priority (unmeasured). That does not justify an overloaded upper half of the priority mask argument. Callers that need zero wait can use the caller-side urgent-first guard at the cost of [a second call per acquire](caller_priority_order_guard.md).

Spilled work outside the steal mask sets no root bit, so neither the built-in rule nor this proposal sees it when the tree is full.

## Side Result

**A `low` probe waits 3.3us to 4.1us median in every column (even in the default walk)** vs 700ns to 800ns without deferred leaf clear. Because all loaders finish at once, every loader leaves a stale `low` bit in its subtree. A `low` removal clears those stale bits before it reaches the probe. This is a worst-case synchronized-idle cost of deferred leaf clear, not of the steal mask.

## Conditions to Reconsider

Reconsider this proposal if a measurement shows an idle pool whose previous jobs match the urgent priority while tiers outlast `add`, or if a change to deferred leaf clear removes stale bits at the last job's priority. M1 is unmeasured because macOS cannot pin threads to fixed cores.
