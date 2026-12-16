# Single-priority root scan with caller retry

## Goal

`try_remove_from_root` scans the priority passed to it; if no subtree holds work there, it drops to the next priority and reloads the full root mask. That reload is the only reason the scan can visit our own subtree, because both callers clear our bit before they pass the mask.

This idea stops the scan at its initial priority. The caller entered the root scan because our own subtree was empty **at that priority** while another subtree had work; if that remote work vanished, we should next check our own subtree at lower priorities. A miss return lets the caller's retry check our own subtree through `try_remove_from_subtree`, which inlines framelessly into `try_remove`.

## Gains

**Self-steal becomes impossible by construction.** The scan only holds a mask with our bit cleared, so `try_bulk_steal_from_subtree` can assert that the victim is remote instead of a runtime test. Calls to `try_bulk_steal_from_subtree` dropped from 13930 to 7477 over one test-suite run. It also removes the outer loop and mask reload from `try_remove_from_root`, while **`try_remove` (113 instructions) and `add` (38 instructions) stay frameless** with tail jumps. All 74 unit tests pass with the assert enabled in debug builds.

## Costs that reject it

**Every cell of `bm_priority_mix` slows down by 5.7% to 24%, and the loss grows with thread count**, over five interleaved rounds:

| cell | with the drop | one priority |
| --- | ---: | ---: |
| `joblets:1024 mix:1` 4 threads | 1.658e7 | 1.564e7 |
| `joblets:1024 mix:1` 8 threads | 1.104e7 | 8.82e6 |
| `joblets:64 mix:1` 8 threads | 1.101e7 | 8.77e6 |
| `joblets:64 mix:2` 7 threads | 1.076e7 | 8.51e6 |
| `joblets:64 mix:2` 8 threads | 1.068e7 | 8.08e6 |

The all-normal control, `bm_remove_hit`, and `bm_remove_miss` do not move, which isolates the priority drop as the cause. **Remote work vanishes frequently under concurrency.** At four or more threads, another worker often takes the work before we reach it, and the retry re-walks four subtree masks and up to four root masks where the priority drop read one word.

`bm_scaling_steal` also drops 15% to 17% at two and three consumers even though it uses one priority. The extra root-mask read during the priority drop likely acted as accidental backoff that spaced thieves apart (unmeasured).

## What would revive it

A cheaper retry that avoids a full re-walk of higher priorities -- for example, a returned resume priority instead of a restart at `realtime`. That state would have to fit inside `try_remove` without a stack frame.
