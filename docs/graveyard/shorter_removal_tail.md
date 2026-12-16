# A shorter removal tail

## Goal

The removal tail runs after reservation succeeds: joblet load, bias and hint store, spilled-work gate, two free-entry cache tests, and mask update (about 15 instructions). Earlier bound builds for the free-entry cache attributed 13% of a steal on M1 to the tail, about 0% to the spilled-work gate, and about 5% to release atomics, which left about 8% unexplained. We assumed the tail was instruction-bound, which a 3-instruction change (-1.0% on a steal, or 0.3% per instruction) seemed to confirm.

**The tail is not instruction-bound because this path has issue slack.**

## Variants tested

Two variants each remove two instructions from the drain:

* **Pass the reservation's bit into the tail.** Reservation computes `joblet_bit_within_leaf` as `mask & -mask` for `ldclral`, and the tail previously rebuilt it from the entry index with `mov` and `lsl`. This keeps one extra live value across the leaf-empty branch.
* **Load the release cache's leaf and mask together** so Clang emits one `ldp` instead of two `ldr` instructions.

Static instruction counts in the drain: **135 instructions at baseline, 133 with either variant, 131 with both.** `try_remove`, the root scan, single `add`, and batch `add` stay byte-identical across all four arms.

## Dedicated probe

The main benchmark suite cannot resolve deltas this small. We built a 40-line probe over the public API: two subtrees, a filler on subtree 0, and a timed context on subtree 1. The probe fills 2048 joblets, drains them one by one, and measures ns per removal across four priorities for local and steal. It takes the best of 60 in-process rounds across 6 interleaved runs, **with each arm compiled at four function alignments and the median taken across alignments**. It reproduces the branch's published local and steal numbers to three digits.

Two details are mandatory: `pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)` (as in `bench_utils.h`) prevents macOS from a move of short runs to an efficiency core (1.8x slower), and a warmup pass stabilizes sub-millisecond rounds. **Two identical binaries under different names separate by 0.20%**, which sets the probe's resolution floor.

## Measurements

Median over four alignments, ns per removal:

| cell | base | carry bit | paired | both | carry | paired | both |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| local realtime | 9.216 | 9.155 | 9.216 | 9.155 | -0.7% | +0.0% | -0.7% |
| local high | 8.911 | 8.931 | 8.911 | 8.931 | +0.2% | +0.0% | +0.2% |
| local normal | 8.769 | 8.728 | 8.789 | 8.789 | -0.5% | +0.2% | +0.2% |
| local low | 10.172 | 10.010 | 10.345 | 10.203 | -1.6% | +1.7% | +0.3% |
| steal realtime | 12.675 | 12.634 | 12.675 | 12.695 | -0.3% | +0.0% | +0.2% |
| steal high | 12.512 | 12.573 | 12.522 | 12.492 | +0.5% | +0.1% | -0.2% |
| steal normal | 12.512 | 12.268 | 12.522 | 12.268 | **-2.0%** | +0.1% | **-2.0%** |
| steal low | 12.654 | 12.695 | 12.634 | 12.634 | +0.3% | -0.2% | -0.2% |

**Mean across all eight cells: -0.49% for carry bit, +0.24% for paired load, -0.25% for both.** The lone -2.0% cell (`steal normal`) matches the carry-bit arm's own 2.0% alignment spread on steals (against 0.2% for base). **Four fewer instructions out of 135 do not move this path.**

## Why the path is load-bound

Ballast experiments explain why. N extra independent ALU instructions in the hot tail cost **nothing up to +19 instructions locally and +11 on a steal**, and only past that knee does each instruction cost 0.3% to 0.6%. In contrast, independent L1 loads from an already-touched line cost **39ps each from the very first load**, with no flat region. See [the M1 document](../benchmark_m1_max.md#what-an-instruction-costs-here-and-most-of-them-are-free).

The tail's 15 instructions sit well inside a 19-instruction slack window. **We would have to delete more instructions than the tail contains before ALU count mattered.**

The paired load proves this model. It replaces two `ldr` instructions with one `ldp`: one instruction fewer, **the same two loads**, and zero speedup (+0.24% mean across eight cells).

## Audit of the five tail loads

Because loads set the cost, we priced the tail's five loads with two unsound bound builds (the probe reads neither the returned joblet nor the spill list). Median over four alignments (spread <= 0.2% for every arm):

| build | drain instructions | mean over the eight cells |
| --- | ---: | ---: |
| spilled-work gate deleted | 135 to 118 | **-0.55%** |
| `m_joblets` base load deleted | 135 to 134 | **-0.52%** |
| both | 135 to 117 | **-0.71%** |

**One real load costs about 0.5% (just over the ballast's 39ps)**, and deletion of two loads saves less than their sum. Each of the five loads:

| load | purpose | removable |
| --- | --- | --- |
| `m_joblets` | base of the entry array, off the tree's read-only line | only without a base pointer |
| `m_joblets[entry_index]` | the joblet this call returns | no, it is the result |
| `has_spilled_work()` | gate that offers the entry to a spilled joblet first | only if that promise weakens |
| `m_release_leaf_node` | compare that decides which cache keeps the entry | no, it is the test |
| `m_release_entry_mask` | read-modify-write that records the entry | no |

**Cache line source does not change load cost**, which rules out a copy of `m_joblets` in the context: ballast loads from the tree's read-only line cost **40.2ps against 39.7ps** from the context's own line. Removal of the base load requires direct entry access from the leaf pointer through 64 entry pointers interleaved with each leaf node. That breaks the one-line leaf layout, puts 512 bytes between adjacent leaf mask lines, and saves only 0.52%.

**Deletion of the spilled-work gate saves only 0.55%** and breaks the guarantee that a context never caches a free entry while a spilled joblet waits. A once-per-leaf gate test keeps liveness (a re-anchor occurs every 64 removals), but still weakens an explicit invariant for 0.55%.

**The two release-cache loads are inherent to the cache**, and `ldp` merges instructions without a drop in load count.

## Stack frame cost

The drain keeps a 128-byte stack frame and six `stp`/`ldp` pairs because its four cold calls (`clear_work_masks` twice, `try_give_entry_to_spilled_joblet`, and the outlined cold path) force callee-saved registers, while its hot path calls nothing. Outlined cold calls would make the drain a leaf function, but buy nothing: two identical functions where one clobbers `x19` to `x28` to force a frame measure 2.19ns and 2.07ns per call (the framed one is slightly faster).

**This does not contradict the outline rule used on `try_remove_from_subtree`.** The drain executes only the 12 prologue/epilogue stack accesses around its hot path (its other four stack accesses sit in cold `clear_work_masks`). Outlined `try_remove_from_subtree` removed 24 stack spills **inside** the hot loop, which cut `bm_remove_miss` from 6.37ns to 5.62ns. A frame around a function is cheap; spills inside a hot loop are not.

## What would revive it

* **A tail that grows.** With a 19-instruction knee and a 15-instruction tail, 10 extra instructions would push the tail into the ALU-bound region. Use the ballast table to check.
* **Load removal instead of instruction removal.** Only two of the five loads can ever go, worth **0.71% combined**, at the cost of either the leaf layout or a stated invariant.
* **Another CPU.** This slack is an M1 Max property. [Zen+](../benchmark_zen_plus.md) is bound by the atomic rather than the tail, and a narrower CPU may have no slack. Run the 20-line ballast curve first on any new platform.
