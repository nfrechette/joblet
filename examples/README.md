# Examples

Joblet schedules work, but it does not run work.

A `joblet_t` stores one internal state word and no payload. The library has no callback registry and no `std::function` queue. You embed `joblet_t` in your own work type, add it to a tree, and invoke it yourself after `try_remove` returns its pointer. The library never allocates, copies, or invokes a joblet.

Each of these 13 examples is a single self-contained `main.cpp`. Recommended order:

- Start with `function_pointer_dispatch`, then read `vtable_dispatch`, `joblet_as_member`, and `tagged_dispatch` to compare dispatch layouts.
- Read `render_thread_and_workers` for a multi-threaded worker pool, then `event_count_workers`, `idle_wake_workers`, `boost_heartbeat`, `steal_order`, and `tick_phases`.
- Read `tree_settings`, `tree_dispatch`, and `tree_of_domains` for compile-time settings, runtime ISA dispatch, and multi-domain trees.

| Example | Shows | Read it when |
| --- | --- | --- |
| [function_pointer_dispatch](./function_pointer_dispatch/main.cpp) | Minimal single-threaded flow with a derived `job_t` and a function pointer. | You are new to the library. |
| [vtable_dispatch](./vtable_dispatch/main.cpp) | Heterogeneous job types in one tree, invoked through a virtual function. | Your job types already use a vtable. |
| [joblet_as_member](./joblet_as_member/main.cpp) | `joblet_t` as a data member, with two handles on one object. | Your type cannot add a base class, or one object needs multiple handles. |
| [render_thread_and_workers](./render_thread_and_workers/main.cpp) | Frame loop, worker pool, retry loop, mutex-based sleep/wake, strict priority, and batch `add`. | You want a complete multi-threaded pool. |
| [event_count_workers](./event_count_workers/main.cpp) | Follow-up jobs added from workers, paired with a lock-free event count. | Jobs spawn more work and must wake idle workers with low overhead. |
| [idle_wake_workers](./idle_wake_workers/main.cpp) | `k_idle_wake = true`: `add` returns `joblet_idle_mask_t`, per-subtree sleep slots, and `claim_idle_worker` with `preferred_mask`. | You target x86 and want to avoid an extra fence on `add`, or you want cluster-aware wakes. |
| [boost_heartbeat](./boost_heartbeat/main.cpp) | Heartbeat thread with `boost_n` and cooperative yield with `contains_below`. | Strict priority starves low-priority work that must complete. |
| [tree_settings](./tree_settings/main.cpp) | Custom settings derived from `joblet_tree_settings_t` and two tree types in one program. | Default settings do not fit your workload. |
| [tree_dispatch](./tree_dispatch/main.cpp) | Runtime ISA dispatch through `joblet::dispatch` for both single-domain and multi-domain trees. | You ship to Android arm64 or x86-64 and want one binary to pick the fastest ISA. |
| [tagged_dispatch](./tagged_dispatch/main.cpp) | `k_joblet_tags = true`: 3-bit tags on each joblet, verified across spill lists. | You have up to 8 job kinds and want no dispatch pointer inside each job. |
| [tick_phases](./tick_phases/main.cpp) | Three frame phases mapped to 10 priorities, with automatic look-ahead and a periodic render share. | Your frame runs in phases and jobs add work for later phases. |
| [steal_order](./steal_order/main.cpp) | Topology-aware steal masks: SMT sibling, then L3 cluster, then all subtrees, after a wait. | Your jobs own large data sets where remote steals cause cache misses. |
| [tree_of_domains](./tree_of_domains/main.cpp) | `k_topology = multi_domain`: 72 workers in 5 domains with domain-level steal masks. | You have more than 64 workers or multiple L3 cache clusters. |

## Build and run

Top-level builds compile all examples automatically:

```sh
python3 make.py -build -config release

./build/bin/joblet_example_function_pointer
./build/bin/joblet_example_vtable
./build/bin/joblet_example_member
./build/bin/joblet_example_render_thread
./build/bin/joblet_example_event_count
./build/bin/joblet_example_idle_wake
./build/bin/joblet_example_boost_heartbeat
./build/bin/joblet_example_tree_settings
./build/bin/joblet_example_tree_dispatch
./build/bin/joblet_example_steal_order
./build/bin/joblet_example_tagged_dispatch
./build/bin/joblet_example_tick_phases
./build/bin/joblet_example_tree_of_domains
```

