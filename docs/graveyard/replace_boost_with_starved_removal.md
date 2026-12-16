# Replace boost_n With Starved Removal

## Purpose

Starved removal (`k_starved_removal_period`) gives starved priorities a throughput floor without a heartbeat thread. If it gave every guarantee of `boost_n`, we could remove `boost_n`, its context, `k_boost_spilled_first_period`, and its example. Both platforms measured both approaches in [priorities.md](../benchmarks/starvation.md#how-long-a-starved-removal-lets-starved-work-wait).

## Where Both Approaches Match

When the population fits inside the tree, both give a floor where wait time equals population divided by floor on both platforms. Both reach every joblet, keep maximum wait near the median, and cost the stream under 1%.

## Advantages of Starved Removal

* It needs no heartbeat thread and never writes a worker-owned leaf cache line.
* Under overflow on Zen+, period 1000 costs the stream 0.3% at 31 workers, vs 5.3% to 6.3% for `boost_n`. On M1, period 1000 reads 4.5% under its strict control at 7 workers, with the two controls 3.3% apart.
* Each context sets its own period, so foreground threads can stay strict.
* It reaches work in any subtree through the root scan. In contrast, `boost_n` raises priority without a subtree move (unmeasured, because both rows keep `low` work in workers' own subtrees).

## Why Starved Removal Does Not Replace boost_n

**The two floors use different units.** `boost_n` promotes N joblets per caller clock tick regardless of job duration. Starved removal promotes 1 removal in P, so its rate drops as jobs get longer. With near-empty benchmark jobs, period 1000 yields 1370 joblets/ms at 31 workers. With 50us jobs, 31 workers run ~620,000 removals/s and period 1000 yields only ~0.6 joblets/ms. When job durations vary, no fixed P bounds wait time, whereas a heartbeat thread does.

**`boost_n` keeps strict priority order on every removal.** Starved removal breaks strict priority once per P removals per context, so it defaults to off.

Because each provides a guarantee the other cannot, both stay in the library.

## Conditions to Reconsider

A time-based starved removal (a context countdown against a clock) gives a time-bounded floor without a heartbeat thread. However, it needs either a clock read on the hot path or a clock that the caller ticks.
