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

#include "joblet/joblet.h"
#include "joblet/joblet_tree_settings.h"
#include "joblet/joblet_utils.h"

#include <cstdint>
#include <type_traits>

namespace joblet
{
	template<uint32_t num_priorities>
	struct joblet_leaf_t;

	namespace joblet_impl
	{
		// Holds a data member when is_present is true, and an empty type when it is false.
		// With JOBLET_NO_UNIQUE_ADDRESS, the empty specialization takes no space.
		// initial_value is a template argument because the empty specialization has no member to initialize.
		template<bool is_present, class value_t, value_t initial_value>
		struct optional_member_t
		{
			value_t value = initial_value;
		};

		template<class value_t, value_t initial_value>
		struct optional_member_t<false, value_t, initial_value>
		{
		};

		// Groups all per-context state for k_starved_removal_period into one struct.
		// A single empty fallback avoids the rule that two empty members of one type cannot
		// share an address under JOBLET_NO_UNIQUE_ADDRESS.
		template<uint32_t num_priorities, uint32_t initial_period>
		struct starved_removal_state_t
		{
			// Count of try_remove calls left before the next starved-priority check.
			// ~0U disables starved checks when period is 0.
			uint32_t countdown = initial_period != 0 ? initial_period : ~0U;

			// Active starved-removal period for this context; persists across initialize calls.
			uint32_t period = initial_period;

			// First priority that the rotation checks on the next starved removal.
			uint32_t next_priority = 0;

			// Per-priority bit that alternates between spill lists (1) and resident entries (0)
			// as the first store on each starved removal.
			uint32_t spilled_first_mask = 0;

			// Per-priority descent bias and leaf residency count for starved removals.
			// Starved removals use these fields instead of the main descent bias so ordinary
			// removals cannot lock the starved scan onto the same lanes.
			uint32_t descent_bias[num_priorities] = {};
			uint32_t descent_residency[num_priorities] = {};
		};

		struct no_starved_removal_state_t
		{
		};
	}

	/// Holds a worker thread's registration and per-thread caches for one joblet_tree_t.
	/// Its template parameters match the target tree, so the compiler rejects a mismatch
	/// in priority count or settings.
	///
	/// Allocate one context per worker thread and bind it to the tree before work starts:
	///
	/// ```cpp
	/// void worker_main(joblet_tree_t<4>& tree)
	/// {
	///     joblet_thread_context_t<4> context(tree);
	///
	///     while (running)
	///     {
	///         while (joblet_t* joblet = tree.try_remove(context))
	///         {
	///             my_job_t* job = static_cast<my_job_t*>(joblet);
	///             job->dispatch_fun(job);
	///         }
	///     }
	/// }
	/// ```
	///
	/// Give each thread its own context. Do not share a context across threads.
	/// A context owns no joblets, so a thread can exit while its submitted joblets wait
	/// in the tree. The context must outlive the last tree call that uses it.
	///
	/// A context caches free tree entries so add and try_remove avoid atomic updates to
	/// the tree's free masks. The destructor flushes those entries back to the tree.
	/// Call flush manually if a thread parks or if a context outlives its work.
	///
	/// Use a context only with the tree it binds to, and only while that tree exists.
	/// Flush or destroy every context before you destroy the tree.
	/// Check is_valid or the return value of initialize before you use a context.
	/// With k_validate_context true, an unbound or foreign context traps on add and try_remove.
	/// With k_validate_context false, debug builds assert and release builds have undefined behavior.
	///
	/// Aligned to k_false_sharing_size to prevent false sharing between threads.
	template<uint32_t num_priorities, class settings_t>
	class alignas(k_false_sharing_size) joblet_thread_context_t
	{
		static_assert(joblet_impl::tree_settings<settings_t>, "settings_t is not valid, see joblet_impl::tree_settings");

	public:
		/// Constructs an unbound context. Call initialize on a valid tree before use.
		joblet_thread_context_t() = default;

		/// Constructs a context and binds it to tree with round-robin subtree placement.
		/// Check is_valid after construction because a constructor cannot return a failure status.
		explicit joblet_thread_context_t(joblet_tree_t<num_priorities, settings_t>& tree);