Each example verifies its results and returns non-zero on failure. Run all of them through CTest:

```sh
python3 make.py -unit_test -tests_matching 'joblet_example'
```

## Core usage pattern

```cpp
using tree_t = joblet_tree_t<4>;        // template argument sets the priority count
using thread_context_t = tree_t::thread_context_t;

tree_t tree(num_subtrees);              // use one subtree per thread

thread_context_t context;               // one context per thread, never shared
context.initialize(tree);

tree.add(context, job.handle, uint32_t(joblet_priority_t::normal));

while (joblet_t* joblet = tree.try_remove(context))
    dispatch(joblet);                   // cast back to your type and invoke it

context.flush();                        // return cached free entries before stats or destruction
                                        // the tree must be empty before its destructor runs
```

Each `thread_context_t` caches free entries to reduce atomic updates on the tree free masks. Call `flush()` before you read `get_stats()`, park a worker indefinitely, or destroy the tree. A context destructor flushes itself automatically, so a context declared after its tree flushes first. Once flushed, a context never touches its tree again and may outlive it.

To avoid heap allocation, construct the tree in a caller-owned buffer. `calculate_size` is `constexpr`:

```cpp
alignas(tree_t::k_buffer_alignment) static uint8_t buffer[tree_t::calculate_size(num_subtrees)];

tree_t* tree = tree_t::make(buffer, sizeof(buffer), num_subtrees);
// use tree->add(...) and tree->try_remove(...)
tree_t::destroy(tree);                  // runs the destructor without heap deallocation
```

`tree_dispatch` uses this pattern internally.

## What each example showcases

### function_pointer_dispatch

One thread adds 1000 jobs and drains them.

* Core lifecycle: constructor, `is_valid`, `add`, `try_remove`, `flush`, `get_stats`, and destructor.
* Priority count is a template argument on `joblet_tree_t`. Priorities are `uint32_t` values below that count; `joblet_priority_t` names the four priorities of `joblet_tree_t<4>`.
* Storage ownership: the tree stores pointers only, so each joblet must keep a fixed address and stay alive until `try_remove` returns it.
* Non-movable handles: `joblet_t` deletes copy and move operations, so `std::vector<job_t>` must allocate its final size up front.

### vtable_dispatch

Three concrete job types with different payloads share one tree and dispatch through `execute()`.

* `std::unique_ptr<job_t>` lets heterogeneous job types share one container while each object keeps a stable address.
* Removal uses `static_cast<job_t*>` because `joblet_t` is not polymorphic. This cast requires every joblet in the tree to derive from `job_t`.
* Because polymorphic types already carry a vtable pointer, `joblet_t` omits a dispatch pointer to avoid duplicate overhead.

### joblet_as_member

A `particle_batch_t` struct holds two `joblet_t` members (simulate and upload) with no base class.

* Composition preserves standard layout and any base classes.
* One object can hold multiple handles to participate in multiple phases.
* Removal recovers the owner with `offsetof`. Because `joblet_t` stores no handle ID, each phase drains one handle type at a time.

### render_thread_and_workers

A render thread runs 60 frames. Each frame submits high-priority frame jobs in a batch, submits low-priority background jobs individually, wakes workers, and helps drain the tree until the frame finishes.

* Best-effort removal: `try_remove` checks one subtree per priority, so `nullptr` does not guarantee an empty tree. Workers retry before they sleep.
* Caller-owned sleep and wake: a generation counter under a mutex ensures workers do not lose early wakeups.
* Explicit subtree ownership: `initialize(tree, thread_index)` binds each thread to a fixed subtree regardless of thread start order.
* Cache-line alignment: `alignas(k_false_sharing_size)` prevents false sharing when two workers modify adjacent jobs.
* Strict priority: low-priority background jobs run only when no high-priority frame jobs exist.

### event_count_workers

Extends `render_thread_and_workers`: each frame job adds a follow-up job, and workers park on an event count instead of a mutex counter.

