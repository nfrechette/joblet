# Owner-Only Root Bit Clear

## Purpose

On `independent` at 32 threads, the root scan costs 39%; see [steal_order_policies.md](../details/steal_order_policies.md#root-scan-cost-on-shapes-that-need-no-stealing). About two of every three root clears by idle thieves are redundant because multiple thieves load the same stale bit and each clears it. If only the owner clears its root bit, idle thieves stop remote writes. Correctness holds because a set bit may lie, and the owner clears it on its next empty walk.

## Measurements

On 2026-11-20, a scratch switch in one binary (`87566c5`, weight 0, five alternated rounds) cut root clears from 0.0131 to 0.0035 per node. At the same time, thieves visited a stale root bit 0.0342 times per node (vs 0.0242). Best traversal at 32 threads vs baseline:

* `independent` -1.1% (rounds overlap), `stencil` -3.4%, `random` -1.1%
* `all_to_all` +40.5% (30517us to 31537us vs 21726us to 21882us)

At 16 threads, `all_to_all` reads +2.0% and the other three shapes stay within 1.5%.

## Why It Lost

Remote root clears are not the scan's bottleneck. A 73% cut in root clears improved `independent` by only 1.1%, while stale bits stayed set longer and slowed `all_to_all` by 40.5%. Idle thieves likely visit an empty subtree repeatedly until its owner walks again (unmeasured).

## Conditions to Reconsider

Reconsider this rule if per-cache-line fill counters show that most root-scan fills hit the root mask line rather than victim subtree lines.
