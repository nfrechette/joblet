# Prior art

This document compares joblet with four established task schedulers. Each system solves real-time or high-throughput work dispatch with different trade-offs.

## Work Contracts

[Work Contracts](https://github.com/buildingcpp/work_contract) uses a signal tree instead of per-thread queues.

Strengths:

* Uses a single signal tree to provide logarithmic search when a thread runs out of work.
* Uses portable C++ and `std::atomic`.
* Selects contracts fairly with no starvation.

Trade-offs:

* Provides no priority support.
* Fixes capacity per group at construction; groups cannot grow and fail allocation when full.
* Stores counters in tree nodes that update on every add and remove, so the root node stays dirty under load.
* Stores each contract as a `std::function` in an internal vector indexed by contract ID, so dispatch requires an extra array load and a type-erased call.

## ClickHouse Silk

[Silk](https://github.com/ClickHouse/silk) schedules fibers across pinned worker threads on Linux.

Strengths:

* Uses per-CPU MPMC queues with worker threads pinned to dedicated cores.
* Steals from nearest neighbors first through a NUMA cost heuristic.
* Allocates and reuses fibers dynamically.

Trade-offs:

* Provides no priority support.
* Runs on Linux only because it depends on `rseq`, `io_uring`, and `eventfd`.
* Searches adjacent queues linearly in topology order when local work runs out.
* Delays remote steals: a thread spins 1us before its SMT sibling, 50us before its socket, and 500us before another socket.

## Grand Central Dispatch (GCD)

[GCD](https://github.com/swiftlang/swift-corelibs-libdispatch) integrates user-space queues with the Apple OS kernel.

Strengths:

* Provides first-class kernel priorities through QoS classes on work items and queues.
* Resolves priority inversion automatically: a high-QoS item enqueued behind lower-QoS work boosts that work until it drains.
* Enqueues onto an intrusive list with lock-free atomics and no extra allocation beyond the work item.
* Uses a system-wide thread pool managed by the OS, which prevents oversubscription across processes.

Trade-offs:

* Runs on Apple platforms only.
* Serializes each queue drain to one thread at a time, so concurrency scales with queue count rather than thread count per queue.
* Copies blocks to the heap on submit unless the caller uses the function-and-context API.
* Uses FIFO order within each QoS class with no cache-locality preference toward nearby cores.

## oneAPI Threading Building Blocks (oneTBB)

[oneTBB](https://github.com/uxlfoundation/oneTBB) provides a portable work-steal runtime with task arenas.

Strengths:

* Runs across desktop and mobile platforms with no OS kernel dependency.
* Selects steal victims at random, which avoids convoy collisions among idle thieves.
* Pops a thread's own deque in LIFO order, so split ranges stay warm in the producer's cache.
* Supports NUMA constraints through arenas, which keeps topology policy out of task code.

Trade-offs (measured in [benchmark.md](./benchmark.md)):

* Provides no per-task priorities: priority applies to a whole arena with three levels, so per-task priority requires a caller-built queue per thread per priority.
* Uses dynamic allocation and a virtual `execute()` call on tasks, so every submit hits the allocator and every dispatch pays an indirect call.
* Locks victim task pools on steals, so thieves contend directly with victims and a preempted victim stalls thieves.
* Starves other resident tasks when a task adds itself back under LIFO local pop; TBB deques assume transient fork-join graphs that drain to completion.
