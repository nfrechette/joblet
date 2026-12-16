# Unified publish form for the free entry cache

## Goal

`k_free_entry_cache_by_pointer` is one of two tuning switches in the library because M1 and Zen+ disagree on what state the free entry caches should hold. When true, the release cache holds only the leaf pointer and `add` publishes through the add cache's leaf pointer. When false, the release cache also holds the leaf index and `add` publishes through the entry index. **M1 prefers true** (9 fewer instructions in the drain and 2 fewer on `add`'s hot path, with no regression). **Zen+ prefers false** (6.8% faster on `bm_add` and 12.7% faster on `bm_add_remove_pair`).

Because every switch adds maintenance cost, we tested whether one form can serve both machines. It cannot.

## Hardware counters

AMD uProf in user mode on a pinned probe over the public API, on the `resident:0` pair, setting 1 against setting 0:

| metric | setting 1, pointer | setting 0, index |
| --- | ---: | ---: |
| instructions per pair | 290.5 | 292.2 |
| cycles per pair | **163.5** | 145.6 |
| IPC | 1.78 | 2.01 |
| dispatch stall on a full retire queue, cycles per pair | **93.1** | 68.9 |
| load misses per pair | 0.0003 | 0.0003 |
| branch mispredicts per pair | 0.001 | 0.001 |

**Fewer instructions with more cycles indicates a stall, and neither load misses nor branch mispredicts change.** The cold add loop hits a different stall: 41.8 cycles per add against 39.5 for 90.1 instructions against 91.0, with store-queue stalls at 8.7 cycles per add against 5.6.

**Both stalls center on the single locked operation in `add`.** Publish executes `fetch_or` on the leaf work mask, which x86 compiles to a `lock cmpxchg` loop (while M1 uses one `ldset`). Setting 1 loads that address from the context's cached pointer. Setting 0 computes it with ALU from the cached leaf index (already needed for the entry index) plus `m_leaf_nodes` from a read-only line. **Both forms execute a load**, so "load versus ALU" does not fully explain it, and Zen+ exposes no counter finer than retire-queue dispatch stalls.

## Failed attempts

We tried four ways to satisfy both machines, and none worked. Three are recorded:

* **A compiler barrier between the entry store and publish:** emits **byte-identical** machine code.
* **Hoist of the leaf pointer load above the cache check:** moves the load from instruction 20 to instruction 11, and runs **slower**.
* **Move of `m_cached_leaf_node` past the first 64-byte cache line** so removal never writes that line: also runs **slower**.

Only index-based publish recovers the pair, and only the release cache's leaf index recovers the add loop. No third form exists.

## Static model mismatch in `llvm-mca`

Under `-mcpu=znver1`, `llvm-mca` models the add fast path as **20 instructions and 24 cycles** for setting 1 against **23 instructions and 29 cycles** for setting 0 (block reciprocal throughput 6.3 against 7.3, and 7.17 cycles per add against 8.21 over 100 iterations). **The static model prefers the slower form by roughly the same margin that hardware prefers the faster form.** Its table models `lock cmpxchgq` at 5 uOps and 8 cycles like an ordinary read-modify-write, while the real CPU takes about 20 cycles and blocks retirement until the store queue drains. That confirms the stall indirectly.

## What shipped

`publish_entry(uint32_t joblet_index, ...)` keeps its own body instead of a wrapper call to the overload that takes a leaf pointer. Because C++ evaluates function arguments before the callee body, a wrapper call computes the leaf address before it stores the joblet pointer, which places that store in the shadow of the locked publish. **A separate body saves 3% on `bm_add` on Zen+ with zero change in instruction count.** Both switch settings keep this code.

## What would revive it

* An x86 CPU whose locked publish does not hold retirement until the store queue drains. Measure `lock cmpxchg` on an uncontended line first on any new part; if both forms measure equal, the switch collapses.
* A CPU counter finer than the retire queue, to identify why the two loads behave differently on Zen+.
