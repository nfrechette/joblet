# Implementation Details

This directory records the design rationale, invariants, protocols, and measurements behind `joblet`. Each file covers one mechanism or architectural decision.

## Masks, memory order, and liveness

- [The work mask invariant](work_mask_invariant.md) -- Bottom-up publishing, unconditional parent writes, cascade cost, per-priority root lines, deferred cached leaf clear, and the gated root-clear pause.
- [The free mask invariant](free_mask_invariant.md) -- Leaf and subtree free masks, allocation hint with direct probe, unconditional parent writes, and the free subtree mask for borrows.
- [Single bit reservation and acquire memory order](reservation_memory_order.md) -- `fetch_and` single-bit reservation and why all five reservation sites use `acquire` instead of `acq_rel`.
- [Miss and parking guarantee](miss_and_parking_guarantee.md) -- Exact in-flight guarantee for `try_remove` misses, the safe event-count parking proof, and extra conditions for masked removal.
- [The idle subtree mask](idle_subtree_mask.md) -- Opt-in `k_idle_wake` per-subtree idle mask that eliminates external event-count fences on x86 and preserves locality on wake.

## Topologies

- [Single-subtree tree](single_subtree_tree.md) -- Two-level `single_subtree` topology with no root level for single-consumer or low-core workloads.
- [Multi-domain tree](multi_domain_tree.md) -- Four-level `multi_domain` topology (up to 4096 subtrees across 64 domains), protocol rules, and root-scan load-chain optimizations.

## Allocation, batching, overflow, and tags

- [The free entry cache](free_entry_cache.md) -- Per-context add cache and release cache, local transfers, pointer vs index encoding, aliased co-residency, mixed-priority steal cost, and caller flush rules.
- [Batch add](batch_add.md) -- Multi-joblet `add` overload, partial-win reservation, why the library omits an internal batch cap, and publish-group distributions.
- [The spill list](spill_list.md) -- Local-only eviction, intrusive lock-free stack and FIFO drain lists under `spill_claim`, and per-subtree spill counts with lazy masks.
- [Three-bit joblet tags](joblet_tags.md) -- Zero-storage 3-bit tags in resident pointers and spill `m_state`, plus why `joblet_ptr_t` is an incomplete pointer for Win64 ABI.

## Starvation defense

- [Priority boost](boost.md) -- Heartbeat-driven `boost_n`, in-place entry boost, flat entry-order sweep, spilled-first turns, and overflow sweep tail.
- [Starved removal](starved_removal.md) -- Opt-in periodic lower-priority removal on worker threads, priority-0 protection, per-priority cursors, and store alternation.

## Descent, codegen, and stealing

- [The descent bias](descent_bias.md) -- Flat-index bit-lane encoding, carry stepping, `scan_bit_from` codegen details, and the per-leaf residency bound (`k_max_leaf_residency`).
- [Descent split, tail calls, and ABI layout](descent_and_tail_calls.md) -- Priority-split descent, the tail-call contract, Win64 argument packing, owned-bit `fetch_add` publish, drain split, and relaxed priority walk without RCpc.
- [Bulk steal](bulk_steal.md) -- Contention-armed batch stealing, seating in the thief's subtree, thresholds, and interaction with the residency bias.
- [Masked removal](masked_removal.md) -- Restricted `try_remove` with priority and steal masks, frameless search, priority-inversion prevention (`try_remove_masked_held`), and shared-bias caveat.
- [Steal order policies and locality tiers](steal_order_policies.md) -- Caller-side topology tiers, 250ns tier measurements, page separation between worker buffers on Zen+, and root-scan cost on `independent`.

## Memory layout and API design

- [Cache-line padding and the 128-byte floor](cache_line_padding.md) -- Why `joblet_thread_context_t` carries `alignas(k_false_sharing_size)`, why the floor is 128 bytes even when compilers report 64, and the Zen+ retire-stall measurements.
- [Object model and thread registration](object_model_and_registration.md) -- Caller-owned `joblet_tree_t` and `joblet_thread_context_t`, explicit subtree binding, single `context.m_tree != this` guard, and allocation via `operator new` or `make`.
- [Compiler-driven entry-point inlining](entry_point_inlining.md) -- Why `add`, `try_remove`, and `boost_n` omit `JOBLET_FORCE_NOINLINE` so callers' compilers choose per site.
- [Template parameters: priority count and settings](template_parameters.md) -- Supporting 1 to 15 priorities, priority narrowing casts, `joblet_tree_settings_t` inheritance, ODR safety, and zero-cost `if constexpr` / `requires` dispatch.
