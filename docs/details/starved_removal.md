# Starved Removal

When `k_starved_removal_period` is non-zero, one `try_remove` call per context period serves a priority strictly below the highest active priority instead of strict top-down priority order. Unlike `boost_n`, starved removal does not mutate joblet priorities and runs directly on worker threads. It defaults to `0` (disabled) because it relaxes strict priority order.

## Codegen and overhead

* **When disabled (`0`), generated code is unchanged:** `joblet/codegen/joblet_codegen.cpp` produces the exact same 97 functions instruction for instruction.
* **When enabled, `try_remove` adds four instructions and stays frameless:** load countdown, decrement, store, and tail-jump to `try_remove_starved`.
* **Fallback avoids double-counting:** on a miss, `try_remove_starved` falls back directly to `try_remove_from_subtree` (not `try_remove`), which would decrement the countdown a second time.
* **Countdown overhead is negligible:** with contexts configured strict (`period == 0`), throughput reads +1.0% to +3.3% above the boost control on M1 Max ([benchmarks/priorities.md](../benchmarks/starvation.md#m1-max-starved-removal)) and -0.7% to +2.3% on Zen+ ([benchmarks/priorities.md](../benchmarks/starvation.md#zen-starved-removal)).

## Rules and per-priority cursors

* **Priority 0 is never passed over.** If priority 0 holds work, starved calls fall back to an ordinary removal. Served priorities lie strictly below the highest active priority (at least 1), so trees with fewer than three priorities reject a non-zero period via `static_assert`.
* **Waiting priorities rotate equally.** Each starved call picks the next non-empty priority after the last served one so a permanent `low` backlog cannot starve `normal`.
* **Each served priority keeps its own descent bias and residency count.** Using the context's ordinary descent bias locked starved turns to the same lanes (reaching only 6.25% to 18.75% of `low` joblets on 1 worker). Swapping a per-priority cursor into the context for the resident scan sweeps in entry order without moving the ordinary cursor, reaching 100% of joblets in ~1 lap (`test_joblet_tree_starved_removal.cpp` verifies this). Per-priority cursors cost 8 bytes per priority; a 4-priority context still fits in one 128-byte cache line.
* **Spill lists and resident entries take turns per priority.** Checking spill lists first starved resident entries under overflow (reaching only 5.7% of `low` joblets at 7 workers). A per-priority turn bit alternates between the two stores, with each falling back to the other on a miss.
* **Masked `try_remove` participates in starved turns** within its `priority_mask` and `steal_mask` via `try_remove_starved_masked`, and falls back to `try_remove_masked` on a miss.

## Single-stream spill phase-lock

A deterministic single-worker overflow stream advances a 256-entry spill list by 1 joblet per operation. With alternating turns, the list advances by `2 * period` between consecutive spill turns, so distinct spilled joblets served equal `256 / gcd(2 * period, 256)` (for example, 16 at period 1000). Multiple workers break this phase-lock immediately (7 workers reach 99.99% at period 1000). Because real streams rarely advance at an exact constant rate, this single-stream lock is accepted.

## Promises and open gaps

* Priority 0 is never bypassed; at most one call per period per context relaxes strict order.
* The guarantee is a rate (~removals divided by period per worker), not an age bound.
* The period is per context and survives `initialize`. Setting `0` keeps strict priority order on that thread.
* Running joblets still control yielding through `contains_below`.
* Short periods (< 1000, where clock reads dominate the benchmark) and multi-second Zen+ overflow tails are not yet measured.
