# Hoist all descent mask loads before the first branch

## Purpose

`try_remove` unrolls the four priorities. Each copy of the walk issues one `ldapr` of the subtree mask before it branches and one `ldapr` of the root mask after it branches. The subtree masks sit on one cache line at offsets 0, 8, 0x10, and 0x18. The root masks sit on separate cache lines at offsets 0, 0x100, 0x200, and 0x300. A full miss reads five cache lines through eight loads, and each load sits behind the branch of the priority above it. This idea assumed that those eight loads form a dependency chain, and that a hoist to the top of the function lets a miss issue them in parallel.

This variant already existed from the low-priority investigation on Zen+, where it brings `realtime`, `high`, and `normal` within 0.4% and drops their retire stall to `normal`'s 41% -- see [the loop shape](../details/cache_line_padding.md#zen-single-thread-measurement-and-retire-stalls). We judged it there on priority spread alone and had not measured it on the miss path.

## Benchmark results

Three arms, alternated round by round in one session on M1 Max, with `try_remove` at 113 instructions in the library:

| arm | `try_remove` | acquire loads before first walk branch | full miss path |
| --- | ---: | ---: | ---: |
| library | 113 | 1 | 44 instructions |
| all eight hoisted | 119 | 8 | 44 instructions |
| four subtree masks only | 116 | 4 | 44 instructions |

The code generation matches the goal. All eight loads issue back to back, no arm adds a stack frame, and the extra six or three instructions sit on cold paths: three `mov` instructions place the subtree mask for the drain hand-over, and three `add` instructions rebuild a root mask address inside the repair path.

**There is no gain on a miss.** `bm_remove_miss` costs 5.64ns in the library and 5.74ns with all eight loads hoisted (1.8% slower). On a miss, the branch predictor predicts all four branches accurately and all five cache lines stay in L1, so the core already issues the loads in parallel. Program order did not block them.

**The cost on hits is 23% to 30%.** `bm_remove_hit` swept over priority, ns per operation:

| arm | realtime | high | normal | low | `remove_miss` |
| --- | ---: | ---: | ---: | ---: | ---: |
| library | 9.16 | 8.79 | 8.93 | 11.29 | 5.64 |
| all eight hoisted | 11.27 | 11.47 | 11.62 | 11.78 | 5.74 |
| four subtree masks only | 8.77 | 8.87 | 9.75 | 11.35 | 5.43 |

`bm_scaling_burst` shows the same loss on the wind down. Drain microseconds, best of three rounds:

| arm | 8 | 64 | 512 | 2048 |
| --- | ---: | ---: | ---: | ---: |
| one thread, library | 0.500 | 1.040 | 5.250 | 19.67 |
| one thread, all eight hoisted | 0.542 | 1.250 | 6.750 | 25.38 |
| eight threads, library | 1.580 | 2.170 | 7.120 | 23.92 |
| eight threads, all eight hoisted | 1.620 | 2.330 | 8.620 | 29.88 |

At a burst of 8 across eight threads, the 64-miss wind down takes the largest share of the window, and the hoist is 2.5% slower there too. The hoist loses at every burst size and every thread count.

## Why it fails

**The cost tracks how early the walk exits.** The hoist adds four shared-line reads and three same-line reads to a removal that otherwise reads one word. `realtime` pays the most, `low` pays 4.3%, and the four priorities compress to a 4.5% spread instead of 28%. Unlike on Zen+, the arms converge at `low`'s cost instead of `normal`'s.

**Half the idea fails the same way.** A hoist of only the four subtree masks reads one cache line and adds no new line, yet it gains only 0.21ns on the miss while it slows a `normal` hit by 9.2% and every burst of 512 or more by 4% to 5%. Three extra load uops and three extra live registers cost time on a short path, and `bm_scaling_burst` adds at `normal`, so both benchmarks slow down on the same cell.

## What would revive this idea

These measurements come from M1 Max, whose core reorders across four predicted branches. A core with a smaller reorder window, or a workload where root mask reads contend and miss L1, could behave differently -- the Zen+ result already shows different behavior there. To revisit this idea, measure `bm_remove_miss` and the `bm_scaling_burst` wind down first, and stop if either fails to improve. The priority spread alone is a diagnostic, not a win.
