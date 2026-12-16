# Must-tail attribute on descent and add tail calls

Four functions use `JOBLET_FORCE_NOINLINE` so their callers stay frameless. That requires their last calls to stay tail calls. We tested `[[clang::musttail]]` and `[[gnu::musttail]]` behind a `JOBLET_TAIL_CALL` macro to fail the build if a tail call ever breaks.

Clang allows `musttail` only when caller and callee have identical parameter lists, including `this` and reference cv-qualifiers (an LLVM IR rule). We applied the attribute to all nine tail calls in `joblet_tree.impl.h`, and Clang rejected all nine:

| caller | callee | parameters, `this` omitted |
| --- | --- | --- |
| `try_remove_from_subtree` | `try_remove_from_root` | 2 against 3 |
| `try_remove_from_subtree` | `drain_local` | 2 against 5 |
| `try_remove_from_subtree` | `try_remove_spilled_joblet_on_miss` | 2 against 1 |
| `try_remove_from_root` | `try_remove_spilled_joblet_on_miss` | 3 against 1 |
| `drain_local` | `try_remove_from_root` | 5 against 3 |
| `try_remove_spilled_joblet_on_miss` | `try_remove_spilled_joblet` | a context against an index |
| `add` | `add_with_empty_cache` | 3 against 4 |
| `add` (batch) | `add_batch_to_full_leaf` | 4 against 7 |
| `add_with_empty_cache` | `add_to_full_tree` | 4 against 4, one `const` apart |

These mismatches are by design. Each descent function passes more computed values to its callee than it received; see [descent_and_tail_calls.md](../details/descent_and_tail_calls.md).

Only two of the nine sites can match, and neither justifies the change:
* `drain_local` to `try_remove_from_root` matches only on Win64 when `JOBLET_PACK_DESCENT_ARGS` packs five arguments into three. It does not guard other platforms.
* `add_with_empty_cache` to `add_to_full_tree` differs only by `const`. If we remove `const` (including on `add_batch_to_full_leaf`), we lose the type-level guarantee that borrow, eviction, and spill never modify the free-entry cache.

We rejected dummy parameters to force identical prototypes. Unused parameters hold argument registers across calls and restrict register allocation on the hot descent.

One useful result came from this check: `add_with_empty_cache` to `add_to_full_tree` is a normal call, not a tail call, contrary to an older comment. Because `add_with_empty_cache` calls the refill path anyway, it already has a stack frame (35 stack accesses, vs zero for `add` and `try_remove`), so no code change is necessary. The `[Tail Calls]` comment block at the top of `joblet_tree.impl.h` now documents all nine sites.

GCC checks stack argument space instead of prototype equality, so it accepts a different subset. Because no CI target builds with GCC 15+ yet, an enabled attribute would add an untested hard error.