		/// Constructs a context and binds it to subtree_index modulo the tree's subtree count.
		/// Check is_valid after construction because a constructor cannot return a failure status.
		joblet_thread_context_t(joblet_tree_t<num_priorities, settings_t>& tree, uint32_t subtree_index);

		joblet_thread_context_t(const joblet_thread_context_t&) = delete;
		joblet_thread_context_t& operator=(const joblet_thread_context_t&) = delete;

		/// Binds this context to tree and assigns the next subtree round robin.
		/// Call this function after you construct tree and before the first add or try_remove.
		/// A repeat call flushes any cached entries and drops the previous binding.
		/// Multiple contexts may share one subtree.
		/// Returns true if this context is valid, or false if tree has no subtrees.
		bool initialize(joblet_tree_t<num_priorities, settings_t>& tree);

		/// Binds this context to tree at subtree_index modulo the tree's subtree count.
		/// Call this function after you construct tree and before the first add or try_remove.
		/// A repeat call flushes any cached entries and drops the previous binding.
		/// Multiple contexts may share one subtree.
		/// Returns true if this context is valid, or false if tree has no subtrees.
		bool initialize(joblet_tree_t<num_priorities, settings_t>& tree, uint32_t subtree_index);

		/// Returns true if this context holds a binding to a valid tree.
		bool is_valid() const { return m_tree != nullptr; }

		/// Returns all cached free entries held by this context to its tree.
		/// Call flush before a thread parks, before you destroy the tree, and before get_stats.
		/// Tree stats balance only after every active context flushes its cached entries.
		/// Does nothing if this context is unbound or already flushed.
		void flush();

		/// Sets how often try_remove checks a lower priority: one call in period.
		/// A period of 0 keeps strict priority order for this thread.
		/// The period starts at settings_t::k_starved_removal_period and persists across initialize.
		/// Only the owner thread may call this function. Exists only when the setting is non-zero.
		void set_starved_removal_period(uint32_t period)
			requires (settings_t::k_starved_removal_period != 0)
		{
			m_starved_removal.period = period;
			m_starved_removal.countdown = period != 0 ? period : ~0U;
		}

		/// Returns the active starved-removal period for this context.
		uint32_t get_starved_removal_period() const
			requires (settings_t::k_starved_removal_period != 0)
		{
			return m_starved_removal.period;
		}

		/// Flushes cached free entries back to the tree.
		~joblet_thread_context_t();

	private:
		// Sentinel for an unanchored leaf cache.
		// An empty mask on an anchored leaf still lets the next removal into that leaf refill
		// the cache without an atomic operation. Real leaf indices are at most 262143 (4095
		// in a single-domain tree), so ~0U never collides with a valid index.
		static constexpr uint32_t k_no_cached_leaf_node = ~0U;

		// Feature flags for the optional release-cache members below.
		static constexpr bool k_has_release_cache = settings_t::k_free_entry_release_cache;
		static constexpr bool k_has_release_leaf_node_index = k_has_release_cache && !settings_t::k_free_entry_cache_by_pointer;

		// The target tree, or nullptr when this context holds no binding.
		joblet_tree_t<num_priorities, settings_t>* m_tree = nullptr;

		// Home subtree index that this thread adds to and drains from first.
		uint32_t m_subtree_index = 0;

		// Start position for the next removal descent, packed into per-level lanes.
		// Advances across removals to spread work across leaves and subtrees.
		// A stale value is safe because this field is only a start hint.
		uint32_t m_descent_bias = 0;

		// Start position for the next free-entry allocation, in the same lane layout as m_descent_bias.
		// A removal sets this hint to the released entry and sets m_descent_bias one past it.
		// Removal must advance past the entry it took, while allocation prefers the just-freed
		// entry because that slot is likely free and warm in cache.
		uint32_t m_allocation_hint = 0;

		// Consecutive removals from the current leaf.
		// The leaf lane of m_descent_bias only advances when the joblet lane wraps, so a leaf
		// that stays non-empty can hold a thread indefinitely. After k_max_leaf_residency
		// removals in one leaf, the tree advances the leaf lane manually to bound that stay.
		uint32_t m_descent_residency = 0;

