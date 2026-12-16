# Thief Leaves the Last Joblet of a Leaf

## Purpose

On `independent` at 32 threads, the root scan costs 39%; see [steal_order_policies.md](../details/steal_order_policies.md#root-scan-cost-on-shapes-that-need-no-stealing). When a thief steals a leaf's last joblet, it empties the leaf and forces subsequent root publishes. If a thief skips a leaf's last joblet, it avoids those steals and the follow-up mask writes.

## Measurements

On 2026-11-20, a scratch switch in one binary (`87566c5`, weight 0, five alternated rounds) removed 70% of steals. Best traversal at 32 threads vs baseline:

* `random` -8.3%, `independent` -2.9% (rounds overlap), `stencil` -2.7%
* `all_to_all` +21.3%

At 16 threads, `random` reads -9.0%, `all_to_all` +9.4%, and `independent` and `stencil` stay within 1.5%. See the comparison table in [steal_order_policies.md](../details/steal_order_policies.md#root-scan-cost-on-shapes-that-need-no-stealing).

## Why It Lost

A default policy cannot accept a 21.3% loss on `all_to_all` to gain 8.3% on `random` (the `all_to_all` cause is unmeasured). In addition, a 70% cut in steals improved `independent` by only 2.9%.

## Conditions to Reconsider

Reconsider this rule for a caller whose workload matches `random` rather than `all_to_all`. Because steal masks operate on subtrees rather than leaves, this needs an opt-in tree setting.
