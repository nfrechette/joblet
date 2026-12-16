# Broader work mask clear deferral variants

The library ships a narrow deferred clear (`k_defer_cached_leaf_clear`): it skips the clear only when the empty leaf matches the context add cache and no lower priority holds work in the subtree. That form cuts `stencil` time by 31% to 36% at eight threads and changes the drained population row from anti-scale to 7.7x over eight threads, while burst rows stay flat; see [work_mask_invariant.md](../details/work_mask_invariant.md#deferred-cached-leaf-clear).

We tested three broader deferral variants. All three fail for the same reason: idle reader threads pay more to discover and clear a stale bit than the writer thread saves.

## Unconditional work mask clear deferral

An allocation that takes the last entry of a leaf does not mark the leaf full, which saves 37% on a remove-and-add-back pair. The removal equivalent lets any removal that empties a leaf leave the subtree bit set, and lets a later descent clear it. This stays valid under `[Joblet Publishing]` and passes both liveness stress tests, but loses more than it gains (medians of 7 repetitions):

| row | eager | deferred | delta |
| --- | ---: | ---: | ---: |
| `bm_add_remove_pair/resident:0` | 36.04 | 32.67 | -9.4% |
| `bm_add_remove_pair/resident:63` | 30.34 | 30.87 | +1.7% |
| `bm_scaling_burst/threads:1/burst:8` | 88.34 | 103.12 | +16.7% |
| `bm_scaling_burst/threads:4/burst:8` | 49.78 | 59.40 | +19.3% |
| `bm_scaling_burst/threads:7/burst:8` | 44.26 | 62.73 | +41.7% |

The loss occurs at frame end when every thread spends its drain budget on an empty tree and polls the stale root bit. The single-thread row slows by 16.7% with no contention, so the wasted descent causes the loss rather than root-line traffic. Standard deviation also grows (0.88 to 3.05 at one thread, 4.10 to 80.00 at three threads). The free-mask version works only because no thread polls free masks and free masks have no root level.

## Root-only clear deferral

This variant clears the leaf bit in the subtree mask as usual, but leaves the root bit set when the subtree becomes empty. Both the local path and the root scan clear a stale root bit over an empty subtree.

The library's narrow deferral beats this form on both gain and loss:
* It cuts `stencil` time at eight threads by only **15.2%**, against 31.4% for the library form.
* It removes the root write on clear, but not on publish: the next add still sees an empty subtree mask and writes the root.
* It adds mixed-priority regressions that the library's lower-priority test avoids: +7.7% to +20.3% on the uniform mix of `bm_priority_mix` (2 to 8 threads) and +2% to +18% on `bm_task_graph_chain`.

An older counter test in [work_mask_invariant.md](../details/work_mask_invariant.md) also shows that skipping root-level clears raises the share of removals that reach another thread's subtree from 0.24 to 0.74.

## Domain-level clear deferral

This variant applies the root-only idea to a multi-domain tree while it keeps the stale bit out of the owner's local walk. A local removal that empties a subtree leaves the subtree bit set in its domain; when the top mask holds only its own domain, the local walk reads the domain mask out of line and skips a mask that holds only its own bit.

At one thread, `bm_topology_mix` drops from 45.80ns to 33.29ns on `mix:1` (-27.3%) and from 48.86ns to 34.47ns on `mix:2` (-29.5%). However, multi-domain trees target multi-thread workloads, and every row where other threads read the stale bit slows down (Zen+, 2026-12-08, best of 3 alternated rounds):

| row | eager | deferred | delta |
| --- | ---: | ---: | ---: |
| `bm_domain_mix`, `multi_ccx`, 16 threads, `mix:1` | 171.2 | 195.9 | +14.4% |
| `bm_domain_mix`, `multi_ccx`, 16 threads, `mix:2` | 189.4 | 208.4 | +10.0% |
| `bm_domain_mix`, `multi_ccx`, 32 threads, `mix:1` | 138.3 | 148.3 | +7.2% |
| `bm_domain_mix`, `multi_ccx`, 32 threads, `mix:2` | 146.1 | 154.5 | +5.8% |
| `bm_domain_mix`, `multi_one_domain`, 16 threads, `mix:1` | 211.2 | 226.9 | +7.4% |
| `bm_domain_mix`, `multi_one_domain`, 32 threads, `mix:1` | 169.3 | 173.6 | +2.5% |
| `bm_domain_graph`, `independent`, weight 64, 32 threads, `multi_ccx` | 244.7 | 286.7 | +17.2% |
| `bm_domain_graph`, `independent`, weight 64, 32 threads, `multi_one_domain` | 249.2 | 289.3 | +16.1% |
| `bm_domain_steal`, `multi_one_domain` | 15.58 | 16.80 | +7.8% |
| `bm_domain_steal`, `multi_per_thread` | 15.58 | 16.36 | +5.0% |

On `independent` at 32 threads, idle workers read every stale bit at traversal end and erase the entire domain gain (288.7us, matching the default tree). Steals also pay ~1ns for the out-of-line walk test. A variant that clears the stale bit on the owner's next removal was not built because it adds a context test to every `try_remove`.
