# Significant changes per release

## 1.0.0

Initial public release of the Joblet Framework.

### Core library

* Add the header-only C++20 concurrent work tree (`joblet_tree_t`) and its user-owned types (`joblet_t`, `joblet_thread_context_t`, `joblet_boost_context_t`, `joblet_tree_settings_t`, `joblet_tree_stats_t`, `joblet_priority_t`, and `joblet_version.h`) for 64-bit platforms (`x86-64` and `ARM64`).
* Support 1 to 15 priority levels as a template argument (`4` by default) with strict-priority hierarchical 64-bit bitmask descent and intrusive overflow spill lists.
* Support three tree topologies through `joblet_tree_settings_t::k_topology`: `single_subtree` (one subtree, two levels), `single_domain` (up to 64 subtrees, three levels), and `multi_domain` (up to 4096 subtrees across up to 64 domains, four levels).
* Provide caller-owned buffer placement (`calculate_size`, `make`, `destroy`) alongside heap-backed construction, with zero external runtime dependencies.
* Provide single and batch `add`, strict-priority and masked `try_remove` (`priority_mask` and `steal_mask`), `contains_below`, and `get_stats`.
* Add starvation defense through heartbeat-driven `boost_n` and opt-in worker-side `k_starved_removal_period`.
* Add opt-in 3-bit joblet tags (`k_joblet_tags`, `joblet_ptr_t`) and opt-in idle wake masks (`k_idle_wake`, `announce_idle`, `cancel_idle`, `claim_idle_worker`, `get_idle_mask`).
* Add opt-in `extern template` support (`JOBLET_EXTERN_TEMPLATE`, `JOBLET_EXTERN_TREE`, `JOBLET_INSTANTIATE_TREE`) to reduce compile time across consumer translation units.

### Runtime multi-ISA dispatch

* Add the optional `joblet::dispatch` compiled library (`joblet/joblet_dispatch.h`) with load-time CPU feature detection for Android ARM64 (`armv8-a` and `armv8.2-a+rcpc`) and x86-64 (`baseline` and `x86-64-v3`), plus build-time weak-symbol leak checks.

### Build, verification, and documentation

* Add CMake package install and export rules for `find_package(joblet)` (`joblet::joblet` and `joblet::dispatch`).
* Add unit tests across nine compile-time setting variants, standalone public header include checks, automatic tail-call disassembly checks, sanitizer builds (TSan, ASan, UBSan), and GenMC RC11 model checks.
* Add 13 runnable single-file examples, a Google Benchmark suite with Apple Silicon and Android CPU counter support and head-to-head oneTBB and Work Contracts arms, and a browsable MkDocs and Doxygen documentation site.
