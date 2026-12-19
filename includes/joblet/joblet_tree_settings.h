#pragma once

////////////////////////////////////////////////////////////////////////////////
// The MIT License (MIT)
//
// Copyright (c) 2026 Nicholas Frechette & Joblet contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
////////////////////////////////////////////////////////////////////////////////

#include "joblet/joblet_utils.h"

#include <bit>
#include <concepts>
#include <cstdint>

namespace joblet
{
	/// Selects the number of mask levels and the maximum subtree count of a tree.
	/// See k_topology in joblet_tree_settings_t.
	enum class joblet_tree_topology_t : uint32_t
	{
		/// Two levels (leaf, subtree). Holds one subtree and has no root masks.
		single_subtree,

		/// Three levels (leaf, subtree, root). Holds up to 64 subtrees. Default.
		single_domain,

		/// Four levels (leaf, subtree, domain, top). Holds up to 64 domains of up to
		/// 64 subtrees each (4096 subtrees total).
		multi_domain,
	};

	/// Compile-time configuration for joblet_tree_t and its contexts.
	/// Settings are part of the template type, so one program can instantiate trees with
	/// different settings without ODR violations, and contexts cannot cross tree types.
	///
	/// Derive from this struct and hide only the static constexpr fields you want to change.
	/// Any field you omit keeps its default value:
	///
	/// ```cpp
	/// struct my_settings_t : joblet::joblet_tree_settings_t
	/// {
	///     // Disable deferred clears for workers that poll chains without park logic.
	///     static constexpr bool k_defer_cached_leaf_clear = false;
	/// };
	///
	/// using my_tree_t = joblet::joblet_tree_t<4, my_settings_t>;
	/// using my_context_t = my_tree_t::thread_context_t;
	/// ```
	///
	/// Platform-dependent defaults read compiler target macros. Build all translation units
	/// that share a tree type with the same target flags to avoid ODR violations.
	/// See docs/integration.md.
	///
	/// Legacy build macros are no longer supported. A build that defines one fails in joblet_utils.h.
	struct joblet_tree_settings_t
	{
		/// Enables a secondary free-entry cache for entries released outside the primary add cache.
		///
		/// True: removals outside the add cache collect in a release cache. That cache follows a
		/// drain across leaves and returns a whole leaf in one atomic update.
		/// False: removals cache an entry only if it matches the add-cache leaf, and return other
		/// entries one bit at a time. The primary add cache and flush rules stay the same.
		///
		/// Benefits: reduces atomic contention on drains. On Zen+, removals are 14% to 25% faster
		/// at every priority. On M1, stencil graph traversals are 24% to 31% faster at four and
		/// eight threads.
		/// Costs: mixed-priority workloads under load lose about 4% because stolen entries miss
		/// the add cache. Subtrees with four or more shared contexts run 1.04x to 1.47x slower
		/// on M1. Set this to false for those workloads.
		static constexpr bool k_free_entry_release_cache = true;

		/// Controls whether free-entry caches track leaves by pointer alone or with a leaf index.
		///
		/// True: the release cache stores only the leaf pointer, and add publishes directly into
		/// the cached leaf pointer.
		/// False: the release cache also stores the leaf index, and add derives the leaf from the
		/// entry index. This setting still controls the publish path when k_free_entry_release_cache
		/// is false.
		///
		/// Trade-off: on M1, true removes 9 instructions from drain and 2 from add.
		/// On Zen+, false is about 13% faster for add/remove pairs because the x86 lock cmpxchg
		/// publish stalls retirement until the store queue drains.
		///
		/// Default: true on AArch64, false on other architectures.
#if defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
		static constexpr bool k_free_entry_cache_by_pointer = true;
#else
		static constexpr bool k_free_entry_cache_by_pointer = false;
#endif

		/// Defers the subtree work-bit clear when a removal empties the context's add-cache leaf.
		///
		/// True: that removal leaves the subtree bit set so the next add repairs the leaf bit
		/// without a root write. Deferral turns off if the subtree holds lower-priority work.
		/// False: every removal that empties a leaf clears the parent masks immediately.
		///
		/// Benefits (measured on M1): cuts root-mask writes. At eight threads, the drained
		/// population benchmark drops from 89.9ns to 2.88ns per operation, stencil graphs run
		/// 31% to 36% faster, and remove-then-add pairs run 10% faster.
		/// Costs: idle workers that poll an almost empty tree hit the stale bit.
		/// On bm_task_graph_chain with no park logic, latency rises by 30% to 2.4x.
		/// A park after 32 misses removes that regression; disable this only for unparked pollers.
		static constexpr bool k_defer_cached_leaf_clear = true;

		/// Splits the drain fast path from its cold fallback paths.
		///
		/// True: the common removal path compiles as a frameless leaf function that tail-jumps
		/// to out-of-line helpers on misses.
		/// False: the drain stays in one function with a stack frame for miss paths.
		///
		/// Trade-off: on Zen+, local removals are 5.7% to 13.2% faster and remove-then-add pairs
		/// are 5.3% to 8.0% faster. On M1, nine of ten payload shapes are 0.1% to 4% faster,
		/// while short multiply chains through a stack slot are about 9% slower due to
		/// out-of-order overlap differences. Disable this only for workloads dominated by that shape.
		static constexpr bool k_split_drain = true;

