# Integrate joblet

This document explains how to integrate joblet into an application or engine. The core library is header-only (`joblet::joblet`). An optional compiled target (`joblet::dispatch`) adds load-time multi-ISA dispatch. For API usage, read the [examples](https://github.com/nfrechette/joblet/blob/main/examples/README.md).

## Add joblet to a project

### Header-only target (`joblet::joblet`)

Joblet requires C++20 (`<bit>`) and has no external library dependencies. You do not need the `external/` submodules to build the library.

Add this repository with `add_subdirectory`, `FetchContent`, or `find_package(joblet)`. When joblet is not the top-level CMake project, `JOBLET_BUILD_TESTS`, `JOBLET_BUILD_EXAMPLES`, `JOBLET_BUILD_DISPATCH`, and `JOBLET_INSTALL` default to `OFF`. Directory-wide ISA flags also stay off.

```cmake
add_subdirectory(external/joblet)
target_link_libraries(my_app PRIVATE joblet::joblet)
```

Or install joblet and consume it with `find_package`:

```cmake
find_package(joblet REQUIRED)
target_link_libraries(my_app PRIVATE joblet::joblet)
```

The `joblet::joblet` target sets the include path and requires `cxx_std_20`. If you do not use CMake, add `includes/` to your include path and enable C++20.

Include `joblet/joblet_tree.h` in files that use the tree, or `joblet/joblet.h` in files that only define job types. The compiler builds the header-only tree with your target flags. The ISA section below explains how those flags affect performance.

### Explicit instantiation (`JOBLET_EXTERN_TEMPLATE`)

By default, every source file that includes `joblet/joblet_tree.h` compiles the full tree. In a large project, enable `extern template` mode so the compiler builds each tree type once per binary or library.

1. Define `JOBLET_EXTERN_TEMPLATE` before you include `joblet/joblet_tree.h` in a shared header.
2. Declare the tree with `JOBLET_EXTERN_TREE`:

```cpp
#define JOBLET_EXTERN_TEMPLATE
#include <joblet/joblet_tree.h>

struct my_settings_t : joblet::joblet_tree_settings_t
{
};

JOBLET_EXTERN_TREE(4, my_settings_t);
```

3. In one `.cpp` file, define `JOBLET_EXTERN_TEMPLATE_IMPL` before you include that header.
4. Instantiate the tree with `JOBLET_INSTANTIATE_TREE`:

```cpp
#define JOBLET_EXTERN_TEMPLATE_IMPL
#include "my_scheduler.h"

JOBLET_INSTANTIATE_TREE(4, my_settings_t);
```

Consumer translation units skip the cold implementation headers. Those headers hold drain, bulk steal, spill, eviction, starved removal, boost, slow allocation, lifecycle, stats, and context code. Hot entry points stay visible in the header so callers can inline them: `add`, batch `add`, `try_remove`, masked `try_remove`, `calculate_size`, `contains_below`, and the idle-wake functions.

For a tree with 1 or 2 priorities, use `JOBLET_EXTERN_TREE_NO_BOOST` and `JOBLET_INSTANTIATE_TREE_NO_BOOST` because those trees omit `joblet_boost_context_t`. A translation unit that defines a local custom tree type must define `JOBLET_EXTERN_TEMPLATE_IMPL` before it includes the header.

## Configure the tree

### Priority count

`joblet_tree_t<N>` takes its priority count as a template argument. The thread context, boost context, and stats types take the same count. A context for one count does not compile with a tree of another count.

A priority is a `uint32_t` value below `N`, where `0` is the highest priority. For a 4-priority tree, `joblet_priority_t` names the four levels; cast a name with `uint32_t(joblet_priority_t::high)`.

Valid priority counts range from 1 to 15. A leaf stores one work mask per priority plus one free mask on a single 128-byte cache line, so 15 is the maximum that fits. Each count instantiates a distinct type with its own code, so two counts in one binary produce two copies of the tree.

This repository tests and measures 4 priorities most thoroughly. `tests/sources/test_joblet_tree_num_priorities.cpp` tests the other counts; the benchmarks cover 4 priorities only.

* **5 or more priorities:** Subtree spill state grows by 28 bytes per priority, which increases subtree size.
* **1 or 2 priorities:** A boost raises a joblet by one level and never into priority `0`. These trees have no priority to raise and omit `boost_n`. In a 2-priority tree, continuous priority-0 work can delay priority-1 work without limit.

### Topology and settings

`joblet_tree_settings_t` in `includes/joblet/joblet_tree_settings.h` controls compile-time tree options. To change a default, derive a struct from `joblet_tree_settings_t` and override only the fields you change. Pass your struct as the second template argument of `joblet_tree_t`. See the [`tree_settings` example](https://github.com/nfrechette/joblet/blob/main/examples/tree_settings/main.cpp).

The `k_topology` field selects the tree scale:

* `single_subtree`: two levels (leaf and subtree), one subtree, no root masks.
* `single_domain` (default): three levels, up to 64 subtrees under one root.
* `multi_domain`: four levels, up to 64 domains of 1 to 64 subtrees each (4096 subtrees total). Use this topology for machines with more than 64 threads or to group subtrees by cache cluster. See the [`tree_of_domains` example](https://github.com/nfrechette/joblet/blob/main/examples/tree_of_domains/main.cpp).

### Worker output buffers

The tree pads its own internal state, but your application controls the layout of job output buffers. **Do not place buffers that different workers write on adjacent memory pages.**

On Zen+, the hardware prefetcher of a worker that writes the end of one buffer fetches the first cache lines of the next buffer. The owner of the next buffer must pull those lines back across caches, or across the fabric when the cores sit in different CCXs. That interference slowed a benchmark row by 1.4x to 5.0x and made the first core of each CCX the slowest worker.

One cache line of pad does not prevent this effect because the prefetcher runs further ahead. Leave one unused 4KB page between per-worker output buffers to stop it. See [steal_order_policies.md](details/steal_order_policies.md#page-separation-between-per-worker-buffers). The M1 is not measured for this effect.

## Target ISA and runtime dispatch

Because the core library is header-only, your compiler target flags directly shape the hot paths.

### x86-64

* **Baseline `x86-64`:** Lacks `POPCNT`. The compiler lowers `std::popcount` to a 12-instruction sequence, and four calls sit on live paths in the tree.
* **`x86-64-v2`:** Adds `POPCNT`.
* **`x86-64-v3`:** Adds `BMI1` and `BMI2`. The tree uses `blsi` for bit scans and `andn` for mask clears. On MSVC, `/arch:AVX2` enables these instructions.

If your binary targets `x86-64-v3` or higher, build the header-only library directly with your target flags. If your binary must run on baseline x86-64 CPUs and still run fast on newer CPUs, use `joblet::dispatch` below.

### Android arm64

A default Android NDK build (`arm64-v8a`) runs on all arm64 devices, but it adds heavy overhead to joblet. You have three options to avoid that overhead: raise the ARM architecture target, disable outline atomics, or link `joblet::dispatch`. Only `joblet::dispatch` stays both portable and fast.

#### What the NDK builds by default

The `arm64-v8a` ABI targets ARMv8.0, so the NDK compiles with `-march=armv8-a`. That target has no LSE atomics and no RCpc loads. Two effects follow.

**Every atomic read-modify-write becomes a function call.** On Android arm64, clang enables `-moutline-atomics` by default. The compiler replaces each `fetch_add`, `fetch_or`, `fetch_and`, and compare-exchange with a call to a `compiler-rt` helper such as `__aarch64_ldadd8_acq_rel`. Each helper reads a flag from `getauxval(AT_HWCAP)` at load time and branches to either an LSE instruction or an LL/SC loop.

That helper call breaks joblet's leaf-function layout. A function that calls a helper must save its return address, so the compiler emits a prologue, an epilogue, and a stack frame. Joblet structures its add and descent paths as frameless leaf functions that end in tail jumps; see [descent_and_tail_calls.md](details/descent_and_tail_calls.md#tail-call-contract). NDK r30, Release, from the same source:

| function | `armv8-a` (NDK default) | `armv8.1-a` or later |
| --- | --- | --- |
| `try_remove` | 198 instructions, a frame, 47 stack accesses, 8 helper calls | 98 to 100 instructions, no stack access |
| `add` (one joblet) | 43 instructions, a frame, 12 stack accesses | 25 instructions, no stack access |
| `drain_local` | 172 instructions, 29 stack accesses | 122 instructions, no stack access |

**The priority walk uses its relaxed form.** `k_relaxed_priority_walk` enables itself when `__ARM_FEATURE_RCPC` is not defined; see [descent_and_tail_calls.md](details/descent_and_tail_calls.md#relaxed-priority-walk-without-rcpc). That macro reflects the compiler target rather than the runtime CPU. An `armv8-a` build therefore uses the relaxed walk even on cores that support `ldapr`, which includes every phone core since Cortex-A55 and Cortex-A75.

In its relaxed form, `try_remove` executes 4 `ldar` and 4 `dmb ishld` instructions. The acquire form executes 12 `ldar` on `armv8-a` and 12 `ldapr` on a target with RCpc.

**The faster walk depends on the CPU core.** The conservative default comes from the Apple A10X. That core lacks RCpc and pays about 40 cycles per `ldar`, so the relaxed walk is up to 65% faster there. On the Pixel 9 (Cortex-X4, A720, and A520), `ldar` is cheap and `dmb ishld` is costly. The relaxed walk is slower on all three targets there. Android runs on both core classes, and this repository has no measurements on ARMv8.0 cores. Keep the default unless you measure your minimum-spec devices.

#### Measurements on a Pixel 9

Six builds of one tree, measured in cycles and instructions per operation with `-counters`. Each cell shows the lower of two interleaved rounds. `v8` is the NDK default, `v81` is `armv8.1-a`, and `v92` is `armv8.2-a+rcpc` plus the rest of ARMv9.2 (which the Pixel 9 cores implement). NDK r30 builds every binary with default worker placement. Thread 1 runs on the X4, threads 2 to 4 on the A720s, and threads 5 to 8 on the A520s.

Cycles per operation:

| row | `v8` relaxed (NDK default) | `v8` acquire | `v81` relaxed | `v81` acquire | `v92` acquire | `v92` relaxed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `add` | 34.1 | 34.2 | 30.1 | 30.2 | 30.0 | 30.1 |
| removal, `realtime` (`drain/priority:0`) | 52.0 | 43.0 | 51.1 | 40.3 | 38.0 | 50.1 |
| removal, `low` (`drain/priority:3`) | 49.4 | 37.9 | 45.4 | 33.3 | 31.7 | 45.5 |
| remove and add, 1 thread (`local`) | 75.9 | 61.9 | 54.3 | 55.5 | 47.7 | 54.4 |
| remove and add, 4 threads | 71.9 | 61.2 | 59.1 | 54.9 | 47.9 | 59.0 |
| remove and add, 8 threads | 88.7 | 78.2 | 69.1 | 67.4 | 62.3 | 69.3 |
| steal | 46.3 | 47.6 | 44.1 | 44.7 | 44.2 | 44.8 |
| mixed priorities, 1 thread (`priority_mix/mix:1`) | 157.8 | 149.0 | 141.3 | 142.7 | 134.1 | 135.8 |

Instructions per operation (identical across rounds):

| row | `v8` relaxed | `v8` acquire | `v81` and `v92`, relaxed | `v81` and `v92`, acquire |
| --- | ---: | ---: | ---: | ---: |
| `add` | 74.1 | 74.1 | 53.3 | 53.3 |
| removal, `realtime` | 116.0 | 115.0 | 78.4 | 77.4 |
| remove and add | 172.4 | 174.4 | 121.4 | 123.4 |
| steal | 173.9 | 177.9 | 136.2 | 140.2 |

Key results from the two tables:

* **Inline LSE removes 21% to 34% of instructions on every row.** In cycles, it cuts `add` by 12%, the 1-thread remove-and-add loop by 28%, and isolated removal by 2% to 8%.
* **The relaxed walk adds 21% to 44% more cycles to removal on all three targets** (about 10 cycles) because of `dmb ishld`. The remove-and-add loop pays 11% to 23% at 1, 4, and 8 threads, so the X4, A720, and A520 show the same trend.
* **RCpc reduces removal and loop cycles by another 5% to 14%** at the same instruction count. `ldapr` does not wait for older stores the way `ldar` does.
* **Combined, the fastest build uses 27% to 37% fewer cycles than the NDK default** on removal and on the loop. Mixed-priority rows at 4 and 8 threads and the four graph shapes vary by less than their 6% to 9% round spread. This pass does not separate the builds there.

To reproduce these numbers, configure `joblet_bench` for each build with the NDK CMake toolchain (as `make.py -compiler android -bench -counters` does). Add the target and walk flags to `CMAKE_CXX_FLAGS`, for example `-march=armv8.2-a+rcpc -DJOBLET_BENCH_RELAXED_PRIORITY_WALK=0`. Run `--benchmark_filter=bm_counters_` on the phone for each build.

#### Android build options

| build | runs on | leaf functions | cost |
| --- | --- | --- | --- |
| `-march=armv8-a` (NDK default) | every arm64 core | no | helper call per atomic; stack frame on each function with an atomic |
| `-march=armv8-a -mno-outline-atomics` | every arm64 core | yes | inline LL/SC loop per atomic; retries under contention where LSE does not |
| `-march=armv8.2-a+rcpc` | Cortex-A55, A75, and newer cores | yes | `SIGILL` on ARMv8.0 cores (Cortex-A53, A57, A72, A73) |
| `joblet::dispatch` (load-time selection) | every arm64 core | yes, in both builds | one indirect call per tree entry |

* **Raise the target to `armv8.2-a+rcpc`:** This is the simplest option when your minimum device specification allows it. It gives inline LSE, the acquire walk with `ldapr`, and no stack frames. Google Play does not filter by CPU feature, so exclude ARMv8.0 devices manually with Play Console device exclusion rules.
* **Disable outline atomics (`-mno-outline-atomics`):** This keeps ARMv8.0 support and leaf functions. On cores without LSE, it removes the helper call overhead around the LL/SC loop. On cores with LSE, it replaces far-atomic LSE instructions with inline LL/SC loops.
* **Link `joblet::dispatch`:** This is the general solution when one binary must run on every arm64 device at full speed on modern cores.

### Multi-ISA runtime dispatch (`joblet::dispatch`)

Set `JOBLET_BUILD_DISPATCH` to `ON` to build the optional `joblet::dispatch` target. From an installed package, request it with `find_package(joblet REQUIRED COMPONENTS dispatch)`:

```cmake
set(JOBLET_BUILD_DISPATCH ON CACHE BOOL "" FORCE)
add_subdirectory(external/joblet)
target_link_libraries(my_app PRIVATE joblet::dispatch)
```

`joblet::dispatch` compiles the 4-priority tree into two separate object files and links them into one static library with position-independent code:

* **Android arm64 (`arm64-v8a`):** `armv8-a` with `-mno-outline-atomics` for the portable object, and `armv8.2-a+rcpc` for the fast object (in Release, RelWithDebInfo, and MinSizeRel builds).
* **x86-64:** baseline `x86-64` for the portable object, and `x86-64-v3` (`/arch:AVX2` on MSVC) for the fast object (in Release, RelWithDebInfo, and MinSizeRel builds).

At program load time, `joblet::dispatch` reads CPU features and selects the fastest supported build. It calls `getauxval(AT_HWCAP)` on Linux and Android arm64 to test `HWCAP_ATOMICS` and `HWCAP_LRCPC`, and reads `CPUID` and `XGETBV` on x86-64.

Include `<joblet/joblet_dispatch.h>` instead of `<joblet/joblet_tree.h>`. Use `joblet::joblet_dispatch_tree_t`, `joblet::joblet_dispatch_thread_context_t`, and `joblet::joblet_dispatch_boost_context_t`. See the [`tree_dispatch` example](https://github.com/nfrechette/joblet/blob/main/examples/tree_dispatch/main.cpp).

**Multi-domain support:** Each ISA build also includes a `multi_domain` tree for machines with more than 64 threads. Construct it with an array of domain sizes, such as one domain per cache cluster:

```cpp
const uint32_t domain_sizes[] = { 8, 8, 8, 8 };    // Four domains with eight subtrees each.
joblet::joblet_dispatch_tree_t tree(domain_sizes, 4);
```

Load-time selection picks the ISA build for both topologies because both require the same CPU features. Call `get_dispatch_table(joblet_dispatch_topology_t::multi_domain)` to inspect the multi-domain table directly. `joblet_dispatch_table_t::topology` identifies the topology of a table, and a `single_domain` table rejects domain sizes. In a `multi_domain` tree, each thread context binds to a flat subtree index. Subtrees in one domain occupy consecutive indices, and a steal mask holds one bit per domain.

**Dispatch overhead:** `joblet_dispatch_tree_t` caches function pointers on the tree object. Each `add` or `try_remove` loads one pointer and makes one indirect call instead of an inline expansion. On the M1, inline expansion saves 2.6% to 3.1% on one mixed-priority row and 0% on the other rows; see [entry_point_inlining.md](details/entry_point_inlining.md). On Android arm64, one indirect call replaces eight helper calls and a stack frame in `try_remove`.

### ODR and symbol rules for custom multi-ISA builds

If you build your own multi-ISA wrapper instead of `joblet::dispatch`, follow these four rules to avoid silent linker bugs and `SIGILL` crashes on older CPUs.

1. **Give each ISA build a private settings type.** Two settings structs create distinct types (`joblet_tree_t<4, settings_a_t>` and `joblet_tree_t<4, settings_b_t>`) with distinct symbol names. However, two translation units that compile the same `joblet_tree_t<4>` with different target flags violate the one-definition rule (ODR). The linker then silently drops one copy. The default `joblet_tree_settings_t` has the same hazard because two of its constants read target macros. Give each ISA build its own settings struct in an anonymous namespace and set all target-dependent fields explicitly.

2. **Block weak and COMDAT symbol leaks from non-member helpers.** Functions outside the tree class share one symbol across translation units, such as tree bias helpers and `libc++` `<atomic>` helpers. NDK r30 inlines all of them in Release builds, so the two objects share no weak symbols. Without optimization, they share about 60 weak symbols: the fast copies contain `ldadd` while the portable copies contain LL/SC loops. The linker can pick the LSE copy for both and cause `SIGILL` on ARMv8.0 devices. A test on an LSE phone does not catch this fault. Omit fast target flags in Debug builds and verify the fast object after each optimized build. `joblet::dispatch` enforces both rules: `cmake/check_dispatch_symbols.cmake` fails the build if the fast object defines any weak or COMDAT code symbol.

3. **Do not include `joblet/joblet_tree.h` in `joblet::dispatch` callers.** Include only `joblet/joblet_dispatch.h`. Otherwise, the caller compiles a third tree copy with caller flags.

4. **Use a per-file Clang target attribute only in a single wrapper file.** To build one RCpc tree without a separate CMake target, apply a target attribute in one wrapper file. That wrapper must be the only file in the program that includes `joblet/joblet_tree.h`. Any other file that includes the header without the attribute compiles a second copy, and the linker picks one silently.

```cpp
#pragma clang attribute push(__attribute__((target("arch=armv8.2-a+rcpc"))), apply_to = function)
#include "joblet/joblet_tree.h"
#pragma clang attribute pop

// Select the acquire walk here because the attribute does not define __ARM_FEATURE_RCPC.
struct rcpc_settings_t : joblet::joblet_tree_settings_t
{
	static constexpr bool k_relaxed_priority_walk = false;
};

using rcpc_tree_t = joblet::joblet_tree_t<4, rcpc_settings_t>;
```

NDK r30 emits inline `ldaddal` and `ldapr` for this wrapper. Because `__ARM_FEATURE_RCPC` applies to the whole translation unit, the attribute does not define it, so the wrapper must set `k_relaxed_priority_walk = false` explicitly.

## Assert behavior

Joblet uses compile-time macros from `joblet/joblet_config.h` to control assert behavior. Asserts are fatal: a failed assert must terminate or unwind execution, or behavior is undefined. Every translation unit that links together must use the same assert mode because `JOBLET_HAS_ASSERT_CHECKS` adds internal verification fields to `joblet_tree_t`, `joblet_thread_context_t`, and `joblet_boost_context_t`.

Four modes are available:

* **Disabled (default):** Define none of the macros below. The compiler removes all assert checks and verification fields.
* **Abort:** Define `JOBLET_ON_ASSERT_ABORT`. A failed assert prints the message to `stderr` and calls `std::abort()`.
* **Throw:** Define `JOBLET_ON_ASSERT_THROW`. A failed assert throws `joblet::runtime_assert`, which derives from `std::runtime_error`.
* **Custom:** Define `JOBLET_ON_ASSERT_CUSTOM` to the name of a handler function:

```cpp
void on_custom_assert_impl(const char* expression, int line, const char* file, const char* format, ...);
#define JOBLET_ON_ASSERT_CUSTOM on_custom_assert_impl
```

You can also define both `JOBLET_ON_ASSERT_CUSTOM` and your own `JOBLET_ASSERT(expression, format, ...)` macro:

```cpp
#define JOBLET_ON_ASSERT_CUSTOM
#define JOBLET_ASSERT(expression, format, ...) checkf(expression, ANSI_TO_TCHAR(format) __VA_OPT__(,) __VA_ARGS__)
```

If your custom handler uses a different format specifier for `const char*` arguments, override `JOBLET_ASSERT_STRING_FORMAT_SPECIFIER` before you include Joblet headers.
