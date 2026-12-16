# Three-Bit Joblet Tags

When `k_joblet_tags` is `true`, callers can attach a 3-bit tag to each joblet on `add` and receive it back on removal without storing a tag field inside `joblet_t`. The default is `false`, and the default tree compiles to identical machine code (all 95 functions in `joblet_codegen` match instruction for instruction).

## Zero-storage encoding

* **Resident entries:** the tag sits in the low 3 bits of the 8-byte-aligned `joblet_t*` address (enforced by `static_assert`). Adds store the tagged handle, removals return it directly, and bulk steals or evictions move it untouched, adding zero release-build cost to removal.
* **Spill lists:** the tag sits in the low 3 bits of `joblet_t::m_state` beside the next-joblet pointer. Because a null successor with tag 0 would match an unadded joblet (`k_joblet_added` clear), spill lists use sentinel address `k_joblet_tagged_spill_end` (`8`) instead of `0` so debug double-add checks stay valid. Every spill operation (push, batch reversal, append, and boost transfer) preserves the tag, and pops rebuild the tagged handle from the joblet address and `m_state`.

When `k_joblet_tags` is `false`, the tag helpers compile down to plain pointer operations.

## ABI and API design

**`joblet_ptr_t` is a pointer to an incomplete struct rather than a wrapper class.** The Microsoft x64 ABI returns any `struct` or `class` from a member function through memory; under `clang-cl`, a 1-word trivially copyable class gave tagged `try_remove` 3 calls and 1 to 2 register pushes and gave `drain_local` 2 calls. A pointer returns in a register on every ABI, keeping instruction, call, and push counts identical to the default tree with all tail jumps intact. Because the pointee type is incomplete, callers cannot dereference `joblet_ptr_t` directly and must use `make_joblet_ptr`, `get_joblet`, and `get_joblet_tag`.

**Tags adapt the API through two type aliases rather than `requires`-constrained overloads** (`joblet_arg_t` for single `add`, `joblet_handle_t` for removals and batch `add`: `joblet_t&` / `joblet_t*` by default, `joblet_ptr_t` when tagged), because MSVC fails to match out-of-line overloads distinguished only by `requires` clauses.

**Only spill paths pay extra instructions.** Under `clang-cl`, spill push grows from 143 to 201 instructions, batch reversal from 29 to 45, priority pop from 75 to 95, and boost transfer from 178 to 192 (masking tags and testing sentinel `8`). Because spilling runs only on a full tree, hot benchmarks pay nothing.
