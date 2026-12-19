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

// Included only once from joblet_tree.h, after the tree class is complete

#include "joblet/impl/joblet_bias.h"
#include "joblet/impl/joblet_error.h"

#include <atomic>
#include <cstdint>

namespace joblet
{
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_thread_context_t<num_priorities, settings_t>::joblet_thread_context_t(joblet_tree_t<num_priorities, settings_t>& tree)
	{
		initialize(tree);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_thread_context_t<num_priorities, settings_t>::joblet_thread_context_t(joblet_tree_t<num_priorities, settings_t>& tree, uint32_t subtree_index)
	{
		initialize(tree, subtree_index);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_thread_context_t<num_priorities, settings_t>::~joblet_thread_context_t()
	{
		// Return any cached free entries to the tree. A flushed context does not touch the tree here,
		// so it can safely outlive the tree.
		flush();
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_thread_context_t<num_priorities, settings_t>::flush()
	{
		// An unbound context holds no cached entries
		if (m_tree == nullptr)
			return;

		// Skip tree access when no entries are cached so a flushed context can outlive its tree.
		// The cached leaf pointers stay as they are, which matches an empty cache.
		// See docs/details/free_entry_cache.md.
		uint64_t held_entry_mask = m_cached_entry_mask;
		if constexpr (k_has_release_cache)
			held_entry_mask |= m_release_entry_mask.value;

		if (held_entry_mask != 0)
		{
#if defined(JOBLET_HAS_ASSERT_CHECKS)
			JOBLET_ASSERT(m_tree->m_generation == m_tree_generation, "the tree this context was bound to has been destroyed");
			JOBLET_ASSERT(m_is_unflushed, "a flushed context cannot hold cached free entries");
#endif
			m_tree->flush_free_entry_cache(*this);
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		if (m_is_unflushed)
		{
			JOBLET_ASSERT(m_tree->m_generation == m_tree_generation, "the tree this context was bound to has been destroyed");
			m_tree->m_num_unflushed_contexts.fetch_sub(1, std::memory_order_relaxed);
			m_is_unflushed = false;
		}
#endif
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE bool joblet_thread_context_t<num_priorities, settings_t>::initialize(joblet_tree_t<num_priorities, settings_t>& tree)
	{
		// Advance the tree counter only for a valid tree so a failed registration does not create
		// a gap in deterministic round-robin placement. The counter value wraps onto a subtree in
		// the overload below, and the quotient separates threads that share a subtree.
		const uint32_t thread_index = tree.is_valid() ? tree.m_num_registered_threads.fetch_add(1, std::memory_order_relaxed) : 0;

		return initialize(tree, thread_index);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE bool joblet_thread_context_t<num_priorities, settings_t>::initialize(joblet_tree_t<num_priorities, settings_t>& tree, uint32_t subtree_index)
	{
		// Flush before m_tree is cleared while the old tree pointer is still available.
		// A context with no cached entries does not touch the old tree.
		flush();

		// Reset all context state first so a failed call leaves this context invalid
		m_tree = nullptr;
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		m_tree_generation = 0;
#endif
		m_subtree_index = 0;
		m_descent_bias = 0;
		m_descent_residency = 0;
		m_bulk_steal_armed = 0;
		m_cached_leaf_node_index = k_no_cached_leaf_node;
		m_cached_leaf_node = nullptr;
		m_cached_leaf_joblets = nullptr;
		m_cached_entry_mask = 0;
		if constexpr (k_has_release_cache)
		{
			if constexpr (k_has_release_leaf_node_index)
				m_release_leaf_node_index.value = k_no_cached_leaf_node;

			m_release_leaf_node.value = nullptr;
			m_release_entry_mask.value = 0;
		}
		// A new tree may map the lane to another domain
		if constexpr (k_has_domains)
			m_lane_domain_cache.value = ~0U;

		// Preserve the caller's starved removal period across re-initialization; reset runtime state.
		// The per-priority cursors are seeded below once m_descent_bias is computed.
		if constexpr (k_has_starved_removal)
		{
			m_starved_removal.countdown = m_starved_removal.period != 0 ? m_starved_removal.period : ~0U;
			m_starved_removal.next_priority = 0;
			m_starved_removal.spilled_first_mask = 0;

			for (uint32_t priority = 0; priority < num_priorities; ++priority)
			{
				m_starved_removal.descent_bias[priority] = 0;
				m_starved_removal.descent_residency[priority] = 0;
			}
		}

		// Refuse a tree with no subtrees
		if (!tree.is_valid()) [[unlikely]]
			return false;

		// Wrap indices past the last subtree so both explicit indices and the thread counter work uniformly
		const uint32_t owned_subtree_index = subtree_index % tree.m_num_subtrees;

		// Seed the bias to spread threads across different initial lanes.
		// The subtree lane steers steals, so set it to the owned subtree.
		// The quotient separates threads that share a subtree into different leaf and joblet lanes.
		// Two contexts bound to the same explicit subtree index start at the same lane by design.
		using bias_t = joblet_impl::bias_layout_t<settings_t::k_num_leaf_nodes_per_subtree, settings_t::k_num_joblets_per_leaf_node,
			joblet_tree_t<num_priorities, settings_t>::k_max_subtrees>;

		const uint32_t alias_index = subtree_index / tree.m_num_subtrees;

		m_subtree_index = owned_subtree_index;
		m_descent_bias = bias_t::make_bias(owned_subtree_index, alias_index);

		// Start m_allocation_hint at the same slot as m_descent_bias.
		// After the first removal, m_allocation_hint points to the freed slot while m_descent_bias
		// advances by one past it.
		m_allocation_hint = m_descent_bias;

		// Seed each starved cursor to the same initial bias
		if constexpr (k_has_starved_removal)
		{
			for (uint32_t priority = 0; priority < num_priorities; ++priority)
				m_starved_removal.descent_bias[priority] = m_descent_bias;
		}

		// Point the add cache at the initial hint leaf, with an empty mask until the first add refills it.
		// Leave the release cache unanchored because the first removal can land in any leaf.
		m_cached_leaf_node_index = (owned_subtree_index * joblet_tree_t<num_priorities, settings_t>::k_num_leaf_nodes_per_subtree)
			+ bias_t::leaf_lane(m_allocation_hint);

		// Publish m_tree last so hot paths see a valid pointer only after all fields are ready
		m_tree = &tree;
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		m_tree_generation = tree.m_generation;
		tree.m_num_unflushed_contexts.fetch_add(1, std::memory_order_relaxed);
		m_is_unflushed = true;
#endif

		return true;
	}
}
