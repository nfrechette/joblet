# LOCK BTS and LOCK BTR for reservation

## Goal

`[Single Bit Reservation]` replaced a whole-word compare-and-exchange with a `fetch_and` that clears one bit, because 64 entries share the word and unrelated operations forced retries. That retry argument is valid.

On x86-64, however, the retry loop remains. A `fetch_and` whose full return value is read compiles to a `lock cmpxchg` loop, so the reservation still retries under contention. This idea replaces it with `lock btr`, which clears one bit, returns the previous bit in the carry flag, never retries, and needs no mask.

## Compiler behavior and source blockers

Clang emits `lock bts` and `lock btr` automatically whenever code uses a read-modify-write result **only** to test the modified bit, even with a runtime bit index. It emits **zero** of them in this library across all three branches because every site reads more than one bit:

| branch | `lock cmpxchg` | of those, in the drain | `lock or` | `lock and` | `bts`/`btr` |
| --- | ---: | ---: | ---: | ---: | ---: |
| `main` | 23 | 2 | 24 | 16 | 0 |
| `free-entry-cache` | 30 | 2 | 29 | 18 | 0 |
| `free-entry-cache-release-side` | 32 | 3 | 31 | 18 | 0 |

**An MSVC intrinsic or inline assembly buys nothing under Clang.** Under MSVC proper, which emits the loop even for a single-bit test, it helps only after the source stops reads of the other 63 bits.

Three categories of sites read extra bits, and only one can change:

* **Every `old == 0` test must stay.** The publish cascade and the free release's full-to-not-full test depend on the return value of their read-modify-write, as `[Unconditional Parent Writes]` requires. A `lock bts` followed by a separate load creates the exact store-buffer race that stranded work twice.
* **Every batched site cannot change.** A multi-bit run has no carry flag. This covers the release cache flush, `try_reserve_free_entries_by_scan`, and batch publish.
* **The two reservations can change.** The removal reservation checks `old == bit` to decide whether to clear, and that check is only a hint.

## Implementation

We tested the removal reservation behind `JOBLET_RESERVE_BY_BIT_TEST` on `main` at three settings:

| setting | reservation | empty test |
| --- | --- | --- |
| 0 | `fetch_and`, whole word read back | from that word |
| 1 | `lock btr`, bit only | a fresh load of the word |
| 2 | `lock btr`, bit only | the mask the scan already holds |

Setting 2 avoids the load after the locked instruction in setting 1, which otherwise waits for the lock to retire. `(leaf_pending_work_mask & ~joblet_bit_within_leaf) == 0` needs no memory load because the scan already holds that mask, and Clang compiles it to `(mask & -mask) == bit`.

Drop of the exact empty test cannot strand work. It only gates a clear: if a leaf is falsely treated as non-empty, its work bit stays set (which is valid) and the next descent clears it. If a leaf is falsely treated as empty, `clear_work_masks` re-checks the leaf and restores the bit. Both settings pass all 52 unit tests, including both stranding stress tests.

Both settings replace one `lock cmpxchg` with one `lock btr`, which reduces `try_remove_from_subtree_at_priority` from two `lock cmpxchg` loops to one. No other function changes.

## Microbenchmark: both lowerings cost the same

Uncontended, one thread, pinned, 20 million iterations on one word, best of five:

| read-back from the clear | ns |
| --- | ---: |
| the whole word, so a `lock cmpxchg` loop | 7.706 |
| the one bit, so a `lock btr` | 7.652 |
| nothing, so a `lock and` | 6.405 |

**The compare-and-exchange loop adds zero cost until a retry occurs.** Both forms execute one locked operation, and the loop's extra load and branch disappear beside it. On a local drain, the owner thread sees no retries, so there is nothing to gain. The 1.25ns gap above a blind `lock and` is the cost of any result read-back, which a reservation must do to learn whether it won.

`lock btr` with a register bit index is **not** slow microcode on Zen+, which disproves our initial guess.

## Hot-path layout cost

