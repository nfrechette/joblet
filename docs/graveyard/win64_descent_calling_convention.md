# Alternate Win64 ABIs for the descent

The descent passes six values to the drain. The Win64 ABI passes only four arguments in registers, so it spills two to the stack and gives `try_remove` a stack frame. Clang-cl supports two ABIs that pass more register arguments. We built both, and both push the cost back onto `try_remove`.

`__attribute__((sysv_abi))` passes all six values in registers. However, a SysV callee can overwrite `xmm6` to `xmm15`, which an MS-ABI caller must preserve. As a result, `try_remove` grew a 168-byte frame and twenty `movaps` instructions (ten saves and ten restores) on every path, even on paths with no calls.

`__regcall` has no shadow space and removes the internal frames:

| function | unchanged | `__regcall` |
| --- | --- | --- |
| `drain_local` | 34 instructions, frame 0x38, 4 stack refs | 31, **no frame**, 0 |
| `try_remove_from_root` | 97, frame 0x38, 2 stack refs | 96, **no frame**, 0 |
| `try_remove_from_subtree_at_priority` | 176 | 172 |
| `try_remove` | 135, **1 call**, 12 tail jumps | 131, **3 calls**, frame 0x28 |

Because `__regcall` overwrites `xmm6` and `xmm7`, the MS-ABI `try_remove` must restore them after calls. That blocks tail calls and restores its stack frame. The same regression occurs even when we combine `__regcall` with packed descent arguments.

Neither ABI works on MSVC. Packed descent arguments solve this problem instead; see [descent_and_tail_calls.md](../details/descent_and_tail_calls.md#win64-argument-packing).