* Every `add` (from the render thread or from inside a job) notifies idle workers.
* Fast path: when no worker sleeps, `notify` executes one `seq_cst` fence and one relaxed atomic load with no mutex lock (0.02ns over a 7.10ns add on M1, versus 4.5ns for a mutex).
* Store-load handshake: workers announce wait, issue a `seq_cst` fence, and retry `try_remove`; adders publish work, issue a `seq_cst` fence, and read the waiter count. At least one side sees the other.
* Safety rests on the tree guarantee that a `try_remove` miss happens only while another in-flight call holds or publishes the joblet. A thread that calls `boost_n` must also notify when it raises work.
* Workers retry before sleep because an OS wakeup costs ~25us on M1.

### idle_wake_workers

Replaces the external event count in `event_count_workers` with `k_idle_wake = true`.

* Both `add` overloads return `[[nodiscard]] joblet_idle_mask_t`, with one bit per idle subtree. On x86, the atomic publish inside `add` already acts as a full barrier, so `add` pays a load and no extra fence (which removes the ~7ns event-count fence on Zen+).
* Each subtree owns a padded sleep slot with a token count. Workers call `announce_idle`, retry `try_remove`, check `contains()` read-only, and then call `cancel_idle` (if work was found) or wait on their slot and call `cancel_idle` after wakeup.
* Adders pass non-zero masks to `claim_idle_worker(mask, preferred_mask)` and deposit a wake token on each claimed slot. `preferred_mask` prioritizes nearby subtrees before fallback to any idle subtree.
* A worker that blocks on an external wait must hand its subtree to another worker first. A heartbeat thread that calls `boost_n` checks `get_idle_mask()` after it raises work.

### boost_heartbeat

Workers execute a continuous high-priority stream while low-priority jobs wait behind it. The program runs without a heartbeat (low work stalls), then with a heartbeat (all low work finishes).

* The heartbeat uses `joblet_boost_context_t`, which owns no subtree, never removes work, and tracks its scan cursor so each tick boosts different joblets.
* `boost_n` promotes joblets only when higher-priority work exists and never promotes into `realtime`.
* Heartbeat frequency and boost count together set the progress floor for low-priority work.
* Long jobs can run in slices, poll `contains_below(original_priority)`, and re-add themselves at their original priority when higher-priority work waits.
* `boost_n` raises priority without a subtree move. All work enters worker subtrees here so workers find boosted jobs beside their local stream.

### tree_settings

One thread uses two trees: a default tree for independent jobs and a custom-settings tree for a serial chain of 1000 steps.

* Derive from `joblet_tree_settings_t` and hide only the constants you change. Hidden constants must keep their exact type and stay `constexpr`.
* Settings are part of the tree and context types, so mismatched contexts fail at compile time.
* `tree_stats_t` does not depend on settings, so both trees share one stats type.
* The chain tree sets `k_defer_cached_leaf_clear = false` (to avoid stale bits when idle workers poll a serial chain continuously) and `k_validate_context = false` (because it checks `initialize()` once). See `joblet_tree_settings.h` for all settings and trade-offs.

### tree_dispatch

Links `joblet::dispatch` and includes `<joblet/joblet_dispatch.h>` instead of `<joblet/joblet_tree.h>`.

* `joblet::dispatch` compiles portable and fast 4-priority tree objects separately (`armv8-a -mno-outline-atomics` vs `armv8.2-a+rcpc` on Android arm64; baseline `x86-64` vs `x86-64-v3` on x86-64) and selects the fastest runnable build at load time.
* `main.cpp` includes only `joblet_dispatch.h`, so it compiles no tree code with its own flags.
* `get_dispatch_table()` inspects CPU features (`getauxval(AT_HWCAP)` on Linux/Android arm64; `CPUID` and `XGETBV` on x86-64) and serves both single-domain and multi-domain topologies.
* `joblet_dispatch_tree_t` and `joblet_dispatch_thread_context_t` cache hot-path function pointers, so each `add` or `try_remove` is one load and one indirect call.
* Each object hides its settings type in an anonymous namespace, and `cmake/check_dispatch_symbols.cmake` verifies that optimized fast objects export no weak or COMDAT code symbols. See `docs/integration.md`.

