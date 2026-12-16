# Adapt deferred leaf clear per context

## What it was for

`k_defer_cached_leaf_clear` bets that the next `add` on the context arrives before another thread reads the stale subtree bit. It cuts `stencil` by 31% to 36%, while it slows `bm_task_graph_chain` by ~30%; see [work_mask_invariant.md](../details/work_mask_invariant.md#deferred-cached-leaf-clear). We considered an adaptive mode that disables deferral in a context while its bets lose. It would use the old mask returned by `fetch_or` in `publish_work_masks_above_leaf_in_place` as a free signal (bit set means bet won; bit clear means a descent cleared it). We did not build this in the tree.

## What we counted

On 2026-11-25, a scratch build (`3f25c25`, M1, thread-local counters, one process per row) measured bet outcomes ("self" means the owner cleared the bit; "other" means another thread cleared it):

| row | won | lost, other | lost, self | not settled |
|---|---:|---:|---:|---:|
| chain, 1 thread | 100% | 0 | 0 | 0 |
| chain, 2 threads | 22.6% | 77.4% | 0 | 0 |
| chain, 4 threads | 22.2% | 77.8% | 0 | 0 |
| chain, 8 threads | 26.7% | 73.3% | 0 | 0 |
| `stencil`, 4 threads | 78.2% | 2.7% | 19.1% | 0 |
| `stencil`, 8 threads | 75.9% | 5.1% | 19.0% | 0 |
| `random`, 8 threads | 30.3% | 15.3% | 54.4% | 0 |
| `bm_priority_mix` mix 1, 8 threads | 76.9% | 1.3% | 9.1% | 12.7% |
| `bm_scaling_local`, 1 joblet, 8 threads | 100% | 0 | 0 | 0 |

* **A ~50% win rate separates the shapes:** chain wins 22%-27%, while `stencil`, mixed priorities, and drained local populations win 76%-100%. Each lost bet costs ~1 empty descent per idle thread (1.0 at 2 threads, 2.8 at 4, and 5.9 at 8).
* **A miss flag does not work:** in chain, the active context hit on 99.7%-99.97% of its previous calls because only idle threads miss.
* **Implementation cost is high:** a context parameter in the cascade hits the Win64 4-argument limit (`this` + 3). A new test in `finish_removal` touches the frameless drain leaf. Disabled deferral also produces no signal without periodic probes, which adds two tuned parameters per platform.
* **Static rows cannot benefit:** single-shape benchmarks always favor one static mode. Adaptation helps only when workload shape changes mid-run.

## Why it lost

`run_chain_traversal` spins with `cpu_relax` and never parks, so idle workers read stale bits continuously. **Once workers park, the loss disappears and deferral wins the chain too.**

`bm_task_graph_chain_park` (`bench/sources/bench_park.cpp`) parks idle workers after 32 misses (the same count as `examples/render_thread_and_workers`). On 2026-11-25 (M1, 5 rounds, best ns/node, `defer:1` / `defer:0`):

| protocol | 1 | 2 | 4 | 8 |
|---|---:|---:|---:|---:|
| spin | 56.5 / 65.0 | 124.0~[140.6] / 85.8 | 192.9 / 125.1 | 461.2~[518.1] / 218.6~[395.4] |
| mutex | 56.8 / 65.3 | 74.1~[96.6] / 87.3~[99.4] | 102.6~[129.5] / 127.3~[155.8] | 197.2~[264.5] / 265.5~[286.5] |
| event count | 56.7 / 65.0 | 68.7 / 77.0 | 76.1 / 90.8~[102.6] | 250.8~[327.1] / 328.4~[404.5] |

```sh
python3 bench/report.py --filter 'bm_task_graph_chain_park' --cols threads --metrics best_ns_per_op,sleeps_per_node,wakes_per_node --rounds 5
```

* **Both park protocols turn the 44%-111% spin loss into a win at every thread count:** default deferral is optimal whenever workers park.
* **Workers rarely sleep (<=0.07 sleeps/node):** backoff after 32 misses lowers the poll rate enough to remove contention even before a thread sleeps. Disable deferral only for pools that poll forever without a park path.
* **Scope limit:** we measured only 32-miss backoff on M1; longer spin budgets and Zen+ are unmeasured.

## What would bring it back

A backoff sweep (32, 256, 4096, 65536 misses at 2, 4, 8 threads) or a Zen+ run that shows realistic spin budgets still lose under deferral. It would also need a mixed-phase benchmark (a wide phase followed by a serial tail).
