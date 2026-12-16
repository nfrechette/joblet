# Three ways to prevent leaf atomic serialization

## Goal

A leaf keeps its four work masks and its free mask on one cache line, and both `add` and `try_remove` write that line twice. `add` claims a free bit and publishes a work bit; `try_remove` claims a work bit and releases the free bit. If atomics to one cache line serialize, the two writes of an add stall against each other, and the next add's first write stalls against the previous add's last write.

Three designs followed from that premise:

1. Move the free mask to its own cache line, separate from the work masks.
2. Keep the layout, and alternate the descent bias and allocation hint between two leaves so a run of adds cycles through four mask words instead of two.
3. Keep the layout and bias, and replace each release read-modify-write on publish with a release fence plus a relaxed read-modify-write.

One microbenchmark refutes the first two designs, and the full benchmark refutes the third.

## Recurrence distance sweep

[What an atomic costs](../benchmark_m1_max.md#what-an-atomic-costs-here-and-one-number-is-not-enough) measured the same word against a different word with no points between them. This sweep measures **recurrence distance** (how many operations pass before a thread hits the same address again) against address stride:

| ns per uncontended 64-bit `fetch_or`, K words in turn | K=1 | K=2 | K=3 | K=4 | K=6 | K=8 | K=16 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| stride 8, all of one line, release | 6.89 | 3.46 | 2.30 | 2.21 | 2.20 | 2.21 | 2.20 |
| stride 128, one granule each, release | 6.95 | 3.47 | 2.32 | 2.21 | 2.20 | 2.19 | 2.19 |
| stride 256, release | 6.89 | 3.48 | 2.30 | 2.19 | 2.21 | 2.21 | 2.20 |
| stride 8, relaxed | 2.13 | 1.04 | 0.95 | 0.94 | 0.95 | 0.94 | 0.94 |

**Stride has zero effect at any distance, which refutes design 1.** Eight words on one cache line cost the same as 256 separate granules. Serialization happens per address, not per cache line, so a separate cache line for the free mask saves nothing.

**The curve reflects latency versus throughput.** Same-address latency is about 6.9ns and pipeline throughput is one per 2.20ns, so K distinct addresses hide latency until K reaches 4. `max(2.20, 6.9/K)` predicts 3.45ns at K=2 and 2.30ns at K=3, which matches the measured 3.46ns and 2.30ns.

**That also sizes design 2 without code.** One leaf gives two addresses at one priority, so two leaves give K=4 (the throughput floor); four leaves add no further gain. On paper, that drops four atomics from 3.46ns to 2.19ns each, or about 5ns per round trip.

## Implementation of design 3

We built only design 3 and routed all nine mask-set sites through one helper:

```cpp
JOBLET_FORCE_INLINE static uint64_t set_bits_release(std::atomic<uint64_t>& mask, uint64_t bits)
{
	std::atomic_thread_fence(std::memory_order_release);
	return mask.fetch_or(bits, std::memory_order_relaxed);
}
```

**This substitution is sound.** `[Unconditional Parent Writes]` relies on the release: a clearer's `acq_rel` `fetch_and` reads our value and synchronizes with our release. A release fence sequenced before a relaxed read-modify-write synchronizes with any acquire operation that reads the stored value, so the pairing holds. The modification-order part does not depend on memory order because any read-modify-write joins the modification order. All 56 unit tests pass, including both stranding stress tests, and disassembly changes from 41 `ldsetl` to 36 `dmb` plus 36 `ldset`.

**The fence must sit immediately before each write and cannot move to the top of a cascade.** A parent repair must order after this thread's own write to the child; a fence before the child write does not order them. One fence per write also keeps the common non-cascade path to one fence.

Reservations kept their `acq_rel` read-modify-writes here. The fence form priced them at 1.89ns against 3.46ns, but their acquire half guards the entry access that follows the reservation rather than a publish, so we treated it separately.

**We later removed the release half of reservations instead of a fence substitution.** A reservation needs acquire order, and nothing synchronizes with its release. All five reservations now use `acquire` (`ldclra` on M1) with no fence. That removes 12% from a remove-and-add-back pair and 11% to 18% from every `bm_scaling_local` cell with no node work. This does not contradict the fence result: a fence moves the store wait to another instruction, whereas release removal removes the wait. See [reservation_memory_order.md](../details/reservation_memory_order.md).

## Measurements

Best of 5 rounds with the arms alternated:

| row | `main` | fence | delta |
| --- | ---: | ---: | ---: |
| `bm_add`, four priorities | | | +0.7% to +3.0% |
| `bm_add_remove_pair/resident:0` | 70157 | 66830 | -4.7% |
| `bm_add_remove_pair/resident:63` | 45565 | 44730 | -1.8% |
| `bm_remove_hit`, four priorities | | | -2.1% to +7.0% |
| `bm_remove_miss` | 12052 | 12056 | 0.0% |

`bm_remove_miss` runs no publish and stays flat, which confirms clean comparison. `bm_add` slows down, and `bm_remove_hit` swings 9 points across four identical-work priorities, which is measurement spread rather than a real effect.

## Why all three fail

**Operation distance is not time distance.** The microbenchmark puts atomics back to back, so K=2 recurs every 7ns. A real `add` puts the allocation scan, the joblet pointer store into `m_joblets`, and the cascade test between its two writes. That work already exceeds the 6.9ns latency window, so the tree already runs at the 2.20ns throughput floor. The sweep measured a hazard that the real code does not hit.

The same conclusion refutes design 2: a wider gap beyond the latency window buys nothing.

**The fence is not free in real code either.** A `dmb` in an empty loop costs less than a `dmb` right after the joblet pointer store, which explains why `bm_add` slowed down.

## Zen+ behavior

[The 128-bit leaf merge](merge_leaf_masks_128bit.md) gives Zen+'s answer. One locked read-modify-write costs 6.47ns, **four on one line cost 25.83ns, and four on four lines cost 25.88ns**. Four distinct addresses cost four times one, so locked operations do not pipeline on Zen+ and recurrence distance saves nothing.

Both machines reject design 1 (stride has no effect). Both also reject design 2 for opposite reasons: Zen+ cannot pipeline distinct addresses, and M1 already has enough work between atomics to fill the latency window.

## What would revive it

Any change that shrinks the gap between a leaf's two writes requires a new test. Batch add moves the opposite way (one `fetch_and` and one `fetch_or` per run, with no recurrence). An encoding that removes the allocation scan between the two writes, or merges them into one write -- such as [one byte per entry](byte_per_entry_leaf.md) or [the 128-bit merge](merge_leaf_masks_128bit.md) -- must measure this again because it changes the gap between atomics.

## Reproduction note

A head-to-head test uses two binaries, and uncommitted edits follow `git checkout` across branches. Our first pass accidentally built both arms from the same source, which gave identical hashes and plausible near-zero deltas. **Always compare binary hashes before measurement**, or stash changes first. Neither `machine.py` nor `sleep_guard.py` catches this mistake.
