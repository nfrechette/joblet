<p align="center">
  <img src="./docs/images/joblet_banner.jpg" alt="Joblet" width="720" />
</p>

[![CLA assistant](https://cla-assistant.io/readme/badge/nfrechette/joblet)](https://cla-assistant.io/nfrechette/joblet)
[![Build status](https://github.com/nfrechette/joblet/actions/workflows/build_push.yml/badge.svg)](https://github.com/nfrechette/joblet/actions/workflows/build_push.yml)
[![GitHub release](https://img.shields.io/github/release/nfrechette/joblet.svg)](https://github.com/nfrechette/joblet/releases)
[![Documentation](https://img.shields.io/badge/docs-API%20reference-blue)](https://nfrechette.github.io/joblet/)
[![GitHub license](https://img.shields.io/badge/license-MIT-blue.svg)](https://raw.githubusercontent.com/nfrechette/joblet/main/LICENSE)
[![Conan](https://img.shields.io/conan/v/joblet)](https://conan.io/center/recipes/joblet)

# Joblet Framework

Joblet is a portable, header-only **C++20** task scheduler for real-time applications on **64-bit platforms**. It uses standard C++ atomics with no OS scheduler dependency and no external runtime dependencies.

Joblet schedules work, and your application runs it. Each `joblet_t` stores one internal state word and no payload, callback, or allocator hook. You embed `joblet_t` in your own job type, submit it to a `joblet_tree_t`, and invoke it yourself when `try_remove` returns its pointer.

## Philosophy

Joblet follows five design rules for easy integration into game engines and real-time systems:

* **100% C++20 headers:** Add `includes/` to your include path or link `joblet::joblet` in CMake. An optional compiled target (`joblet::dispatch`) adds load-time multi-ISA dispatch for Android arm64 and x86-64.
* **Portable across 64-bit platforms:** The core library relies only on standard C++20 `<bit>` and `std::atomic` on 64-bit targets (`x86-64` and `ARM64`).
* **Zero runtime dependencies:** You do not need the `external/` submodules to build or ship the library.
* **Caller-owned lifecycle:** Your application controls job memory, buffer allocation, thread pools, and dispatch. The tree never allocates, copies, or invokes a joblet.
* **Priority and topology control:** Configure 1 to 15 priorities as a template argument (`4` by default). Group up to 4096 subtrees into cache-aware domains and steer steals with bitmasks.

## Documentation

* [Documentation site](https://nfrechette.github.io/joblet/) -- Browsable guides, benchmarks, implementation details, and generated API reference.
* [Integration guide](./docs/integration.md) -- CMake setup, `JOBLET_EXTERN_TEMPLATE`, priority counts, worker buffer layout, target ISA flags, and `joblet::dispatch`.
* [Getting started](./docs/getting_started.md) -- Local build setup, unit tests, sanitizers, GenMC model checks, benchmarks, Android, and iOS.
* [Examples](./examples/README.md) -- 13 single-file runnable examples from basic single-threaded dispatch to worker pools, idle wake, boost heartbeats, and multi-domain trees.
* [Benchmarks](./docs/benchmark.md) -- Methodology, hardware profiles, and measurements against oneTBB and Work Contracts.
* [Implementation details](./docs/details/README.md) -- Invariants, memory order, cache-line layout, and internal protocols.
* [Prior art](./docs/prior_art.md) -- Comparison with Work Contracts, ClickHouse Silk, Grand Central Dispatch, and oneTBB.

## Quick start

Add joblet in CMake (all tests, examples, and optional targets default to `OFF` when consumed as a subproject):

```cmake
add_subdirectory(external/joblet)
target_link_libraries(my_app PRIVATE joblet::joblet)
```

Include `joblet/joblet_tree.h` and bind one `thread_context_t` per worker thread:

```cpp
#include <joblet/joblet_tree.h>

struct my_job_t : joblet::joblet_t
{
    void (*fn)(my_job_t*) = nullptr;
};

using tree_t = joblet::joblet_tree_t<4>;        // 4 priorities: 0 (highest) to 3 (lowest)
using context_t = tree_t::thread_context_t;

tree_t tree(num_threads);                       // one subtree per worker thread
context_t context;                              // one context per thread, never shared
context.initialize(tree);

my_job_t job;
job.fn = [](my_job_t*) { /* run work */ };

tree.add(context, job, uint32_t(joblet::joblet_priority_t::normal));

while (joblet::joblet_t* next = tree.try_remove(context))
{
    auto* work = static_cast<my_job_t*>(next);
    work->fn(work);
}

context.flush();                                // return cached free entries before tree destruction
```

Read [examples/README.md](./examples/README.md) for multi-threaded pools, caller-owned buffer placement (`tree_t::make`), and steal masks.

## Priority design

A user-space scheduler cannot preempt a task on a core; only the OS kernel can. User-space schedulers therefore choose between two models:

* **One worker pool per priority:** Each priority runs at its own OS thread priority. The kernel provides involuntary preemption and priority-inversion boosts. However, the process holds many more threads than cores and pays context switches, cache eviction, and expensive wakeups.
* **One worker pool with per-priority queues:** Thread count matches core count with no kernel calls on dispatch. Preemption is cooperative, and naive per-thread queues require a linear scan across threads and priorities on every removal.

Joblet uses the single-pool model and replaces the linear scan with hierarchical 64-bit bitmasks (one mask per priority at each tree level). A removal inspects the root masks and descends directly to available work.

To bound starvation without hot-path overhead, a heartbeat thread can call `boost_n` to raise work one level at a time (never into priority `0`). Long tasks can also poll `contains_below` to yield; see [boost.md](./docs/details/boost.md). Alternatively, enable `k_starved_removal_period` so workers periodically serve lower priorities whenever priority `0` is empty; see [starved_removal.md](./docs/details/starved_removal.md). Priority overhead measurements live in [priorities.md](./docs/benchmarks/priorities.md#what-priorities-cost).

## Supported platforms

Joblet requires a **64-bit platform** and a **C++20** compiler. The core headers compile on any 64-bit target that implements C++20 `<bit>` and lock-free 64-bit `std::atomic`.

Continuous integration tests:

* **Linux x64:** GCC 14, GCC 15, Clang 22, Clang 23 (Debug, Release, and `-isa v3`)
* **Linux ARM64:** GCC 14, GCC 15, Clang 22, Clang 23 (Debug and Release)
* **macOS ARM64:** Xcode Clang (Debug and Release)
* **Windows x64:** VS2022 and VS2026, both MSVC and `clang-cl` (Debug, Release, and `-isa v3`)
* **Android ARM64:** NDK (`armv8-a`, `armv8.2-a+rcpc`, and `joblet::dispatch` symbol checks)
* **Verification:** TSan, ASan, UBSan (Clang 23 on Linux x64), and GenMC RC11 model checks

Benchmarks and tests also run manually on iOS (ARM64) and Android (ARM64) devices.

## Build and test

Unit tests require the `external/catch2` submodule, and benchmarks require `external/benchmark`:

```sh
git submodule update --init external/catch2
python3 make.py -build -unit_test -config release
```

See [docs/getting_started.md](./docs/getting_started.md) for sanitizers, GenMC model checks, benchmarks, and mobile targets. See [external/README.md](./external/README.md) for the list of optional test and benchmark submodules. The core library itself requires none of them.

## Contributing

Contributions are welcome. Read [CONTRIBUTING.md](./CONTRIBUTING.md) and the [code of conduct](./CODE_OF_CONDUCT.md) before you open an issue or pull request.
