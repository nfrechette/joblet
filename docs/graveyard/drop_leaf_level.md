# A shallower tree that drops the leaf level

## Goal

The tree has three levels: a root mask over subtrees, a subtree mask over leaves, and a leaf mask over entries. This idea removes the middle level and lets a subtree hold 256 or 512 joblet entries directly. The goal was a shorter descent (one load and one scan fewer per removal) and a shorter publish (one conditional read-modify-write fewer per add).

## Why the leaf is a word, not a level

Each level is 64 bits wide because a mask is one `uint64_t` read by one `scan_bit_from`. Under a subtree, 256 entries take 4 words per priority and 512 entries take 8 words per priority. The 64-entry group stays. The change removes only the summary word over those words and the cache line that separates them. `joblet_bias.h` enforces the same structure with three static asserts.

This change does not remove a search level. It replaces an O(1) summary with a linear scan over 4 to 8 words packed onto one or two cache lines.

## Gains

* The publish cascade removes one conditional `fetch_or` and removes one full clear, re-check, and restore protocol (`clear_work_masks` disappears, `clear_root_work_mask` stays).
* The descent removes one dependent load, one `scan_bit_from`, and one multiply-add.
* `joblet_bias.h` carries two bias lanes instead of three.
* The tree removes the leaf array. With `k_false_sharing_size` at 256 on M1, 4096 leaves take 1MB of the tree's 3MB.

## Why it does not help

* **The empty test grows by the word count.** Today, "this subtree holds no work at priority p" is one load from a line that holds all four priority masks and `free_leaf_mask`. A flat 512-entry subtree needs 8 loads per priority, or 32 loads to find an empty subtree. That test sits inside the local priority loop and `try_remove_from_root`'s victim loop, which [the descent section](../details/descent_and_tail_calls.md) tunes to single instructions. The add path pays the mirror cost because "this subtree is full" is one load of `free_leaf_mask` today.
* **The scan from a lane is no longer one mask operation.** `scan_bit_from` uses a precomputed mask for all bits at or above the lane and wraps inside one word. Across 8 words, it becomes a wrap-around loop that still ends in a within-word scan. [The descent bias](../details/descent_bias.md) rejects a hand-written rotate for a 0.3ns slowdown, which is the size of the budget this loop spends.
* **The subtree line changes from cold to hot.** Today, the subtree masks and `free_leaf_mask` share a line because they change only when a leaf crosses empty or full. In a flat layout, every thread in the subtree executes `fetch_and` per removal and `fetch_or` per add on that line. Reservations spread across 64 cache lines today, not one or two. `bm_remove_steal` and the burst rows measure that contention, which the padding rule prevents.
* **Capacity drops 8x to 16x.** Total capacity drops from 64 x 4096 = 262144 to 32768 at 512 entries, or 16384 at 256 entries. [When the tree is full](../benchmarks/one_operation.md#m1-max-overflow) shows the cost relative to an 8.85ns add: a spill costs 52% more and an eviction costs 111% more.
* **Preservation of capacity re-adds the level at the top.** More than 64 subtrees do not fit in one root word. To keep capacity, the tree removes a level at the bottom and adds one above the root. That keeps tree depth constant and hurts locality because a thread's own subtree shrinks to one eighth of its size.
* **The leaf level is not the main memory cost.** Today the tree takes about 12 bytes per entry, and 8 of those bytes are the `joblet_t*` in `m_joblets`. A flat 512-entry layout takes about 9 bytes per entry. The pointer array dominates both, so this saves a quarter of a small total. The form in [void pointers and growable tree](void_pointers_and_growable_tree.md) reserves at init and activates on demand without harm to the descent, and saves at most 3.03MB.

## Why SIMD over the wide masks does not change it

A follow-up idea uses SIMD to scan 4 to 8 words at once so the wide empty test matches the narrow one. This addresses only half of one of the six points above:

* **No SIMD atomic read-modify-write exists.** Reservation, publish, clear, and restore stay 64-bit scalar atomics. The widest atomic read-modify-write is 128 bits (`casp` on ARMv8.1 and `cmpxchg16b` on x86-64). Both use scalar register pairs instead of vector registers and cost more than the `ldeor` that `fetch_and` compiles to. AVX2 and AVX-512 have no atomic vector operations. SIMD can pick a word, but cannot reserve a bit in that word.
* **The read side that SIMD helps is already free.** The priority bit-scan entry measured the same class of reduction -- fewer mask loads on the descent -- at 2.95ns at rest and 0.6% under load. Independent mask loads overlap with the dependent atomics.
* **The win splits by platform and is weakest on M1 Max.** For 512 bits, NEON needs 4 loads of 128 bits, a 3-deep OR tree, and a vector-to-scalar move to branch. Because NEON lacks a move-mask instruction, a per-word non-zero bitmask costs a `cmeq`, a `shrn`, and an `fmov`. AVX2 needs 2 loads, a `vpor`, and a `vptest`, which sets ZF with no cross-domain move.
* **A wide load is not atomic, so the invariant needs a new proof.** Candidate selection stays valid because a set bit may lie and the scalar compare-exchange on the chosen word arbitrates. The clear path is harder: a torn read of 8 words can report an empty child that held work at every instant if words drain and refill during the scan. `[Unconditional Parent Writes]` likely preserves liveness because adds publish upward on their own, but that proof spans eight modification orders instead of one and requires formal verification.
* **Other costs stay intact.** Reservations still contend on one or two cache lines, capacity still drops, and capacity preservation still adds a level at the top. A wider read touches more lines that writers dirty.
* **Portability breaks.** Today the tree consists of nine standard headers with no intrinsics. This adds NEON, AVX2, and scalar paths to `try_remove_from_subtree` and `try_remove_from_root`, which already require per-platform codegen tuning.

## What survives

The smaller fanout (256 or 512 entries per subtree) survives without a level drop. Keep three levels and set `k_num_leaf_nodes_per_subtree` to 8 and `k_num_joblets_per_subtree` to 512. The subtree mask uses 8 bits of its word and stays one load. All cache-line properties hold, and batch add and descent keep their shapes. The only edit is in `joblet_bias.h`: the lanes change from 6 bits each to per-lane widths with shifts 0, 6, and 9, and the three static asserts update to match. `lane_and_above_mask` needs no change because bits above the fanout stay zero in a valid mask. That tests whether a smaller subtree steals and drains better without any of the six costs above.

## What would revive it

AVX-512 on a machine that supports it changes the SIMD trade. `vptestmq` writes an 8-word non-zero mask directly into a `k` register, `kortestb` branches on it, and mask registers have their own bit scan. Word selection drops to two instructions with no cross-domain move. Neither test machine supports AVX-512 (M1 Max has NEON only and Zen+ stops at AVX2), so this waits for a third platform.

Before any implementation, run a cheap experiment to price the whole family without a layout change. Pin the allocation scan and the descent to one leaf per subtree, which matches the flat layout's cache-line count. Then run `bm_counters` over `bm_remove_steal` and `bm_remove_miss` and inspect `L1D_CACHE_MISS_ST`. If store misses climb with thread count as [the padding sections](../details/cache_line_padding.md#thread-context-padding) predict, no flat layout is worth the work.
