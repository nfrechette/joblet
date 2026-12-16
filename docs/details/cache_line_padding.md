# Cache-Line Padding and the 128-Byte Floor

Hot-path writable data in the tree and in `joblet_thread_context_t` must sit on separate cache lines to prevent false sharing.

## Thread context padding

Adding the descent bias made `joblet_thread_context_t` writable on every successful removal. Before `alignas(k_false_sharing_size)` was added, adjacent thread contexts shared a cache line and caused a 5x regression on `bm_scaling_local` at weight 0 (backend stalls jumped from 40 to 323 cycles per operation).

`joblet_thread_context_t` now carries `alignas(k_false_sharing_size)` in the public header so caller-allocated arrays of contexts stay isolated automatically. Callers must preserve alignment if they embed a context inside a dynamically allocated struct.

## Why `k_false_sharing_size` floors at 128 bytes

`k_false_sharing_size` equals `max(std::hardware_destructive_interference_size, k_min_false_sharing_size)`, where `k_min_false_sharing_size` is 128.

**Compilers often report the 64-byte coherence line instead of the 128-byte interference unit.** On Zen+ (Threadripper 2950X), both `clang-cl` 22.1 and MSVC report 64, even though the adjacent-line prefetcher fetches pairs of lines. [benchmarks/calibration.md](../benchmarks/calibration.md#zen-their-padding) shows Work Contracts gaining up to 67% at 24 threads solely by changing `alignas(64)` to `alignas(128)` on that 64-byte-line CPU. The 128-byte floor is a portability safeguard: over-padding costs modest memory, whereas under-padding degrades multi-threaded paths on unmeasured hardware.

## Zen+ single-thread measurement and retire stalls

On Zen+, `bm_priority_mix` stays flat at 128-byte spacing, while `bm_scaling_local` at `low` slows by 12.9% at 1 thread (38.40ns at 64 bytes vs 43.17ns at 128 and 43.36ns at 256). Because the full gap appears at 1 thread, it is not false sharing.

AMD uProf on core 0 shows flat, negligible cache misses and branch mispredicts, with retire stalls tracking wall time rank for rank (41.0% at `normal` vs 50.0% to 54.1% at the other three priorities). A diagnostic flat variant that loads all four subtree and root masks unconditionally collapses `realtime`, `high`, and `normal` within 0.4% at ~41% retire stall (early exits leave less independent work to overlap with atomics), while `low` remains ~5ns higher (tracked in [TODO.md](../../TODO.md)). That flat variant slows M1 Max early-exit hits by 23% to 30% and lives in [hoist_descent_mask_loads.md](../graveyard/hoist_descent_mask_loads.md).
