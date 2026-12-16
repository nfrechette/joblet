# Caller Guard for Priority Order Under a Steal Mask

## Purpose

A tiered steal policy never widens while its own subtree has work. Before masked `try_remove` enforced priority order internally, a narrow tier hid higher-priority remote work. On Zen+, `bm_priority_latency_steal` served zero `realtime` or `normal` probes at 15 loaders. Two caller-side guards restore priority order without tree changes and stay in that benchmark as `steal 7` and `steal 8` for reference.

## Prototypes

* **Urgent first:** calls `try_remove` across all subtrees for urgent priorities (every priority above `low`) before the tiered call.
* **Periodic:** widens one call in 16 to all subtrees, which bounds wait in calls (so wait time grows with job duration).

## Measurements

Both guards serve probes in default-walk time (1.3us to 1.7us median), but both add overhead to every acquire. With no probes present, loader throughput drops relative to plain tiers:

* urgent first: -4.2% at 15 loaders and -8.0% at 31 loaders (from the extra call per acquire)
* periodic: -2.4% at 15 loaders and -2.8% at 31 loaders

See [priorities.md](../benchmarks/steal_policy.md#how-long-urgent-work-waits-under-a-steal-mask).

## Why the Tree Rule Replaces Them

The built-in priority rule costs nothing on a hit, 0.05ns on an ordinary miss, and 1.2ns on a blocked-tier miss. It needs no urgent-priority list or period, and it serves urgent work as soon as any busy worker calls. See [steal_order_policies.md](../details/steal_order_policies.md#priority-ordering-under-steal-masks).

## Conditions to Reconsider

Reconsider the urgent-first guard for a caller that needs an idle worker to take urgent work immediately before its tiers widen. Urgent-first does that while the tree rule waits for tiers to widen on idle workers. Under default settings, however, a worker whose previous job had lower priority still sees urgent work immediately; see [priority_mask_skip_tiers.md](priority_mask_skip_tiers.md).