		// Anchored leaf node for this thread's primary free-entry cache.
		// Placed before the 32-bit index so 8-byte fields pack with no alignment gap and a
		// starved context fits on one 128-byte cache line.
		joblet_leaf_t<num_priorities>* m_cached_leaf_node = nullptr;

		// Base pointer into m_joblets for m_cached_leaf_node.
		// Lets a cached add write directly without extra loads of m_joblets and m_cached_leaf_node_index.
		std::conditional_t<settings_t::k_joblet_tags, joblet_ptr_t, joblet_t*>* m_cached_leaf_joblets = nullptr;

		// Bitmask of free entries in m_cached_leaf_node owned exclusively by this thread.
		// Paired adds and removals consume and return bits here with no atomic free-mask updates.
		// Zero means the cache has no entries, while m_cached_leaf_node may still be anchored.
		uint64_t m_cached_entry_mask = 0;

		// Tree-wide index of m_cached_leaf_node, or k_no_cached_leaf_node when unanchored.
		// Because the cache only anchors a leaf in the home subtree, one compare tells a
		// removal whether an entry belongs to its primary cached leaf.
		uint32_t m_cached_leaf_node_index = k_no_cached_leaf_node;

		// Non-zero after this thread loses a reservation to another thread since its last bulk steal.
		// A lost reservation detects steal contention at zero extra cost and arms bulk steal
		// to break convoys on a victim leaf. See docs/details/bulk_steal.md.
		uint32_t m_bulk_steal_armed = 0;

		// Secondary free-entry cache for removals that land outside m_cached_leaf_node.
		// Adds never consume this cache, so it follows a drain from leaf to leaf and flushes
		// once per leaf instead of once per entry. Absent when k_free_entry_release_cache is false.
		JOBLET_NO_UNIQUE_ADDRESS joblet_impl::optional_member_t<k_has_release_cache, joblet_leaf_t<num_priorities>*, nullptr> m_release_leaf_node;
		JOBLET_NO_UNIQUE_ADDRESS joblet_impl::optional_member_t<k_has_release_cache, uint64_t, 0> m_release_entry_mask;

		// Tree-wide index of m_release_leaf_node, placed after the 8-byte fields to avoid padding.
		// Present only when k_free_entry_release_cache is true and k_free_entry_cache_by_pointer is false.
		JOBLET_NO_UNIQUE_ADDRESS joblet_impl::optional_member_t<k_has_release_leaf_node_index, uint32_t, k_no_cached_leaf_node> m_release_leaf_node_index;

		// State for k_starved_removal_period; takes no space when the setting is 0.
		// Updated on every removal on the same cache line as the rest of the context at four
		// priorities. See docs/details/starved_removal.md.
		static constexpr bool k_has_starved_removal = settings_t::k_starved_removal_period != 0;
		using starved_removal_state_t = std::conditional_t<k_has_starved_removal,
			joblet_impl::starved_removal_state_t<num_priorities, settings_t::k_starved_removal_period>,
			joblet_impl::no_starved_removal_state_t>;

		JOBLET_NO_UNIQUE_ADDRESS starved_removal_state_t m_starved_removal;

		// Caches the last root-scan subtree lane (high half) and its domain-map entry (low half).
		// Skips a domain-table lookup when the subtree lane does not change.
		// Present only in multi_domain trees. See docs/details/multi_domain_tree.md.
		static constexpr bool k_has_domains = joblet_impl::k_is_multi_domain<settings_t>;
		JOBLET_NO_UNIQUE_ADDRESS joblet_impl::optional_member_t<k_has_domains, uint32_t, ~0U> m_lane_domain_cache;

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Generation ID of m_tree, or 0 when m_tree is nullptr.
		// Detects a new tree built at the address of a destroyed tree.
		uint64_t m_tree_generation = 0;

		// True while m_tree->m_num_unflushed_contexts counts this context.
		// flush clears this flag so a flushed context can outlive its tree safely.
		bool m_is_unflushed = false;
#endif

		friend class joblet_tree_t<num_priorities, settings_t>;
	};
}

// Member functions live in joblet_thread_context.impl.h and need the full joblet_tree_t definition.
// joblet_tree.h includes this header first and includes all impl headers after joblet_tree_t.
// Include joblet_tree.h here so both headers compile in that order regardless of include order.
#include "joblet/joblet_tree.h"
