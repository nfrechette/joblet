# Round-barrier parking workarounds on M1

On M1, the benchmark harness `worker_team_t` round barrier parks on 0.1% to 5.5% of rounds at 8 workers (the P-core count). Because all 8 P-cores hold active workers in the spin loop, the main thread waits on the E-cluster or until a worker exhausts its 250us spin budget and parks; see [benchmark_m1_max.md](../benchmark_m1_max.md#why-the-round-barrier-parks-here-and-what-a-park-costs). We evaluated three harness changes and kept the default barrier.

## Yields in the round barrier

Both variants ran on commit `6276daa` with barrier probes at `--benchmark_min_time=0.1s`:
* **Yield once per 256 pauses:** `spin_backoff_t::pause` calls `std::this_thread::yield()` at each clock check until the spin budget expires.
* **One yield from the last worker out:** `signal_done` yields once after it wakes the main thread.

| row, 8 workers | base | yield per 256 pauses | last worker yields |
| --- | ---: | ---: | ---: |
| `bm_task_graph`, shape 0, us | 316.8 | 371.8 | 337.5 |
| `bm_task_graph`, shape 3, us | 2114.3 | 2493.4 | 2155.8 |
| `bm_scaling_steal/consumers:6`, us | 42.8 | 42.5 | 43.1 |
| `bm_scaling_steal/consumers:7`, us | 45.0 | 56.0 | 48.0 |
| `bm_fork_join`, shape 0, branching 8, us | 215.8 | 308.3 | 250.5 |

Yield per 256 pauses cut parks on `bm_task_graph` shape 0 from 2.9% to 0.4%, but workers that yield miss the next round release (slowest worker started 7.5us to 173us late on normal rounds vs 0.5us to 1.2us at baseline), slowing four of five rows by 17% to 43%. A single yield from the last worker raised park rates on four of five rows and still delayed that worker by 1.5us to 15us. On Windows, `SwitchToThread` finds no peer on a pinned core. Neither OS hands the core to the main thread through a yield.

## QoS class for the main thread

The `worker_team_t` constructor set the main thread QoS class before it started the workers (all workers use `QOS_CLASS_USER_INTERACTIVE`), on the same commit and method:

| row, 8 workers | base | user interactive | utility | background |
| --- | ---: | ---: | ---: | ---: |
| `bm_task_graph` shape 0, park rate | 2.9% | 2.3% | 3.2% | 4.7% |
| `bm_scaling_steal/consumers:7`, park rate | 0.9% | 1.9% | 6.9% | 0.6% |
| `bm_fork_join` shape 0, park rate | 1.8% | 2.1% | 2.5% | 2.5% |
| main thread wake, ordinary round, us | 15 to 23 | 15 to 22 | 16 to 103 | 19 to 26 |
| main thread wake, round that parks, us | 165 to 222 | 183 to 229 | 197 to 228 | 382 to 784 |

* **User interactive changes nothing:** The scheduler does not preempt a worker in its spin loop for a main thread at the same QoS.
* **Utility slows ordinary rounds:** Ordinary wake time rose from ~20us to 77us-103us without fewer parks.
* **Background reveals the cause without a fix:** Background threads run only on the E-cluster, where parked-round wakes jump to 382us-784us (E-cluster wake latency from idle). In baseline, the main thread likely takes the P-core freed at 250us before the E-cluster wakes.

## Raise the spin budget to 1ms

We rejected a ~1ms spin budget without a build:
* **Small ceiling:** A parked worker starts 38us to 64us late (~0.3% of `bm_task_graph` mean at 8 workers), and best-of discards most of it.
* **Starvation risk:** `spin_backoff_t` keeps its budget well below untimed inter-round gaps so waiters do not starve the thread they wait on. A 4x budget raises that risk on every row.
* **No help on Zen+:** At 32 threads on Zen+, the slowdown occurs on non-parking rounds when the main thread preempts a worker on its logical core; see [benchmark_zen_plus.md](../benchmark_zen_plus.md#when-the-round-barrier-parks-here-and-what-it-costs-a-32-thread-cell).

## What would revive it

An OS API that hands a yielded P-core straight to the woken thread or keeps the E-cluster awake, or a mean-metric benchmark with very short rounds where 38us-64us park wakes dominate.
