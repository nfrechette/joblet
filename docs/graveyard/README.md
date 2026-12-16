# Idea Graveyard

This directory records ideas that we tested or evaluated and did not adopt. Each file describes the motivation, the measurements or analysis, the reason for rejection, and what conditions could revive the idea.

## Work mask deferral

- [Broader work mask clear deferral variants](defer_work_mask_clear_variants.md) -- Unconditional, root-only, and domain-level clear deferral all slow multi-thread workloads because idle readers pay more to clear stale bits than writers save.
- [Adapt deferred leaf clear per context](adaptive_deferred_clear.md) -- Adds hot-path complexity that becomes unnecessary once idle workers park, where default deferral also wins the chain workload.

## Tree and leaf layout

- [A shallower tree that drops the leaf level](drop_leaf_level.md) -- Shortens the descent, but increases empty tests, concentrates cache-line contention, and cuts capacity 8x to 16x.
- [Leaf entry state packed into bit fields of one word](pack_leaf_entry_bitfields.md) -- Merges five leaf masks into 4-bit entry fields in one word, but keeps all four read-modify-writes and cuts subtree capacity to 1024 entries.
- [One byte per entry in place of a leaf's five bit masks](byte_per_entry_leaf.md) -- Turns publish and release into plain stores, but loses on M1 Max and Zen+ from instruction count, steal cache misses, batch add loss, and wide-read stalls.
- [Merge a leaf work mask and free mask into one 128-bit word](merge_leaf_masks_128bit.md) -- Cannot fit 64 entries across four priorities, lacks ABA version bits, and targets a single-thread gap that the free-entry cache already closed.
- [Spread joblet entries across cache lines](spread_joblet_entries.md) -- Cache-line pads or spread allocation scans destroy local cache reuse and lose a measured 37% to fix a rare read-only share.
- [Place each leaf's joblet entries beside the leaf](colocate_leaf_entries.md) -- The `m_joblets` base load costs nothing measurable, and Zen+ counters show fewer L1 DTLB misses than the reference queue.
- [Share one subtree across a small group of threads in one cluster](shared_subtree_per_cluster.md) -- Loses on M1 and most Zen+ shapes because shared-line contention costs more than the saved root writes.
- [Use void pointers and a tree that grows on demand](void_pointers_and_growable_tree.md) -- Opaque `void*` entries break the no-fail, no-allocate `add` contract, and one level of base-pointer indirection slows Zen+ entry reads by 1% to 3%.

## Atomics, memory order, and publication

- [Three ways to prevent leaf atomic serialization](avoid_leaf_atomic_serialization.md) -- Cache-line splits, leaf alternation, and release fences do not help because M1 Max already fills the latency window and Zen+ does not pipeline locked operations.
- [LOCK BTS and LOCK BTR for reservation](lock_bts_btr_reservation.md) -- Ties uncontended `lock cmpxchg` cost, gains 6.8% on one steal row, and slows local drains by 3.3% to 4.0% from an out-of-line hit branch.
- [Unified publish form for the free entry cache](unified_free_cache_publish.md) -- Four attempts to remove `k_free_entry_cache_by_pointer` fail because M1 Max prefers pointer publish while Zen+ needs index publish to avoid retire-queue stalls.
- [Relaxed priority walk with one acquire fence](relaxed_priority_walk_fence.md) -- Cuts empty misses by 53.1% and `low` hits by 11.3% on M1 Max, but slows contended mixed-priority rows by 1.1% to 4.5% from extra coherence misses.
- [Defer add publication to a local stash](defer_add_publication.md) -- Fails because `add` already defers global mask writes and a list-based stash is 46% slower than an ordinary add.
- [Two-step removal to keep an entry across reschedule](two_step_removal.md) -- Under load the free-entry cache already keeps the entry, and on an idle worker a two-step API still cannot remove the last subtree mask write.

## Priority walk, descent, and removal

- [Prefetch the entry cache line from the descent bias](prefetch_entry_line_from_bias.md) -- Adds 6 instructions and raises L1 load misses by 27% because the hardware prefetcher already covers sequential index walks.
- [Replace the priority loop with a bit scan](priority_loop_bit_scan.md) -- A priority summary bitmask cannot beat the unrolled loop because load overlap hides the 4-priority scan to within 0.6% under load.
- [Hoist all descent mask loads before the first branch](hoist_descent_mask_loads.md) -- Gives no gain on misses on M1 Max and slows priority hits by 23% to 30%.
- [Remove the spilled work gate on the success path](remove_spilled_work_gate.md) -- CPU counters show the gate costs only 0.15 cycles (0.05ns) and zero extra L1 misses when the tree does not overflow.
- [A shorter removal tail](shorter_removal_tail.md) -- Removal of up to four instructions from the M1 Max removal tail gives zero gain because the path is load-bound inside a 19-instruction ALU slack window.
- [Per-priority branches to prevent speculative root line bounces](per_priority_branches_root_line.md) -- `lfence` controls on Zen+ show that mixed-priority traffic comes from right-path root writes rather than speculation.
- [Four leaf lane step variants](leaf_lane_stepping_variants.md) -- Four alternatives to the residency counter fail on contention, dependency latency, or FIFO order.

## Root scan, stealing, and steal policies

- [Single-priority root scan with caller retry](single_priority_root_scan.md) -- Stops `try_remove_from_root` at its initial priority to rule out self-steals, but slows `bm_priority_mix` by 5.7% to 24%.
- [Bulk steal tuning variants](bulk_steal_tuning_variants.md) -- Whole-leaf take, cap of 16, multi-loss hysteresis, and disarm on refusal each lose coverage, speedup, or low-contention throughput.
- [Owner-only root bit clear](owner_only_root_bit_clear.md) -- Cuts root clears by 73% but improves `independent` by only 1.1% while it slows `all_to_all` by 40.5%.
- [Thief leaves the last joblet of a leaf](thief_leaves_last_joblet.md) -- Removes 70% of steals and speeds up `random` by 8.3%, but slows `all_to_all` by 21.3%.
- [Rejected steal policies: zero mask, miss count, long wait, and default tiers](steal_policy_rejected_variants.md) -- Zero-mask, miss-count, untiered wait, 1us+ wait, and default topology tiers all lose across task-graph or fork-join rows relative to opt-in 250ns tiers.
- [Caller guard for priority order under a steal mask](caller_priority_order_guard.md) -- Caller-side urgent-first and periodic guards cut loader throughput by 2.4% to 8.0%, whereas the built-in tree rule costs nothing on a hit.
- [Priority mask that skips steal tiers for idle workers](priority_mask_skip_tiers.md) -- Under default deferred leaf clear, idle loaders already take urgent remote probes at default-walk latency, so an overloaded priority mask argument is unnecessary.

## Codegen, tail calls, and ABI

- [Alternate Win64 ABIs for the descent](win64_descent_calling_convention.md) -- Both `sysv_abi` and `__regcall` overwrite XMM registers that Win64 preserves, so `try_remove` regains a stack frame or loses tail calls.
- [Must-tail attribute on descent and add tail calls](musttail_attribute.md) -- Clang rejects `musttail` on all nine tail-call sites because caller and callee parameter lists differ by design.
- [Win64 register pressure attempts on the drain and walk](win64_register_pressure.md) -- Inlining clears, single-reservation fast paths, and alternate bit-test lowerings fail to free callee-saved registers on Win64.

## Boost, starvation, and API boundaries

- [Boost leaf entries before spill lists on every call](boost_entries_before_spill.md) -- Starves lower-priority spill lists under overflow on Zen+, so `boost_n` now boosts spill lists first once every four calls.
- [Replace boost_n with starved removal](replace_boost_with_starved_removal.md) -- Starved removal scales with removal count rather than time and relaxes strict priority, so it cannot replace `boost_n`.
- [Add a tick phase helper and alternate phase priority layouts](tick_phase_helper_and_layouts.md) -- Fixed priority slots with masked walks and a second render context solve phased frames in about 100 lines of caller code at zero tree cost.
- [Track one idle mask bit per sleeper instead of per subtree](per_sleeper_idle_mask.md) -- Adds caller state and a 64-sleeper cap while per-subtree masks cut redundant wakes under aliased workers and run 44% faster on Zen+.

## Benchmark harness

- [Round-barrier parking workarounds on M1](round_barrier_m1_parking.md) -- Barrier yields, main-thread QoS changes, and a 1ms spin budget fail to fix M1 8-worker barrier parks without worse tradeoffs.
- [M1 Max task graph chase loss at five to seven threads](m1_chase_5_to_7_threads.md) -- Closed investigation of the 5-to-7-thread pointer-chase gap on M1 Max where eight hypotheses were ruled out and neither host supports per-load address sampling.
- [Zen+ pre-cache AMD uProf counters for the task graph](zen_stencil_counters.md) -- Pre-free-entry-cache uProf counter tables that diagnosed the old 1-thread `stencil` retire-token stall gap on Zen+.
