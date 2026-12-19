# The Idle Subtree Mask

When `k_idle_wake` is `true`, the tree stores a 64-bit mask of idle subtrees on its own cache line so `add` can report parked workers without an external fence. The default is `false`, and the default tree compiles to identical machine code.

## Why it lives in the tree

An external event count requires a `seq_cst` fence after each `add` to pair with the worker's announcement. On Zen+, `clang-cl` compiles that fence to `lock or $0, (%rsp)`, which adds 6.2ns to 7.0ns per add (67% to 84% of a plain add). Inside the tree, the leaf or parent publish already executes a locked read-modify-write (`lock xadd` or `lock or`), which is a full barrier on x86. An add then needs only a compiler signal fence and a relaxed load of `m_idle_subtree_mask`, which hits in cache when no worker is parked. On AArch64, publish is a release (`ldaddl`), so `finish_add` executes `dmb ish` before the load. That fence has almost no cost on the M1 Max, so x86 receives the main benefit.

## API and return type

When `k_idle_wake` is `true`, both `add` overloads return `joblet_idle_mask_t` instead of `void`:

* **`joblet_idle_mask_t` is an unscoped `enum [[nodiscard]] : uint64_t`, not a struct.** The Microsoft x64 ABI returns any `struct` or `class` from a member function through memory via a hidden pointer in `rdx`, which gives `add` a stack frame and breaks its tail jumps (see `joblet_ptr_t` in [joblet_tags.md](joblet_tags.md)). An enum is a scalar integer on every ABI, so it returns in `rax` and `x0` just like `uint64_t`. Placing `[[nodiscard]]` on the enum prevents callers from dropping a wake when `k_idle_wake` is `true` without marking a `void` function `[[nodiscard]]` when `k_idle_wake` is `false`. Implicit conversion to `uint64_t` lets callers test or mask the value without casts, while `claim_idle_worker` requires `joblet_idle_mask_t` as its first parameter so callers cannot pass a raw masked `uint64_t` by mistake.
* **Single `add` keeps its frameless tail calls.** Single `add` and its slow-path callees go through `publish_entry_for_add`, `publish_work_masks_for_add`, and `publish_work_masks_above_leaf_for_add`, which tail-call `finish_add`. Non-add callers (`try_bulk_steal_from_subtree`, `try_give_entry_to_spilled_joblet`, and `boost_n`) continue to call the `void` `publish_entry` and `publish_work_masks`, so they emit no unused barrier or idle-mask load. Batch `add` runs `finish_add` on its cached-entry, hint-leaf, and leaf-scan exits, and tail-calls `add_batch_to_full_leaf`.
* **The pure-spill exit executes a full fence.** When `spill_joblet` acquires `spill_claim`, it drains `spill_head` onto the drain list and releases `spill_claim` with a plain release store (`mov` on x86). Because no locked read-modify-write follows that store, the pure-spill exit of `evict_or_spill_joblet` runs `std::atomic_thread_fence(std::memory_order_seq_cst)` before the idle-mask load on both x86 and AArch64. The eviction exit calls `publish_entry_for_add`, whose `lock xadd` drains the store buffer.
* **A heartbeat calls `get_idle_mask()` after `boost_n`.** `boost_n` keeps its count return value, and a boost can end on a mask clear or a release store of `spill_claim`. When `boost_n` raises work, the heartbeat calls `get_idle_mask()`, which executes a `seq_cst` fence and loads `m_idle_subtree_mask`.

## One awake worker per subtree and handover rule

