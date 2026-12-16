# Descent Split, Tail Calls, and ABI Layout

The descent divides removal into three functions by priority: **whoever picks a subtree also picks its priority.** `try_remove_from_subtree` executes local priority checks and cross-checks; `try_remove_from_root` reads each victim's subtree mask so stale root bits stay in its loop; and `try_remove_from_subtree_at_priority` executes only the drain.

Key properties:

* **The local path tail-jumps to `try_remove_from_root` directly on a miss**, passing the priority where it stopped and the root mask it just read (minus its own bit). An empty local scan returns immediately without starting a root scan, saving 1.5ns on `bm_remove_miss`.
* **The root scan exhausts a priority before dropping to the next.** On a miss, it clears that victim's bit from its local mask copy and retries the same priority. When dropping to a lower priority, it reloads the full root mask and starts at the local subtree, improving all 12 cells of `bm_priority_mix` by +0.4% to +6.5%.
* **The priority split cut `bm_remove_steal` from 20.5ns to 14.0ns (-32%), `bm_remove_miss` from 8.2ns to 6.3ns (-23%), and sped up `bm_scaling_steal` by 14% to 41%.**
* **Testing `tree_pending_work_mask == 0` first** answers both "is our bit set?" and "is any other bit set?" in 6 instructions instead of 8, cutting Zen+ `bm_remove_miss` by 11.9% and `bm_remove_hit` at `low` by 5.7%.
* **`clear_set_root_work_mask` avoids a redundant root-mask load** when the caller already loaded the root mask, and passing the subtree by reference removes one callee-saved register push on Win64.

## Tail call contract

Several cold helpers use `JOBLET_FORCE_NOINLINE` so their hot callers stay frameless leaf functions. This works only if every exit to a cold helper compiles to a tail jump (`b` / `jmp`) instead of a call (`bl` / `call`). A single non-tail call forces a prologue on every path.

Check the `joblet_codegen` object (not a linked test binary) with `otool` or `llvm-objdump`. CTest enforces the core edges through `joblet_codegen_tail_calls`.

Expected tail jumps (for `k_split_drain == true`):

```text
try_remove -> try_remove_from_root                                          jump
try_remove -> clear_root_work_mask_and_retry                                jump
try_remove -> drain_local                                                   jump
try_remove -> try_remove_spilled_joblet_on_miss                             jump
try_remove -> invalid_context_trap                                          jump
drain_local -> drain_local_retry                                            jump
drain_local -> finish_removal_slow                                          jump
drain_local_retry -> try_remove_from_root                                   jump
try_remove_from_subtree_at_priority -> ..._retry                            jump
try_remove_from_subtree_at_priority -> finish_removal_slow                  jump
try_remove_from_subtree_at_priority_retry -> finish_removal_slow            jump
try_remove_from_root -> try_remove_spilled_joblet_on_miss                   jump
try_remove (masked) -> try_remove_from_subtree_at_priority                  jump
try_remove (masked) -> try_remove_masked_slow                               jump
try_remove (masked) -> try_remove_masked_held                               jump
try_remove (masked) -> invalid_context_trap                                 jump
try_remove_masked_held -> try_remove_masked_slow                            jump
try_remove_spilled_joblet_on_miss -> try_remove_spilled_joblet              jump
add -> add_with_empty_cache                                                 jump
add -> publish_work_masks_above_leaf                                        jump
add -> invalid_context_trap                                                 jump
add (batch) -> add_batch_to_full_leaf                                       jump (call on Win64)
add (batch) -> invalid_context_trap                                         jump
add_to_full_tree -> add_to_full_subtree                                     jump
add_to_full_tree -> evict_or_spill_joblet                                   jump
add_to_full_subtree -> evict_or_spill_joblet                                jump
add_to_full_subtree -> publish_work_masks_above_leaf                        jump
add_with_empty_cache -> add_to_full_tree                                    call (caller already has a frame)
```

When `k_split_drain` is `false`, `drain_local_unsplit` calls the drain and tail-jumps to `try_remove_from_root`. `[[clang::musttail]]` cannot enforce most edges because caller and callee signatures differ; see [musttail_attribute.md](../graveyard/musttail_attribute.md).

## Win64 argument packing

The descent passes six values to the drain: `this`, context, subtree reference, subtree index, priority, and subtree mask. AArch64 passes eight register arguments and System V passes six, but **Win64 passes only four**. Spilling two arguments onto the stack forced a `0x38`-byte stack frame on `try_remove` and caused store-to-load interlocks across every descent call. Alternate calling conventions (`sysv_abi`, `__regcall`) clobber XMM registers and fail; see [win64_descent_calling_convention.md](../graveyard/win64_descent_calling_convention.md).

**`JOBLET_PACK_DESCENT_ARGS` (enabled on Win64 x86-64 only) packs `subtree_index` and `priority` into one 32-bit word and drops the subtree reference**, fitting all four Win64 registers:

* `priority` sits in the low `k_descent_priority_bits` bits because the drain reads it first; `subtree_index` sits above it.
* `finish_removal_slow` packs `entry_index`, the leaf-empty flag, and `priority` into one 32-bit word (`k_finish_entry_shift = k_descent_priority_bits + 1`).
* In `single_subtree` trees, unpack folds `subtree_index` to compile-time `0`.

On Zen+ (`x86-64-v3`, medians over 15 repetitions), packing keeps `try_remove` frameless and improves `bm_remove_hit` by **-13.9% to -16.9%**, `bm_remove_miss` by **-9.5%**, `bm_remove_steal` by **-6.1%**, and `bm_add_remove_pair/resident:0` by **-12.5%** (AMD uProf confirms 24 fewer cycles per pair by removing frame instructions and store-to-load interlocks).

