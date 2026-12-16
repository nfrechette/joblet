# Use void pointers and a tree that grows on demand

## What it was for

The tree requires `joblet_t*` for one reason only: the spill list links through `joblet_t::m_state`. This proposal stored opaque `void*` entries and replaced spills with growth on demand. The tree would allocate new subtrees or add tree levels and read leaf-array and subtree pointers from parent nodes instead of fixed geometry.

## Why the premises are false

* **Spilled joblets do not starve:** every removal that detects spilled work seats a spilled joblet into its freed entry. A spilled joblet waits for one removal in its subtree, not a full tree drain.
* **The tree preserves priority:** eviction spills the lowest-priority joblet in the subtree. A `realtime` joblet spills only when its subtree holds 4096 resident `realtime` joblets, and it waits behind equal-priority work.
* **Unmapped subtrees do not starve:** local walks enter the root scan whenever another subtree holds a higher priority. Producer-only threads can also target a consumer subtree through `joblet_thread_context_t::initialize`.
* **The tree already handles low-priority spill backlogs:** `m_spilled_subtree_mask`, `m_spilled_subtree_mask_by_priority`, `boost_n`, and `k_starved_removal_period` bound wait time without tree growth.

## Why it lost

* **Only two of three guarantees can hold:** `add` never fails, `add` never allocates, and entries are opaque `void*`. A full tree has no free slots, so overflow links must live inside the work item. Otherwise, `add` must allocate (which breaks bounded latency and adds an OOM path) or fail (as Work Contracts does).
* **Growth slows the descent:** flat `m_joblets[entry_index]` access in one buffer becomes a per-subtree base pointer load on every removal and publish. Deeper or variable-depth trees add a dependent load per level, turn three unrolled levels into a loop, and break the fixed-geometry carry rules in `joblet_bias.h`.
* **New subtrees rely on steals:** no thread context maps subtrees allocated at runtime, so only the root scan reaches them.
* **Tree shrink needs global reclamation:** a grow-only tree converges to a high-water mark like a fixed tree. To shrink it requires epoch or hazard-pointer reclamation, which adds global state that this library avoids.

## What one level of indirection measured

A scratch build added one dependent base-pointer load before every entry access. Arm 1 stored each subtree base pointer on the owner-written subtree mask line. Arm 2 stored it in a table initialized by the constructor. Each arm added 4 to 5 instructions to the drain and 3 to 4 to `add`. All 94 tests passed.

* **M1 Max shows no slowdown (unexplained):** on 2026-10-07 (6 interleaved rounds of 7 binaries, `-falign-functions=64`), `bm_remove_hit` moved from `9.81, 9.81, 9.58ns` (`realtime`, `high`, `normal`) to `9.50-9.62` and `9.34ns` in both arms (within 0.4% at `low`). `bm_remove_steal` moved from 13.96 to 13.27 and 13.25ns. `bm_add_remove_pair` (63 resident) moved from 13.45 to 12.98ns. `bm_scaling_local` (8 threads) moved from 1.80 to 1.73 and 1.70ns. 1-thread `independent` moved from 19.82 to 19.13 and 19.07ns, while `bm_remove_miss` stayed at 5.757ns. Two placement controls ruled out function alignment.
* **Zen+ slows by 1% to 3% on every entry-read row in both arms:** on 2026-10-16 (6 interleaved rounds x 2, aligned medians), single `add` grew from 28 to 32-33 instructions (still frameless) and drain grew from 188 to 190-191. `bm_remove_hit` (`high`, `normal`, `low`) slowed from `10.02, 10.04, 10.22ns` to `10.19, 10.34, 10.46ns` (Arm 1) and `10.11, 10.20, 10.40ns` (Arm 2; -0.2% at `realtime`). `bm_remove_steal` slowed from 14.65 to 14.91 and 15.04ns. `bm_add_remove_pair` slowed from 16.09 to 16.40ns (63 resident) and from 24.49 to 25.00 and 25.29ns (0 resident). `bm_scaling_local` (1, 8, 16 threads) slowed by +1.7% to +1.9%, `bm_add` by 0.0% to +1.2%, and `bm_add_batch` (64) moved by -0.1% and -0.6% (one base load per leaf). Both arms cost the same, which isolates the dependent load latency at 0.1ns to 0.4ns per removal.

## The one form that survives, and why it is not worth it

**Reserve virtual memory at init and activate subtrees on demand** keeps one flat buffer, flat indices, and the current descent and bias. It reserves space for `k_max_subtrees`, leaves unused pages uncommitted, and initializes free masks plus increments `m_num_subtrees` when full.

* **It saves at most 3.03MB:** `calculate_size` for 4 priorities is 51,712 bytes (1 subtree) versus 3,180,544 bytes (64 subtrees), or ~12 bytes per entry. That is far smaller than user joblets (`bench_joblet_t` is >=128 bytes).
* **It still spills past 262,144 joblets:** a 64-bit root word caps subtrees at 64.
* **It conflicts with caller-owned buffers:** lazy page commit requires OS-zeroed memory, whereas `make` accepts a caller buffer that the constructor zeroes with `memset` and initializes.
* **It mutates a read-only line:** `m_num_subtrees` sits on the read-only header line today, and no context maps newly activated subtrees.

## Where the void pointer belongs

A `void*` entry fits a fixed-capacity tree without spills that uses explicit allocate and deallocate calls (proposed alongside [two-step removal](two_step_removal.md), unbuilt). With 8-byte-aligned pointers, it could also carry `k_joblet_tags` in the low bits.

## What would bring it back

For reserve-and-activate: a caller that cannot commit 3MB up front and cannot bound peak population. For opaque `void*`: a caller that accepts a fallible `add`.