The mask uses one bit per subtree rather than one bit per worker; see [per_sleeper_idle_mask.md](../graveyard/per_sleeper_idle_mask.md). A worker calls `announce_idle`, runs its final `try_remove` (or `try_remove_final` for masked workers), checks `contains()` read-only, and sleeps on a caller-owned per-subtree queue only if both find no work; see [miss_and_parking_guarantee.md](miss_and_parking_guarantee.md#the-idle-mask-protocol). A worker calls `cancel_idle` when it gets work, when `contains()` returns `true`, or when it wakes. When multiple workers share a subtree, an add does not wake a second worker while one worker of that subtree is already awake, which keeps the awake worker count near the subtree count.

**Keep distinct worker classes in separate subtrees.** A subtree must not hold workers of two classes with different priority masks (for example, foreground and background). An awake worker of one class clears the subtree bit, and then an add that only the other class can run wakes no one in that subtree.

**A worker that leaves the scheduler must hand over its subtree.** Before a worker blocks on an external wait, it must bind a replacement to its subtree with `initialize(tree, subtree_index)` or wake a sleeper of that subtree. Without that handover, sleepers of that subtree wait for it, and on a single-subtree tree a job that waits on a child job deadlocks. Pools whose waits run other work or switch fibers never leave their subtree; pools that cannot detect external blocks wake a sleeper from their stall detector.

**Workers outside the idle protocol need a fallback wake path.** `k_no_idle_worker`, or an idle mask with no eligible bit, means only that every eligible subtree whose workers announce has an awake worker. It says nothing about workers that do not announce (such as standby workers parked on an external event count), and it does not tell whether an awake worker is blocked. A pool with workers outside the idle protocol must fall back to their wake path when no eligible bit can be claimed.

**`claim_idle_worker(idle_mask, preferred_mask, eligible_mask)` preserves caller locality and class filtering across retries.** `eligible_mask` restricts claims to subtrees (or domains in `multi_domain`) whose bits are set, so an add for one worker class never wakes a worker of another class. On every attempt (initial try and contention retries), it filters by `eligible_mask`, tests `remaining_mask & preferred_mask` first (lowest bit first), and falls back to `remaining_mask` only when no preferred eligible subtree is idle. Passing the subtrees of the producer's CCX or NUMA node as `preferred_mask` favors a nearby sleeper without putting topology inside the tree.

## Measurements

**`bm_add_wake_check` (five rounds, best round, ns per add, no worker waits):**

| protocol | Zen+ (clang-cl v3, 2026-11-28) | M1 Max (2026-11-30) |
| --- | ---: | ---: |
| `protocol 0` (control) | 8.89 | 7.24 |
| `protocol 1` (mutex) | 27.59 | 12.13 |
| `protocol 2` (event count) | 15.87~[17.53] | 7.30 |
| `protocol 3` (idle mask, lowest) | 8.45 | 7.20 |
| `protocol 4` (idle mask, random) | -- | 7.20 |
| `protocol 5` (idle mask, highest) | -- | 7.20 |

On Zen+, `k_idle_wake` eliminates the 7ns event-count fence and matches the control. On the M1 Max, it matches the control with zero spread across five rounds.

**`bm_wake_latency` on Zen+ (32 threads, five rounds, best round, p50 / p99 in us, 2026-11-29):**

| claim policy | worker woken | `bm_wake_latency` | `_aliased` |
| --- | --- | ---: | ---: |
| lowest bit (`protocol 3`) | always worker 1, in the producer's CCX | 4.99 / 8.19 | 5.18 / 8.45 |
| highest bit (`protocol 5`) | always worker 31, on the other die | 9.79 / 13.57 | 9.86 / 13.70 |
| random bit (`protocol 4`) | another worker each time | 12.10 / 25.34 | 12.16 / 25.66 |
| event count (`protocol 2`) | whichever waiter the CV chooses | 13.95~[19.46] / 25.86 | 13.95~[19.58] / 25.98 |

Waking a recently parked worker drops p50 from 12.1us to 9.8us (p99 from 25.3us to 13.6us). Waking a worker in the producer's CCX drops p50 further to 5.0us. On the M1 Max, a wake takes about 25us at p50 across 2, 4, and 8 threads (25.5us to 25.7us p50, 40us to 44us p99).

**`bm_task_graph_chain_park_aliased` on Zen+ (`defer:1`, two workers per subtree, 2026-11-28):** at 4 threads, the idle mask wakes on 0.13 adds per node versus 0.68 for the event count and measures 130.1~[199.0]ns versus 231.1~[288.5]ns (44% faster at the best round). At 32 threads, both arms wake on almost every add and measure evenly.