Because `lock btr` reports success in the carry flag, Clang branches out of line on the hit path and falls through on the miss path:

```text
  bf: lock
  c0: btrq %rcx, (%r9)
  c4: jb   0x120          <- the common case, 0x5c bytes away
  c6: movq (%r9), %rax    <- the miss falls through
```

Setting 0 does the reverse: it falls through on a hit and jumps away on a miss. A source rewrite with `[[unlikely]]` and `continue` on the miss produces byte-identical code; source structure cannot fix the lowering.

## Benchmark results

7 interleaved rounds, three arms, rotated order. A row appears below only when every arm has a round spread under 5% (39 of 76 rows):

| row, ns per operation | 0 | 1 | 2 | 2 against 0 | spread |
| --- | ---: | ---: | ---: | ---: | ---: |
| `bm_scaling_local/threads:8/joblets:64` | 5.002 | 5.673 | 5.385 | -7.7% | 4.5% |
| `bm_scaling_local/threads:16/joblets:64` | 2.533 | 2.691 | 2.711 | -7.0% | 2.7% |
| `bm_scaling_local/threads:4/joblets:1024` | 10.14 | 10.77 | 10.82 | -6.7% | 3.8% |
| `bm_priority_mix/threads:16/mix:0` | 2.602 | 2.706 | 2.749 | -5.7% | 2.2% |
| `bm_scaling_local/threads:32/joblets:1024` | 1.581 | 1.653 | 1.665 | -5.3% | 0.4% |
| `bm_priority_mix/threads:16/mix:2` | 207.1 | 212.8 | 210.4 | -1.6% | 1.3% |
| `bm_remove_miss` | 3.886 | 3.886 | 3.889 | -0.1% | 1.9% |
| `bm_scaling_burst/threads:16/burst:8` | 46.15 | 45.49 | 45.77 | +0.8% | 4.6% |
| `bm_scaling_steal/consumers:8` | 44.05 | 43.86 | 43.39 | +1.5% | 4.0% |
| `bm_scaling_steal/consumers:16` | 54.36 | 50.88 | 50.65 | **+6.8%** | 1.2% |

Setting 1 loses a median of 3.3%, and setting 2 loses a median of 4.0%, ahead of setting 0 on only 4 of 39 rows. `bm_remove_miss` does not reserve and stays flat, which confirms clean comparison.

## Where it gains, and why losses are real

Steal rows gain. `bm_scaling_steal/consumers:16` improves by 6.8% at setting 2 with a 1.2% spread, the tightest in the set. Other steal and stream rows point the same way (`consumers:31` by 21%, `consumers:2` by 5.6%, `bm_scaling_stream/consumers:31` by 6.5%), but each has an 11% to 15% spread and cannot stand alone.

This matches the microbenchmark: retries occur only when multiple threads contend on one leaf word, which happens on steal rows and not on local drains.

A 3% to 4% loss matches Zen+'s code-layout noise floor, and we did not run an alignment sweep. Two facts indicate the loss is real: settings 1 and 2 are separate binaries that both lose by similar amounts (placement noise does not correlate), and the inverted hot-path branch is a direct result of `lock btr` code generation.

## Qualification to `[Single Bit Reservation]`

That design note reads as if retry overhead applies on every architecture. On ARM, `ldclr` returns the full word in one instruction with no retry, so single-bit clear strictly beats compare-and-exchange. On x86-64, full-word read-back compiles to a compare-and-exchange loop that **adds no measurable cost until threads contend on one leaf**. Single-operation reservation is not required on x86-64.

## What would revive it

* A workload dominated by steals. The one clean win is 6.8% on `bm_scaling_steal/consumers:16`, so a steal-heavy caller could re-enable this switch.
* A new x86 CPU where `lock cmpxchg` and `lock btr` do not cost the same (7.71ns against 7.65ns here). Measure that pair first on any new part.
* A compiler that keeps the carry-flag hit path inline instead of an out-of-line jump. If the hot path fell through, local drains would lose nothing and steals would keep their win.
