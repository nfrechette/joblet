# Per-Priority Branches to Prevent Speculative Root Line Bounces

## Purpose

Because one set of branches serves all priorities, a mixed workload mispredicts. We hypothesized that speculative execution down a mispredicted branch reaches a root mask write (clear or publish) and bounces the root cache line even when the path never retires. Proposed fixes were per-priority code copies, a caller hint for common priorities, or a predictor in the context.

## Experiments

We changed nothing in the tree. Three measurements on Zen+ (2026-11-19) tested the premise:

* A scratch program ran a ~600-instruction dependent chain followed by a 50% branch whose body touched a cache line held by another core (random branch = ~25% wrong-path execution; patterned branch = right path only).
* We ran `bm_priority_mix` under AMD uProf at 1, 8, and 16 threads.
* We built scratch binaries with `lfence` before (blocks speculation) vs after (control: lets speculation run with a similar slowdown) each of the four root mask writes (`clear_set_root_work_mask` clear and restore, `clear_work_masks` restore, and publish).

## Measurements

* **Zen+ moves a cache line speculatively for `lock or` and loads, not plain stores.** In the scratch program, the line moves 0.50 times per step on the right path. Wrong-path `lock or` raises that to 0.75, wrong-path load to 0.77, and wrong-path plain store stays at 0.50.
* **Mixed rows mispredict while the control does not.** Mispredicts per operation: `mix:0` reads 0.007 to 0.09 across all thread counts; `mix:1` reads 0.69 to 0.76 (1 thread), 2.8 to 2.9 (8), and 3.6 to 4.6 (16); `mix:2` reads 0.97 to 1.07 (1), 3.3 to 3.5 (8), and 4.8 to 4.9 (16). At 1 thread, extra mispredicts explain 4ns to 5ns of the 19ns `mix:1` overhead.
* **`lfence` after writes cuts the same cache-line traffic as `lfence` before writes.** Cross-core CCX fills per operation at 8 threads on `mix:1`: 12.2 to 13.3 (no fence), 7.5 to 8.1 (fence before), 8.4 (fence after). At 16 threads, both fenced arms read 10.7 to 13.0 and match on every cell. Speculation causes no measurable extra traffic; the fence throttles contention.
* **EBP sample profiles cannot attribute the branch.** Without IBS, samples skid to retirement and report 2.2 mispredicts per 1000 instructions uniformly across functions.

## Why We Rejected It

The premise fails on the target workload. Mixed rows write root masks on the right path (adds publish a newly occupied priority and removals clear it again), and speculative wrong paths add no measurable line fills. Per-priority code copies still need a branch on priority that mispredicts on the same random draw and speculatively runs the wrong copy's root write.

## Side Result: Pauses Around Root Writes

**A pause around root writes speeds up contended mixed rows while it slows 1-thread runs.** Median of 8 repetitions, two alternated rounds, ns per operation:

| arm | 8 threads, mix 1 | 8 threads, mix 2 | 16 threads, mix 1 | 16 threads, mix 2 | 1 thread, mix 1 | 1 thread, mix 2 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| no fence | 130.5 | 144.1 | 192.1 | 202.9 | 36.0 | 37.6 |
| fence before every root write | -14.0% | -17.3% | -14.9% | -15.7% | +28.4% | +32.9% |
| fence after every root write | -9.7% | -11.8% | -11.7% | -13.9% | +49.0% | +56.3% |
| fence before the publish only | -10.5% | -12.8% | -7.0% | -8.0% | +10.2% | +19.3% |
| fence before the clear only | -5.6% | -7.4% | -9.4% | -9.5% | +9.9% | +12.1% |

With `lfence` before every write, `mix:0` stays within 0.6% at 8 and 16 threads (no root writes) and slows 6% at 1 thread. That result led to the gated pause in [work_mask_invariant.md](../details/work_mask_invariant.md#gated-pause-after-a-contended-root-clear).

## Conditions to Reconsider

Reconsider this idea for a workload with rare right-path root writes that still mispredicts into them, confirmed by a gap in cross-core fills between `lfence` before vs after writes. M1 is unmeasured because its counters do not report cross-core fills.