For the same Win64 4-register rule, `add_with_empty_cache` reads `context.m_subtree_index` from `context` instead of taking a fifth parameter, restoring frameless tail calls on `add` (56 instructions, no frame, 0 calls).

## Owned bit publish

Leaf publish and free-bit release set bits that the calling thread exclusively owns. Because those bits are guaranteed clear, adding the bit mask (`fetch_add`) produces the same result as `fetch_or` with no carry. On x86-64, `fetch_add` compiles to one `lock xadd` (6.47ns on Zen+) instead of a `lock cmpxchg` loop (7.95ns).

* `joblet_impl::fetch_set_owned_bits` implements this with a debug `assert((old_word & owned_bits) == 0)`.
* Call it only for leaf work bits and leaf free bits that the caller owns. Parent mask bits may already be set and must keep `fetch_or`.
* The returned `old_word` is in the atomic's modification order, so `old_word == 0` tests stay sound under [unconditional parent writes](work_mask_invariant.md#unconditional-parent-writes).

Moving single `add`'s rare subtree/root cascade out of line into `publish_work_masks_above_leaf` removes the last register push from `add` on Win64 (28 instructions, zero stack accesses) and improves Zen+ remove-and-add pairs by 4.7% to 4.8%. Batch `publish_entries` keeps its cascade inline via `publish_work_masks_above_leaf_in_place` because batch add has work after publishing and an out-of-line call emitted a 10-register frame on AArch64 (+4.7% on `bm_add_batch` run of 1).

## Drain split

Previously, three cold calls inside the drain (`clear_work_masks` for an empty first leaf, `clear_work_masks` after emptying a leaf, and `try_give_entry_to_spilled_joblet`) forced an 8-register, `0x58`-byte frame with 6 spill slots on Win64, plus a second frame on `drain_local`. All those stack stores had to drain before the reservation's `lock cmpxchg`.

**`k_split_drain` (default `true`) splits the drain so the hot first-leaf fast path holds no function calls and stays frameless on AArch64 (with no frame or calls on Win64):**

* Empty first leaf tail-jumps to `drain_local_retry` or `try_remove_from_subtree_at_priority_retry`.
* Leaf clear or spilled work tail-jumps to `finish_removal_slow` (which loads the joblet pointer itself so the caller does not keep it live across a non-tail call).
* On the packed ABI, the subtree reference is derived at the deferred-clear site rather than at the drain head.
* `try_remove_from_first_leaf` is force-inlined into `drain_local` (whose retry falls back to the root scan) and `try_remove_from_subtree_at_priority` (whose retry returns `nullptr`).
* When `k_split_drain` is `false`, `_unsplit` functions compile the single-function drain (distinct names because MSVC cannot match out-of-line overloads by `requires` clause alone).

On Zen+, the drain split improves local removals by **-5.7% to -13.2%** (equalizing all four priorities at 9.67ns), remove-and-add pairs by **-5.3% to -8.0%**, `bm_scaling_local` by **5.4% to 11.0%**, and `bm_task_graph` at 16 threads by **6% to 10%** on three of four shapes.

### M1 Max drain split behavior

On the M1 Max, the drain split removes 36 instructions per removal and improves `low` by 3.6%, while empty-body drains at the top three priorities measure +4.3% to +8.9% slower because the M1 overlapped the old frame with the latency chain. On realistic cache-missing payloads (random loads from 256MB), the split is neutral-to-faster (-0.9% to -3.1%).

For synthetic stack-spin payloads (`spin()` through a stack slot), the split reduces out-of-order overlap between consecutive jobs by ~24ns to 27ns because running both a multiply chain and a store-forwarding chain simultaneously fills two scheduler classes and triggers `MAP_STALL_DISPATCH`. Across a 10-payload matrix (80 cells), `k_split_drain = true` wins in 25 cells and loses in 4 (three of which are short `stack` jobs). Callers with short stack-spin jobs can set `k_split_drain` to `false`.

## Relaxed priority walk without RCpc

`k_relaxed_priority_walk` loads the walk's subtree and root masks `relaxed` and places one acquire fence on the exit that enters the drain (miss and root-scan exits need no fence because their targets re-read with acquire or RMW). **It defaults to `true` on AArch64 without `__ARM_FEATURE_RCPC` and `false` everywhere else.**

Without RCpc (such as iOS arm64 targets), acquire loads compile to `ldar` (RCsc, waiting on older release stores) instead of `ldapr`. `k_relaxed_priority_walk` cuts `try_remove` from 12 `ldar` instructions to 4 `ldar` (on the cold root-clear path) plus one `dmb ishld`.

* **On Apple A10X (no RCpc, 3 cores):** every row improves by **-13.0% to -93.3%** (`bm_remove_miss` -93.3%, `bm_remove_hit` -19.2% to -65.1%, `bm_add_remove_pair` -50.8%), with zero regressions above 0.1% across all 104 rows.
* **On M1 Max (with RCpc):** relaxed loads hurt multi-threaded mixed workloads (+0.9% to +4.0% on `bm_priority_mix` at 5 to 8 threads, +1.8% on 8-thread `random`, -0.5% to -8.1% on `bm_priority_latency` loaders), so M1 Max keeps acquire loads; see [relaxed_priority_walk_fence.md](../graveyard/relaxed_priority_walk_fence.md).