		/// Uses relaxed loads in the priority walk at the start of try_remove, paired with one
		/// acquire fence before the drain.
		///
		/// True: the walk loads subtree and root masks relaxed and issues one acquire fence when
		/// it hands a non-zero mask to the drain.
		/// False: every mask load in the priority walk uses acquire memory order.
		///
		/// Trade-off: balances acquire-load cost against root-line coherence traffic (a low-priority
		/// removal reads seven masks).
		///  * With RCpc (ldapr): acquire loads are cheap, and the relaxed walk adds +0.9% to +4.0%
		///    overhead on mixed M1 workloads at 5 to 8 threads.
		///  * Without RCpc (ldar): acquire loads stall behind older release stores. On A10X, the
		///    relaxed walk cuts removals from 37.9ns-88.5ns down to 30.6ns-30.9ns across priorities.
		///  * On x86-64, both settings emit identical code.
		///
		/// Default: true on AArch64 without RCpc, false elsewhere.
#if (defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)) && !defined(__ARM_FEATURE_RCPC)
		static constexpr bool k_relaxed_priority_walk = true;
#else
		static constexpr bool k_relaxed_priority_walk = false;
#endif

		/// Checks on every add and try_remove that the context binds to this tree.
		///
		/// True: each call compares the context's tree pointer to this and traps on a mismatch.
		/// That stops the process immediately so invalid calls cannot corrupt state or hide a bug.
		/// False: the check becomes a debug assert, and an invalid context causes undefined
		/// behavior in release builds. Disable this only if callers guarantee valid bindings.
		///
		/// Builds with assert checks enabled (see joblet/joblet_config.h) also verify a monotonic
		/// tree generation ID on every call and assert in ~joblet_tree_t() that no unflushed
		/// contexts remain. Builds without assert checks pay zero cost for those checks.
		static constexpr bool k_validate_context = true;

		/// Sets how often boost_n scans spill lists before resident entries: one call in this many
		/// per priority. Must be at least 1 (1 always scans spill lists first).
		///
		/// Both stores share one boost budget per priority, and the second store uses any budget
		/// left over. If resident entries always go first, a full tree that continuously seats
		/// joblets can starve its spill lists. On Zen+, period 4 reaches 90% of overflow joblets
		/// in 600ms versus 63% at period 2, and still moves spilled backlogs forward.
		static constexpr uint32_t k_boost_spilled_first_period = 4;

		/// Sets how often try_remove serves a lower priority: one call in this many per context.
		/// 0 disables the feature (default). Trees with one or two priorities reject non-zero values.
		///
		/// On a starved turn, try_remove rotates across lower priorities and checks both resident
		/// entries and spill lists. If that scan misses, try_remove runs an ordinary removal.
		/// This mechanism needs no heartbeat thread and never bypasses priority 0: while priority 0
		/// holds work, every call stays strict.
		///
		/// Trade-off: relaxes strict priority order on at most one call per period and adds one
		/// decrement and branch to try_remove on the context's own cache line.
		/// Each context starts with this value and can override it at run time via
		/// set_starved_removal_period (including 0 for strict order on that thread).
		static constexpr uint32_t k_starved_removal_period = 0;

		/// Attaches a 3-bit user tag to every joblet from add to try_remove.
		///
		/// True: add and try_remove use joblet_ptr_t instead of joblet_t& and joblet_t*.
		/// The tag rides in the low 3 pointer bits (and in the state word while spilled), so the
		/// tree allocates no extra storage. Requires 8-byte pointers and 8-byte joblet alignment.
		/// False: add takes joblet_t& and try_remove returns joblet_t* with zero overhead.
		///
		/// Trade-off: lets callers carry a small work kind without a field in each joblet.
		/// Resident removals add zero release overhead; spill paths add a mask and compare per link.
		static constexpr bool k_joblet_tags = false;

		/// Tracks subtrees with no awake worker in a tree-wide idle mask returned by add.
		///
		/// True: an idle worker calls announce_idle, runs its final try_remove (or try_remove_final),
		/// checks contains() read-only, and sleeps on its subtree queue only if both find no work.
		/// Both add overloads end on a full barrier after publish and return the idle mask read after
		/// publish (usually 0). On a non-zero mask, the caller invokes claim_idle_worker to pick
		/// one eligible subtree and wakes a sleeper there. On x86, the locked publish already acts as
		/// a full barrier, so add pays one load instead of an external ~7ns event-count fence.
		/// False: both add overloads return void with zero overhead.
		///
		/// Policy: one awake worker per subtree. A worker that takes work after announce_idle
		/// clears its bit, and claim_idle_worker clears the bit for the worker it wakes.
		///
		/// If an awake worker blocks outside the scheduler, hand off its subtree (for example,
		/// wake a sleeper or bind a replacement worker to that subtree) so sleepers do not stall.
		/// Pools that switch fibers or run other work during a wait never leave their subtree.
		static constexpr bool k_idle_wake = false;

