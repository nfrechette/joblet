# Merge a leaf work mask and free mask into one 128-bit word

## What it was for

An entry round trip uses four atomic read-modify-writes: claim a free bit, publish a work bit, claim the work bit, and release the free bit. On Zen+, those four operations take 25.7ns at 6.42ns per `fetch_or` and 7.80ns per 64-bit `compare_exchange`. A combined 128-bit word for the work mask and free mask merges removal's `fetch_and` and `fetch_or` into one 128-bit compare-and-exchange. That change cuts four atomics to three and saves about 5.5ns. We evaluated this design on Zen+ alongside [one byte per entry](byte_per_entry_leaf.md) and [packed bit fields](pack_leaf_entry_bitfields.md).

## What we measured

* **128-bit CAS is fast on Zen+:** `cmpxchg16b` costs 7.29ns, while 64-bit `compare_exchange` costs 7.83ns and `fetch_or` costs 6.42ns.
* **16-byte `std::atomic` is not lock-free:** it costs 18.15ns (2.5x slower), and `is_lock_free()` returns false. Hardware 128-bit CAS requires `_InterlockedCompareExchange128` or `__atomic` with `-mcx16`. We did not measure LSE `casp` on M1.

We did not implement this design in the tree.

## Why it lost

* **It does not fit 64 entries per leaf:** four work masks and one free mask need 320 bits. Four priorities in one 64-bit word reduce leaf width to 16 entries and cut subtree capacity from 4096 to 1024. A 64-entry leaf restricts each leaf to one priority and splits leaves across active priorities.
* **It needs ABA version bits that do not fit:** removal must read the joblet pointer before the combined claim-and-release CAS. If another thread removes and refills that slot, the 128-bit mask returns to its old value. The CAS then succeeds on a stale pointer and strands the new joblet. The current claim touches only the work bit and is immune to ABA.
* **Publishes become retry loops:** unconditional `fetch_or` becomes a 128-bit CAS loop that retries on contended leaves.
* **The target gap is gone:** this change targets single-thread cost, and the free-entry cache already closed single-thread `stencil`. Joblet now leads the per-thread queue on Zen+ and stays within ~1.5ns on M1; see [task_graph.md](../benchmarks/task_graph.md#zen-shapes). The rest of the cost on `stencil` is ~1.4 contended subtree or root writes per node, which no leaf layout changes.

## What would bring it back

A workload where uncontended entry round-trip cost dominates again, paired with a layout that has spare version bits. On Zen+, [four locked writes cost the same on one cache line or four](avoid_leaf_atomic_serialization.md), so no operations pipeline there.
