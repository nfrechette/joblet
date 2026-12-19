# Masked Removal

The masked `try_remove(context, priority_mask, steal_mask)` overload restricts a removal to priorities in `priority_mask` and remote subtrees (or domains in `multi_domain`) in `steal_mask`. Callers use it to assign thread roles and topology-aware steal tiers without baking either into the tree; see [benchmarks/one_operation.md](../benchmarks/steal_policy.md#a-removal-limited-to-some-priorities).

## Architecture

Using a priority bitmask instead of a min/max range supports non-contiguous sets (such as priorities 1 and 3) and foreground/background thread splits. Masks are passed as arguments rather than stored in the context.

**Masked removal keeps its own search and walk so default `try_remove` compiles unchanged.** Shared single-priority root scanning lives in `try_remove_from_root_at_priority`, leaving every function of the default tree identical in `joblet_codegen`.

* **`try_remove_masked` is a frameless leaf search** unrolled per priority with constant offsets (`try_remove_masked_step`). It tail-jumps directly to `try_remove_from_subtree_at_priority` on a local hit, to `try_remove_masked_slow` on a remote hit in `steal_mask`, or to `try_remove_masked_held` when work exists only outside `steal_mask`.
* **A local drain miss returns `nullptr`** and does not hand over to the root scan because passing two extra mask arguments would exceed Win64 registers. Callers retry before they park; see [miss_and_parking_guarantee.md](miss_and_parking_guarantee.md#conditions-for-the-masked-overload).
* **Priority-inversion rule (`try_remove_masked_held`):** `steal_mask` may cause a miss, but never lets a call take lower-priority work while higher-priority work exists outside `steal_mask`. `try_remove_masked_held` stays a frameless leaf so held misses stay fast (4.00ns on Zen+), and enters `try_remove_masked_slow` only when lower-priority work exists in scope; the walk then drains the outside priority first.
* **Starved removal:** masked `try_remove` participates in starved removal turns within `priority_mask` and `steal_mask` via `try_remove_starved_masked`; see [starved_removal.md](starved_removal.md).
* **Single-subtree trees** ignore `steal_mask` and jump to `try_remove_masked_spilled` on a miss.

Two earlier designs lost on Zen+: bit-scanning `priority_mask` at run time cost 12.70ns per miss, and combining search, drain, and scan into one function pushed eight registers (+1.5ns per hit, 4.54ns vs 2.78ns per miss).

## Shared descent bias caveat

Because a context shares one descent bias across all priorities, periodic masked removals (every `k` removals) start wherever other priorities left the bias. In a single-threaded probe (64 phase joblets, 4 render joblets), at `k = 16`, one render joblet received 87.5% of dispatches while two others received < 0.1%.

**Bind a second context to the same subtree for periodic masked work** to isolate its bias (yielding an exact 25.0% share); see [benchmarks/priorities.md](../benchmarks/priorities.md#m1-max-phases). Because a second context can leave stale subtree bits, a worker that parks must call default `try_remove` after a masked miss. If the worker must not take other priorities, call `try_remove_final(context, priority_mask, steal_mask)` after the announce (which retries masked `try_remove` up to `std::popcount(priority_mask) + 1` times); see [miss_and_parking_guarantee.md](miss_and_parking_guarantee.md#conditions-for-the-masked-overload).
