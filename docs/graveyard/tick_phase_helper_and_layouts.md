# Add a tick phase helper and alternate phase priority layouts

## What it was for

A frame runs in phases (such as pre-physics, physics, post-physics) with render work alongside them. Jobs in one phase submit work for later phases. That work must wait behind the current phase and inherit full priority once its phase starts. We evaluated priority layouts and whether the library needed a helper.

## What decided it

Fixed priority slots won: `realtime`, `high`, a high and normal tier per phase, `render`, and `low`. New joblets enter `max(requested_phase, current_phase)`. Workers call masked `try_remove` for active phases (with fallback to the default walk) and check render work first once every `k` removals via a second context on the same subtree. `examples/tick_phases` implements this pattern in ~100 lines over the public API. [priorities.md](../benchmarks/priorities.md#a-frame-in-phases) shows no throughput drop on M1, full recovery of retired-phase walk cost via masks, and exact render share at zero tree cost. No tree changes were needed.

## The arms that lost

* **A library helper in `includes/joblet/`:** it would hardcode caller policy (phase count, advance rules, next-frame queues) when the public API already expresses it in ~100 lines.
* **Double-buffered parity slots or a priority ring that rotates:** fixed slots cannot wrap across frame boundaries (next-frame `pre_*` would preempt current `post_*`), and two parities still impose one fixed order. A start offset that rotates breaks the unrolled priority loop and packed descent word, so next-frame work waits until the frame starts.
* **Render work at the current phase `normal`:** when the phase advances, leftover render work sits in the highest active priority ahead of the new phase `high` tier. Also, one `normal` priority does not guarantee FIFO across older render work because context bias wraps and spill lists promise only liveness.
* **Per-phase render slots after each phase `high` tier** (`pre_hi, pre_n, phys_hi, r_pre, phys_n, post_hi, r_phys, post_n, r_post, low`): this still inverts `r_pre` ahead of `phys_n` after an advance, puts render behind `phys_hi` look-ahead during `pre`, and uses three slots per phase (which caps phases at four).
* **Demote leftover render work at phase advance:** the tree has no priority-lower operation (`boost_n` only raises), and a mask walk for demotion adds too much complexity.
* **Pack retired phase root masks onto shared lines:** at 9 priorities, separate root lines cost only ~1KB, while shared root lines cost 16%-31% on mixed workloads ([work_mask_invariant.md](../details/work_mask_invariant.md)). Because the active phase moves at each advance, no static layout avoids shared lines with a live phase; masked walks skip retired phases instead.
* **Use `k_starved_removal_period` for render share:** it rotates across all lower priorities (which includes look-ahead phases and `low`) and dilutes render's exact share.
* **Share the worker's single context for render:** at 8 workers with 4 render joblets each, p99 render latency jumped to 776us-25.4ms versus 63.6us-941us with a second context ([masked_removal.md](../details/masked_removal.md#shared-descent-bias-caveat)).

## What would bring it back

For a helper: repeated caller mistakes when callers copy the example (such as omitted default fallbacks or a single context) that a typed wrapper prevents. For a ring: a dynamic start priority offset with zero cost to the unrolled loop. Zen+ runs could update caller guidance without tree changes.