### tagged_dispatch

Adds 6000 jobs of three types into a 4096-entry tree with `k_joblet_tags = true` and dispatches each job from its 3-bit tag.

* With `k_joblet_tags = true`, `add` takes `joblet_ptr_t` and `try_remove` returns `joblet_ptr_t`.
* `make_joblet_ptr` packs the joblet pointer and tag with no default tag. `get_joblet` and `get_joblet_tag` unpack them. Because `joblet_ptr_t` cannot be dereferenced directly, callers cannot accidentally dereference a tagged pointer.
* Job structs store only payload data -- no function pointer and no vtable.
* Tags occupy no extra memory: they ride in the low pointer bits inside tree entries and in the joblet state word on spill lists, so all 1904 spilled jobs keep their tags.

### steal_order

One thread simulates 8 pinned workers (4 cores x 2 SMT threads, 2 clusters) with a synthetic clock so results are deterministic.

* The tree is topology-agnostic. Callers build per-tier steal masks (SMT sibling, L3 cluster, all workers) and pass them to masked `try_remove`. Each worker's own subtree is always checked first regardless of the mask.
* Any hit resets to tier 0; misses beyond the wait threshold widen by one tier.
* Strict priority overrides the steal mask: a worker at tier 0 still steals a remote `realtime` job before its own `low` jobs.
* Use this pattern for data-heavy jobs on pinned threads. For small jobs or unpinned platforms, keep the default `try_remove`.

### tick_phases

Runs three phases per frame (pre-physics, physics, post-physics) with look-ahead across phases and a periodic share for render jobs.

* The tree has no phase logic. The caller allocates 10 priorities (`realtime`, `high`, high/normal tiers per phase, `render`, `low`) and maps each phase to its priorities.
* When a phase ends, its priorities are empty, so the next phase becomes the highest active priority automatically and idle workers look ahead into future phases.
* Monotonic phase IDs (`frame * 3 + phase`) let `add_phase_job` clamp each job to at least the current phase. Because fixed priorities cannot wrap, next-frame jobs wait in a queue until the next frame starts.
* Workers first call masked `try_remove` with `live_priority_mask` to skip completed phases, then fall back to default `try_remove` to clear stale bits and preserve the miss guarantee for parked workers.
* Render jobs sit below all phases. One removal in 8 probes `k_render_priority` through a second context on the same subtree so phase removals do not skew the render descent bias.
* A render budget caps queued render jobs so render submission cannot fill the tree.
* Render work has no phase slot (a phase slot would promote leftover render work ahead of the next phase's high tier), and `k_starved_removal_period` rotates across all lower priorities rather than render alone.

Rules the caller must enforce outside this example:

* The share counts joblets, not time. Choose the period `k` from measured job lengths; different workers can use different periods.
* If a thread adds render work and never removes, keep its subtree in the steal masks of workers that drain render work.
* At most 15 priorities minus `realtime`, `high`, `render`, and `low` allow up to 5 two-tier phases.
* `boost_n` raises work one priority per call and can cross a phase boundary, so do not mix `boost_n` with phase priorities.
* Keep look-ahead jobs short (or split them) because a worker cannot preempt a job once it starts.

See `docs/benchmarks/priorities.md` ("A frame in phases") for measurements and `docs/graveyard/tick_phase_helper_and_layouts.md` for rejected layouts.

### tree_of_domains

Uses `k_topology = joblet_tree_topology_t::multi_domain` to give 72 workers across 5 clusters one dedicated subtree each.

* Single-domain trees support at most 64 subtrees; multi-domain trees support up to 64 domains of 1 to 64 subtrees (4096 subtrees total).
* Subtrees inside a domain are contiguous, so pin threads of each L3 cluster to consecutive indices.
* In a multi-domain tree, bit `N` of `steal_mask` selects domain `N` rather than subtree `N`. A worker's own subtree is always checked first, and strict priority still overrides the steal mask.
* Use `multi_domain` on machines with more than 64 workers or multiple L3 clusters; keep the default topology on single-cluster machines with 64 or fewer threads. See `docs/benchmarks/topology.md`.
