# Track one idle mask bit per sleeper instead of per subtree

## What it was for

Under `k_idle_wake`, `m_idle_subtree_mask` tracks one bit per subtree (at most one awake worker per subtree). A prototype on 2026-11-28 tracked one bit per idle worker instead (sleeper index < 64). That let any `add` wake any idle worker even when another worker on that subtree was already awake.

## Why it lost

* **Same hot-path cost:** on Zen+, `bm_add_wake_check` read 8.20ns versus 8.89ns control, which matches the per-subtree design.
* **Extra caller state and hard cap:** callers had to manage sleeper indices below 64 plus an overflow word past 64 sleepers. The per-subtree design reuses the context's current subtree index.
* **Redundant wakes under aliased workers:** on `bm_task_graph_chain_park_aliased` at 4 threads on Zen+, per-subtree cut wakes per node from 0.68 (event count) to 0.13 and ran 44% faster on the best round.
* **Narrow advantage:** it helps only in pools that cannot observe waits that block (such as progress-detector pools), where per-subtree delays a replacement wake by at most one detector period.

## What would bring it back

A pool that heavily oversubscribes subtrees, cannot wrap waits that block for subtree handover, and measures a real latency regression from one progress-detector period.
