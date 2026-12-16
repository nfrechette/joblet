# Leaf entry state packed into bit fields of one word

## Goal

A leaf holds five 64-bit masks: four work masks (one per priority) and one free mask. An entry's round trip executes four read-modify-writes: claim a free bit, set the work bit, clear the work bit, and set the free bit. On Zen+, that costs **25.7ns** at 6.42ns per `fetch_or`. [The counter work](../benchmarks/task_graph.md#zen-counters) identifies locked instruction count as the primary cost on the uncontended row, rather than cache traffic.

This idea packs each entry into a bit field of one word to merge all five masks into one word. Because fields do not overlap inside the word, the goal was to keep transitions as `fetch_or` and `fetch_and` instead of compare-and-exchange. This belongs to the same family as the priority bit-scan idea. The other two tested encodings are [one byte per entry](byte_per_entry_leaf.md) and [the 128-bit merge](merge_leaf_masks_128bit.md).

## Why 3 bits fail and 4 bits work

One used bit plus two priority bits use all eight codes and leave no **reserved** state between slot claim and joblet pointer store. Without that state, `fetch_or(used)` advertises the entry at `realtime` before the pointer exists, so a remover can take an uninitialized entry. Direct state codes do not fix this because a transition from `reserved` to `work at realtime` sets one bit and clears another, which requires compare-and-exchange.

**4 bits keep every transition a pure OR or pure AND.** The field layout is `{published, priority_hi, priority_lo, claimed}`:

| transition | operation |
| --- | --- |
| free to claimed | `fetch_or(claimed)` |
| claimed to published at p | `fetch_or(published \| p << 1)` |
| published to in-removal | `fetch_and(~published)` |
| in-removal to free | `fetch_and(~(claimed \| priority))` |

This puts 16 entries in one 64-bit word. **It also keeps both cascade tests**, unlike the byte encoding: each read-modify-write returns the full leaf state in a register, so the caller can test whether another entry stays published at that priority without an extra load. A plain store returns no prior value, and a separate load of the parent violates [the work mask invariant](../details/work_mask_invariant.md).

## Why it fails

**Packed fields share a word, so no write can use a plain store.** A plain store that clears `published` for one entry overwrites the other 15 fields. The round trip still executes four read-modify-writes, the exact cost of the current layout:

| | today | 4-bit fields |
| --- | --- | --- |
| add, claim | `free_joblet_mask.fetch_and` | `fetch_or(claimed)` |
| add, publish | `pending_work_mask[p].fetch_or` | `fetch_or(published \| p)` |
| remove, claim | `pending_work_mask[p].fetch_and` | `fetch_and(~published)` |
| remove, release | `free_joblet_mask.fetch_or` | `fetch_and(~(claimed \| priority))` |
| | **4, at 25.7ns** | **4, at 25.7ns** |

**It saves zero atomics and cuts capacity.** Subtree capacity drops from 4096 joblets to 1024 at 4 bits per field (or 1344 at 3 bits). [The byte encoding](byte_per_entry_leaf.md) saves atomics for the exact reason this fails: each byte has its own address, so publish and release become plain stores at 1.14ns instead of 6.42ns.

Four smaller costs also weigh against it:

* **The search is slower, and SIMD over bytes beats it.** The search costs 2.04ns at 4 bits and about 3.1ns at 3 bits, against 0.71ns for a mask load plus `scan_bit_from` in the same program. AVX2 over one byte per entry runs in 1.58ns against its 1.03ns baseline because loads, compares, and movemasks pipeline, while SWAR forms a dependent ALU chain.
* **The obvious SWAR match is wrong, and the exact match costs an extra operation.** `(x - low) & ~x & high` lets a borrow from a target field propagate into the next field, which flags a field of 1 above a match. On random words, that fails 99391 times in 16 lanes at 4 bits and 568155 times at 3 bits. Because borrows travel upward, the lowest flag is valid on an unmasked word, but the descent masks fields below the bias lane and exposes false positives. The exact borrow-free form `~(((x & sat) + sat) | x | sat)` (with `sat` one below each field's top bit) prevents cross-field carries. At 3 bits, it also needs `& high` because 21 fields leave bit 63 unused and complement sets it. **The 2.04ns figure above measures the exact form**; an earlier pass used the borrow form and passed only because of its test data.
* **21 entries is not a power of two.** The descent bias splits a flat index into three 6-bit lanes with shifts and masks. A width of 21 turns those into multiply and divide instructions on every successful removal. Only 16 is practical, which is a second reason to reject 3 bits.
* **One word instead of five saves nothing in memory.** The five masks already share one cache line, and on Zen+ four locked operations on one line cost the same as on one address: 25.83ns against 25.88ns.

The only gain is one word instead of five, which turns the four-priority test into one load instead of four. [descent_and_tail_calls.md](../details/descent_and_tail_calls.md) prices the entire unrolled priority loop at about 1ns, which sets the upper bound on any gain.

## What would revive it

Another requirement for per-entry state in the leaf would revive this. The 4-bit encoding uses 7 of its 16 codes, so an extra state (such as a tag or steal marker) fits at zero extra cost instead of a sixth mask. Note that the spare space is in codes, not bits: there is no room for the version counter that [the 128-bit merge](merge_leaf_masks_128bit.md) needs against ABA.

A machine where locked read-modify-writes are cheap enough that four atomics do not dominate could also change the trade. Zen+ prices an atomic at [about 6.3ns](../benchmark_zen_plus.md#an-atomic-read-modify-write-costs-about-65ns-here-and-it-explains-most-of-this-document), whereas M1 prices one at 1.8ns, so M1 is the right target for any future test.
