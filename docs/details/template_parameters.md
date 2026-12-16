# Template Parameters: Priority Count and Settings

`joblet_tree_t<num_priorities, settings_t>` and its companion context types are templated on the priority count and a compile-time settings struct.

## Priority count (`num_priorities`)

`joblet_tree_t`, `joblet_thread_context_t`, `joblet_boost_context_t`, `joblet_tree_stats_t`, `joblet_subtree_t`, `joblet_leaf_t`, and `joblet_domain_t` take `uint32_t num_priorities`, with priorities passed at run time as `uint32_t`.

**Supported range is 1 to 15 priorities:**

* A leaf stores one 8-byte work mask per priority plus one 8-byte `free_joblet_mask` on a single 128-byte `k_min_false_sharing_size` line, which fits at most 15 priorities (and likewise for spilled subtree masks).
* Above 4 priorities, a subtree's spill metadata expands onto additional cache lines without mixing field kinds.
* Packed descent words allocate `std::bit_width(num_priorities - 1)` bits (2 for 4 priorities, 0 for 1).
* Trees with fewer than 3 priorities omit `boost_n` via a `requires` clause (and `joblet_boost_context_t` enforces this with `static_assert`), because `boost_n` never raises into priority 0.

### Priority narrowing

Four call sites (`try_give_entry_to_spilled_joblet`, `boost_resident_joblets_in_range`, and `try_bulk_steal_from_subtree`) cast `priority` from `uint32_t` to `uint8_t` to preserve the register allocation that existed when priority was an 8-bit enum. Because `k_max_priorities <= 15`, the cast loses no bits. Check disassembly before you add or remove a cast.

## Settings (`settings_t`)

Compile-time configuration lives as `static constexpr` members of `joblet_tree_settings_t` in `includes/joblet/joblet_tree_settings.h`, passed as `class settings_t = joblet_tree_settings_t`. Callers derive from `joblet_tree_settings_t` and override only the constants they change (following `acl::decompression_settings`).

* **ODR safety:** encoding settings in the type lets one program hold two trees with different settings without conflicting definitions, and mismatched contexts fail at compile time (`joblet_impl::tree_settings` concept). Seven former build macros trigger `#error` in `joblet_utils.h` naming the replacement constant.
* **Remaining macros:** `JOBLET_PACK_DESCENT_ARGS` (ABI property fixed by the target platform) and `JOBLET_CASCADE_STATS` / `JOBLET_EVICTION_STATS` (diagnostic node counters) remain macros in `joblet_utils.h`.
* **Compile-time dispatch:** branches use `if constexpr`, setting-specific members use `requires` clauses, and opposite-clause pairs use distinct names (such as `_unsplit`) to avoid MSVC C2244.
* **Zero-size optional members:** disabled data members use `joblet_impl::optional_member_t` with `JOBLET_NO_UNIQUE_ADDRESS` (`[[msvc::no_unique_address]]` on MSVC and `clang-cl`), so removed members take zero bytes and contexts stay within one 128-byte cache line.
* **Platform defaults:** `k_free_entry_cache_by_pointer` and `k_relaxed_priority_walk` keep `#if` guards on architecture and `__ARM_FEATURE_RCPC`; see [integration.md](../integration.md).
