# Bulk steal tuning variants

The library uses bulk steal; see [bulk_steal.md](../details/bulk_steal.md) for its full design. We tested four variants. Each variant loses a property that the current design keeps.

## Take the whole leaf

An `exchange(0)` on the victim leaf work mask takes up to 64 joblets in one atomic operation. This variant gives the highest raw steal throughput, but it starves resident populations.

`bm_scaling_steal` gains +30% to +50% at three to seven consumers, compared to +11% to +24% for the library design. However, `bm_fairness_one_subtree` reports 81% to 97% `coverage_failure_pct` on 9 of 12 rounds. Every other arm reports 0.00% on all 12 rounds. That metric tracks the share of resident joblets that never run once.

When a thief empties a leaf, it clears the leaf bit in the subtree and root masks. Thieves then stop visits to that victim. When the owner removes and re-adds joblets in its own full leaf, no thread sweeps the other leaves in that subtree.

**What would revive it:** A workload that only drains work and has no resident re-add population. A measurement of coverage against residency would define that boundary.

## Cap the steal at 16 instead of 32

A cap of 16 keeps coverage, with `bm_fairness_one_subtree` at 0.00% on 11 of 12 rounds. However, it loses the steal speedup. At seven consumers, it gains +3% against +26% at a cap of 32, and per-operation cost increases by half.

After a thief takes 16 entries from a 64-entry leaf, 48 entries remain. The next thief selects the same leaf and keeps the contention queue while it pays migration cost. The speedup requires the thief to drain enough of the leaf so the next thief moves to another leaf. A cap of 16 does not do this.

## Require more than one lost reservation

A single lost reservation CAS arms bulk steal. That slows the 2-consumer cell of `bm_scaling_steal` by 24% when two thieves collide on a leaf with low contention. We tested two hysteresis counts:

* **Two losses inside one removal:** This rarely triggers because the rescan usually succeeds on the second attempt. `bm_scaling_steal` drops to +0% at four consumers and +2.4% at seven consumers, while two consumers still read -4.8%.
* **Two losses across removals in the context:** This halves the trigger rate. It moves two consumers by only 2% (7.46e7 items/s vs 7.28e7, baseline 9.57e7). At the same time, four consumers drop from +19.3% to +12.9%, and seven consumers drop from +18.7% to +11.8%.

The 2-consumer cell is not a threshold problem. Baseline peaks at 9.6e7 items/s at two consumers, compared to 3.8e7 to 6.0e7 items/s at higher consumer counts. No queue forms at two consumers, so the cost of a pointer run copy does not pay off. To detect that case, the code must track wins as well as losses, which adds work to the hot path.

## Disarm bulk steal on refusal

When a thief skips a leaf with fewer than `k_bulk_steal_min_joblets` entries, it returns to the same leaf on its next removal. It refuses that leaf once per entry as it drains (1074, 915, 723, 565, 421, 330, and 275 refusals at leaf populations 1 through 7 in one suite run -- one third of all calls). A clear of `m_bulk_steal_armed` on refusal caps that at one refusal per arm cycle for one store on an already-rejected path.

**It slows `bm_scaling_steal` by 2.7% to 4.3% at five to seven consumers** and is neutral on priority rows. A disarm on a sparse leaf stops the thief from a bulk steal of the next full leaf, which is usually nearby under contention because a lost reservation armed the flag. Refusals are cheap, while an active arm flag is valuable.
