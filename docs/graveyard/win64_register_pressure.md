# Win64 register pressure attempts on the drain and walk

Win64 provides only seven volatile general-purpose registers. We tested three source-level changes to remove callee-saved register pushes from the drain and priority walk. None of them reduced the stack frame.

## Inline the clear functions into the drain

`TODO.md` once asked whether to inline `clear_work_masks` and the root clear, on the assumption that cold calls did not matter. Although a clear runs rarely, its call forced the drain to allocate a stack frame that every removal paid for.

When we inline the clear, we remove the call, but the clear inputs stay live across the locked instruction in the drain. That exceeds the Win64 leaf-function register count. Instead, we moved the clears into tail-called functions so the fast path of the drain has no calls at all; see [descent_and_tail_calls.md](../details/descent_and_tail_calls.md#drain-split).

## Single reservation on the drain fast path

After the drain split, Win64 still saved eight callee-saved registers on the fast path because the reservation loop kept the lane mask, bit, complement, and scan candidate live across `lock cmpxchg`. This variant ran a single reservation with no loop on the fast path and sent any lost reservation to the retry function, which already loops and rescans.

Clang still saved all eight registers to keep the scan candidate (for `tzcnt`), the subtree index (for the deferred clear test), and the leaf lane step live across `lock cmpxchg`. The variant saved zero registers, while it forced every lost reservation onto the retry stack frame and discarded the fresh mask from the failed `fetch_and` on contended leaves. We reverted it before measurement.

## Remove the last push from the Win64 priority walk

After the cold root clear took the subtree by reference, `try_remove` on Win64 still kept one push (`pushq %rsi`). Six values stay live across the walk (`this`, context, subtree index, own bit, its complement, and subtree), plus one scratch register. That uses all seven volatile Win64 registers and forces the scratch register of the cold block onto the stack. We tested two variants to free one register:

* **`_interlockedbittestandreset64` (`lock btr`):** Removes the complement register, but Clang used the freed register elsewhere and increased `try_remove` from 119 instructions and one push to 121 instructions and two pushes.
* **`(mask >> index) & 1` bit test:** Clang lowered it back into `test` and a hoisted complement, which left the assembly unchanged.

Register count limits this path, not source form. Instead, we shortened the walk with one test for an empty root mask ahead of both own-bit tests; see [descent_and_tail_calls.md](../details/descent_and_tail_calls.md). Alternate calling conventions (`__regcall` and `sysv_abi`) do not remove the push either; see [win64_descent_calling_convention.md](win64_descent_calling_convention.md).