		/// Number of leaf nodes per subtree. Must be a power of 2 in [1, 64] (default 64).
		///
		/// Each subtree holds k_num_leaf_nodes_per_subtree * k_num_joblets_per_leaf_node joblets
		/// before it borrows, evicts, or spills (4096 by default).
		/// Smaller values reduce per-subtree memory and improve L2 locality at the cost of
		/// earlier borrows, evictions, and spills.
		/// Subtrees with fewer than 8 leaves never run bulk steals.
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = 64;

		/// Number of joblet slots per leaf node. Must be a power of 2 in [1, 64] (default 64).
		///
		/// Smaller values shrink the entry array so tests and model checks can exercise leaf-full,
		/// borrow, eviction, and spill paths with small populations.
		/// Leaves with fewer than 8 entries never run bulk steals.
		static constexpr uint32_t k_num_joblets_per_leaf_node = 64;

		/// Selects the mask hierarchy and subtree capacity of the tree.
		///
		/// single_domain (default): three levels (leaf, subtree, root) for up to 64 subtrees.
		/// Each worker drains its own subtree first and steals from other subtrees.
		///
		/// single_subtree: two levels (leaf, subtree) for one subtree embedded in the tree object.
		/// Removes root masks, cross-subtree borrows, and spilled subtree masks.
		/// Fits single-consumer queues (render, main, or audio threads) and low-core targets.
		/// Every context binds to subtree 0, and masked try_remove ignores steal_mask.
		///
		/// multi_domain: four levels (leaf, subtree, domain, top) for up to 64 domains of 1 to 64
		/// subtrees each (up to 4096 subtrees). Callers map domains to CCXs, NUMA nodes, or core
		/// clusters; subtrees within a domain occupy consecutive flat indices.
		/// Removals steal within the local domain before other domains, and both steal_mask and
		/// the k_idle_wake mask hold one bit per domain.
		/// Trade-off: adds one mask level to publishes and clears that reach the top, and to
		/// cross-subtree steals.
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::single_domain;
	};

	namespace joblet_impl
	{
		// Requires a setting override to match const default_t exactly.
		// This rejects non-constexpr static members and implicit type conversions.
		template<class member_t, class default_t>
		concept setting_has_type = std::same_as<member_t, const default_t>;

		// Validates a settings type for joblet_tree_t and both context types.
		// A derived struct inherits defaults so new settings do not break existing callers.
		// Power-of-2 counts in [1, 64] keep each level within one 64-bit mask and align descent
		// bias lanes with flat entry indices.
		template<class settings_t>
		concept tree_settings = std::derived_from<settings_t, joblet_tree_settings_t>
			&& setting_has_type<decltype(settings_t::k_free_entry_release_cache), bool>
			&& setting_has_type<decltype(settings_t::k_free_entry_cache_by_pointer), bool>
			&& setting_has_type<decltype(settings_t::k_defer_cached_leaf_clear), bool>
			&& setting_has_type<decltype(settings_t::k_split_drain), bool>
			&& setting_has_type<decltype(settings_t::k_relaxed_priority_walk), bool>
			&& setting_has_type<decltype(settings_t::k_validate_context), bool>
			&& setting_has_type<decltype(settings_t::k_boost_spilled_first_period), uint32_t>
			&& (settings_t::k_boost_spilled_first_period >= 1)
			&& setting_has_type<decltype(settings_t::k_starved_removal_period), uint32_t>
			&& setting_has_type<decltype(settings_t::k_joblet_tags), bool>
			&& setting_has_type<decltype(settings_t::k_idle_wake), bool>
			&& setting_has_type<decltype(settings_t::k_num_leaf_nodes_per_subtree), uint32_t>
			&& std::has_single_bit(settings_t::k_num_leaf_nodes_per_subtree)
			&& (settings_t::k_num_leaf_nodes_per_subtree <= 64)
			&& setting_has_type<decltype(settings_t::k_num_joblets_per_leaf_node), uint32_t>
			&& std::has_single_bit(settings_t::k_num_joblets_per_leaf_node)
			&& (settings_t::k_num_joblets_per_leaf_node <= 64)
			&& setting_has_type<decltype(settings_t::k_topology), joblet_tree_topology_t>;

		// Shared topology predicates for requires clauses so out-of-line definitions match token for token.
		template<class settings_t>
		inline constexpr bool k_is_single_subtree = settings_t::k_topology == joblet_tree_topology_t::single_subtree;

		template<class settings_t>
		inline constexpr bool k_is_multi_domain = settings_t::k_topology == joblet_tree_topology_t::multi_domain;
	}

	// Forward declarations with the default settings_t argument written once for all headers.
	template<uint32_t num_priorities, class settings_t = joblet_tree_settings_t>
	class joblet_tree_t;
	template<uint32_t num_priorities, class settings_t = joblet_tree_settings_t>
	class joblet_thread_context_t;
	template<uint32_t num_priorities, class settings_t = joblet_tree_settings_t>
	class joblet_boost_context_t;
}
