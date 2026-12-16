# Prefetch the entry cache line from the descent bias

## Purpose

`joblet = m_joblets[entry_index]` is the last load in a removal, and the descent runs it only after the reservation succeeds. The thread that added the joblet wrote that word, so on a steal the cache line is dirty in another core. Because the bias names an entry before the descent starts, an early prefetch in the drain can overlap with the leaf mask load and the reservation. A wrong address fetches one unused line with no architectural effect. The target row is `bm_remove_steal`, which has the largest single-operation gap against oneTBB in the platform document.

## Prototype

We added a `JOBLET_PREFETCH_READ` macro beside the other three compiler support macros in `joblet_utils.h`, and one prefetch in `try_remove_from_subtree_at_priority`. The prefetch sits inside the leaf loop in front of the leaf mask load, not at the head of the drain. That placement already knows the exact leaf and still runs before both the mask load and the reservation. Only the entry inside the leaf stays a guess. Because `m_joblets` holds one pointer per entry, one cache line covers 16 entries, so the guess only needs to land in the correct group of 16.

The static cost is 6 instructions, all inside the drain. `try_remove`, `drain_local`, `try_remove_from_root`, and `add` stay unchanged, and 45 of 45 tests pass.

## Counter results

`bm_counters_steal` refutes the premise. Per operation, over 21426 iterations:

| counter | library | with prefetch |
| --- | ---: | ---: |
| `INST_ALL` | 149.66 | 155.66 |
| `L1D_CACHE_MISS_LD` | 0.161 | 0.205 |
| `L1D_CACHE_MISS_LD_NONSPEC` | 0.033 | 0.080 |
| `CORE_ACTIVE_CYCLE` | 45.47 | 44.77 |

A complete removal costs only 0.16 load misses. The premise assumed one miss on the entry line per steal. In fact, the whole descent -- root mask, subtree mask, leaf mask, entry, and free mask -- misses once per six operations. The descent reads `m_joblets` in index order at 16 entries per line, and the hardware prefetcher already handles a sequential walk. `bench_counters.cpp` notes the same fact: the pool is contiguous and the drain walks it in index order.

The prefetch increases the miss count instead of a reduction. `L1D_CACHE_MISS_LD` rises by 27%, and `L1D_CACHE_MISS_LD_NONSPEC` rises by 143%. It fetches lines that the descent does not use, and an empty leaf pays for a prefetch before the mask load shows that the leaf is empty.

`INST_ALL` rises by exactly 6.00, which matches the static count. This confirms that the row averages cleanly and that the two miss columns are reliable.

## Wall-clock results

Interleaved arms, best of 5 rounds for the pair and 3 for the sweep, under `caffeinate -dimsu`:

| row | library | with prefetch | delta |
| --- | ---: | ---: | ---: |
| `bm_remove_steal` | 30554.38 | 30516.74 | -0.12% |
| `bm_scaling_steal/consumers:1` | 31108.78 | 31662.08 | +1.78% |
| `bm_scaling_steal/consumers:2` | 22202.78 | 22257.22 | +0.25% |
| `bm_scaling_steal/consumers:3` | 38278.37 | 40035.56 | +4.59% |
| `bm_scaling_steal/consumers:4` | 51971.69 | 52518.43 | +1.05% |
| `bm_scaling_steal/consumers:5` | 55125.56 | 55372.44 | +0.45% |
| `bm_scaling_steal/consumers:6` | 51396.29 | 51392.22 | -0.01% |
| `bm_scaling_steal/consumers:7` | 55036.03 | 56346.54 | +2.38% |

No point improves. The instruction count alone explains the loss: 5 of the 6 instructions run on each leaf iteration, which adds about 0.4ns to a 25ns operation and matches the ~1% slowdown in the sweep.

## What would revive this idea

A better address or placement will not revive this idea. It needs a workload where the entry line misses. Two layout facts prevent that here: `m_joblets` holds pointers (16 per line), and the descent reads it in index order. A tree that stores joblets by value, or a descent that reads entries out of order, would justify a new test. The shuffle in `bm_counters_cold_steal` does not create either condition: it shuffles which pool object each pointer targets, not the order in which the descent reads the array.

The gap in `bm_remove_steal` stays open. These counters show that load misses do not cause it: 45.47 cycles for 149.66 instructions is about 3.3 instructions per cycle. The steal path is issue-bound, not memory-bound, so future work must reduce the instruction count.
