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

// Included only once from joblet_tree.h, after joblet_tree.removal.impl.h

// Drain fast paths, split drain, and bulk steal.
// See docs/details/descent_and_tail_calls.md and docs/details/bulk_steal.md.


namespace joblet
{
	// Split-drain fast path (k_split_drain == true) keeps the first-leaf drain frameless.
	// See docs/details/descent_and_tail_calls.md#drain-split.

	// Reserves one joblet from leaf_node. Returns true with the reserved bit and empty flag on
	// success, or false if the leaf empties first. See docs/details/reservation_memory_order.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE bool joblet_tree_t<num_priorities, settings_t>::try_reserve_joblet_in_leaf(thread_context_t& context, leaf_t& leaf_node, uint32_t priority, uint64_t joblet_lane_mask, uint64_t& out_joblet_bit, bool& out_leaf_is_empty)
		requires (settings_t::k_split_drain)
	{
		uint64_t leaf_pending_work_mask = leaf_node.pending_work_mask[priority].load(std::memory_order_acquire);
		while (leaf_pending_work_mask != 0) [[likely]]
		{
			const uint64_t joblet_bit_within_leaf = joblet_impl::scan_bit_from(leaf_pending_work_mask, joblet_lane_mask);

			// Clear one bit with acquire; see docs/details/reservation_memory_order.md
			const uint64_t old_leaf_pending_work_mask = leaf_node.pending_work_mask[priority].fetch_and(
				~joblet_bit_within_leaf, std::memory_order_acquire);

			if ((old_leaf_pending_work_mask & joblet_bit_within_leaf) != 0) [[likely]]
			{
				out_joblet_bit = joblet_bit_within_leaf;
				out_leaf_is_empty = old_leaf_pending_work_mask == joblet_bit_within_leaf;
				return true;
			}

			// Another thread won this bit; arm bulk steal and retry against the returned mask. See docs/details/bulk_steal.md.
			context.m_bulk_steal_armed = 1;

			leaf_pending_work_mask = old_leaf_pending_work_mask;
		}

		return false;
	}

	// Fast path of the split drain: tries only the first leaf chosen by the bias lane.
	// Force-inlined into drain_local (is_local_drain == true) and try_remove_from_subtree_at_priority
	// (is_local_drain == false). See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_first_leaf(thread_context_t& context, JOBLET_IMPL_DESCENT_TARGET_PARAMS, uint64_t subtree_pending_work_mask, bool is_local_drain)
		requires (settings_t::k_split_drain)
	{
		// Unpack target and do not load subtree early on Win64; see docs/details/descent_and_tail_calls.md
		JOBLET_IMPL_DESCENT_TARGET_UNPACK;

		JOBLET_ASSERT(subtree_pending_work_mask != 0, "subtree_pending_work_mask must not be zero");
		JOBLET_ASSERT(&JOBLET_IMPL_DESCENT_TARGET_SUBTREE == m_subtrees + subtree_index, "target subtree pointer mismatch");

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		// Compute lane masks here so misses never pay for them
		const uint64_t leaf_lane_mask = joblet_impl::lane_and_above_mask(bias_t::leaf_lane(context.m_descent_bias));
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(context.m_descent_bias));

		// Update leaf residency here in parallel with the mask loads; reset at joblet lane 0.
		// The retry path reads this count and does not add to it. See k_max_leaf_residency.
		const uint32_t leaf_residency = (bias_t::joblet_lane(context.m_descent_bias) != 0 ? context.m_descent_residency : 0) + 1;
		context.m_descent_residency = leaf_residency;

		// Precompute the OR mask for finish_removal so the bias advance needs no branch
		const uint32_t leaf_lane_step_mask = ((leaf_residency & (joblet_impl::k_max_leaf_residency - 1)) == 0)
			? (joblet_tree_t::k_num_joblets_per_leaf_node - 1) : 0;

		const uint64_t leaf_node_bit_within_subtree = joblet_impl::scan_bit_from(subtree_pending_work_mask, leaf_lane_mask);
		const uint32_t leaf_node_index = uint32_t(std::countr_zero(leaf_node_bit_within_subtree)) + (subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree);

		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

		leaf_t* leaf_node = m_leaf_nodes + leaf_node_index;

		uint64_t joblet_bit_within_leaf = 0;
		bool leaf_is_empty = false;

		if (!try_reserve_joblet_in_leaf(context, *leaf_node, priority, joblet_lane_mask, joblet_bit_within_leaf, leaf_is_empty)) [[unlikely]]
		{
			// First leaf was empty; tail-jump to retry to clear it and scan the other leaves.
			// Must stay a tail jump; see docs/details/descent_and_tail_calls.md.
			if (is_local_drain)
				return drain_local_retry(context, JOBLET_IMPL_DESCENT_TARGET_FORWARD, subtree_pending_work_mask);

			return try_remove_from_subtree_at_priority_retry(context, JOBLET_IMPL_DESCENT_TARGET_FORWARD, subtree_pending_work_mask);
		}

		const uint32_t entry_index = (leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node) + uint32_t(std::countr_zero(joblet_bit_within_leaf));

		return finish_removal(context, JOBLET_IMPL_DESCENT_TARGET_SUBTREE, priority, *leaf_node, entry_index, leaf_is_empty, leaf_lane_step_mask);
	}

	// Root-scan drain entry point; out of line so the root scan keeps its frame shape. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_subtree_at_priority(thread_context_t& context, JOBLET_IMPL_DESCENT_TARGET_PARAMS, uint64_t subtree_pending_work_mask)
		requires (settings_t::k_split_drain)
	{
		return try_remove_from_first_leaf(context, JOBLET_IMPL_DESCENT_TARGET_FORWARD, subtree_pending_work_mask, false);
	}

	// Local-path drain entry point; out of line so try_remove stays frameless. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::drain_local(thread_context_t& context, JOBLET_IMPL_DESCENT_TARGET_PARAMS, uint64_t subtree_pending_work_mask)
		requires (settings_t::k_split_drain)
	{
		return try_remove_from_first_leaf(context, JOBLET_IMPL_DESCENT_TARGET_FORWARD, subtree_pending_work_mask, true);
	}

	// Local-path slow retry: walks the other leaves and falls back to the root scan on a miss.
	// Only a first-leaf miss pays for this function's stack frame.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::drain_local_retry(thread_context_t& context, JOBLET_IMPL_DESCENT_TARGET_PARAMS, uint64_t subtree_pending_work_mask)
		requires (settings_t::k_split_drain)
	{
		joblet_handle_t local_joblet = try_remove_from_subtree_at_priority_retry(context, JOBLET_IMPL_DESCENT_TARGET_FORWARD, subtree_pending_work_mask);

		if (local_joblet != nullptr) [[likely]]
			return local_joblet;

		// Unpack after the call so only one word stays live across it; see docs/details/descent_and_tail_calls.md
		JOBLET_IMPL_DESCENT_TARGET_UNPACK;

		// Local subtree missed at this priority; fall back to lower priorities or the root scan.
		// Must stay a tail jump; see docs/details/descent_and_tail_calls.md.
		if constexpr (k_single_subtree)
		{
			return try_remove_from_priorities(context, priority + 1);
		}
		else if constexpr (k_multi_domain)
		{
			// Pass the full top mask; try_remove_from_root skips our own subtree at this priority. See docs/details/multi_domain_tree.md.
			return try_remove_from_root(context, priority, m_pending_work_mask[priority].mask.load(std::memory_order_acquire));
		}
		else
		{
			const uint64_t other_subtrees_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire) & ~(1ULL << subtree_index);

			return try_remove_from_root(context, priority, other_subtrees_pending_work_mask);
		}
	}

	// Slow retry for the split drain: clears empty leaves and scans the rest of the subtree.
	// Out of line so try_remove_from_first_leaf stays frameless. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_subtree_at_priority_retry(thread_context_t& context, JOBLET_IMPL_DESCENT_TARGET_PARAMS, uint64_t subtree_pending_work_mask)
		requires (settings_t::k_split_drain)
	{
		JOBLET_IMPL_DESCENT_TARGET_UNPACK_SUBTREE;

		JOBLET_ASSERT(subtree_pending_work_mask != 0, "subtree_pending_work_mask must not be zero");
		JOBLET_ASSERT(&subtree == m_subtrees + subtree_index, "subtree pointer mismatch");

		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		const uint64_t leaf_lane_mask = joblet_impl::lane_and_above_mask(bias_t::leaf_lane(context.m_descent_bias));
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(context.m_descent_bias));

		// Read the residency count already incremented by try_remove_from_first_leaf
		const uint32_t leaf_lane_step_mask = ((context.m_descent_residency & (joblet_impl::k_max_leaf_residency - 1)) == 0)
			? (joblet_tree_t::k_num_joblets_per_leaf_node - 1) : 0;

		uint64_t tried_leaf_node_mask = 0;

		do
		{
			const uint64_t leaf_node_bit_within_subtree = joblet_impl::scan_bit_from(subtree_pending_work_mask, leaf_lane_mask);
			const uint32_t leaf_node_index = uint32_t(std::countr_zero(leaf_node_bit_within_subtree)) + leaf_node_index_start;

			JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

			leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

			uint64_t joblet_bit_within_leaf = 0;
			bool leaf_is_empty = false;

			if (try_reserve_joblet_in_leaf(context, leaf_node, priority, joblet_lane_mask, joblet_bit_within_leaf, leaf_is_empty)) [[likely]]
			{
				const uint32_t entry_index = (leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node) + uint32_t(std::countr_zero(joblet_bit_within_leaf));

				return finish_removal(context, subtree, priority, leaf_node, entry_index, leaf_is_empty, leaf_lane_step_mask);
			}

			// Clear the stale leaf bit so future scans skip this empty leaf
			clear_work_masks(priority, subtree_index, leaf_node, leaf_node_bit_within_subtree);

			tried_leaf_node_mask |= leaf_node_bit_within_subtree;
			subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire) & ~tried_leaf_node_mask;
		} while (subtree_pending_work_mask != 0);

		return nullptr;
	}

	// Completes a successful reservation: updates bias, handles deferred clears, and caches or
	// releases the entry. Tail-jumps to finish_removal_slow when a mask clear or spill hand-off is
	// needed so the caller stays frameless. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::finish_removal(thread_context_t& context, subtree_t& subtree, uint32_t priority, leaf_t& leaf_node, uint32_t entry_index, bool leaf_is_empty, uint32_t leaf_lane_step_mask)
		requires (settings_t::k_split_drain)
	{
		JOBLET_ASSERT(entry_index < m_num_joblets, "entry_index out of range");
		JOBLET_ASSERT(&leaf_node == &m_leaf_nodes[entry_index / joblet_tree_t::k_num_joblets_per_leaf_node], "leaf_node pointer mismatch");

		bool must_clear_work_masks = leaf_is_empty;

		if constexpr (settings_t::k_defer_cached_leaf_clear)
		{
			if (leaf_is_empty) [[unlikely]]
			{
				// Defer the clear only if this leaf is our add-cache leaf AND no lower priority
				// holds work in this subtree. The next add will reuse the bit and skip parent writes.
				// Without the lower-priority check, a stale bit at this priority would divert the
				// next local removal into an empty drain instead of lower-priority local work.
				// Relaxed loads suffice for this hint.
				uint64_t lower_priority_work_mask = 0;
				for (uint32_t lower_priority = priority + 1; lower_priority < k_num_priorities; ++lower_priority)
					lower_priority_work_mask |= subtree.pending_work_mask[lower_priority].load(std::memory_order_relaxed);

				must_clear_work_masks = &leaf_node != context.m_cached_leaf_node || lower_priority_work_mask != 0;
			}
		}

		// Advance m_descent_bias past entry_index so the next removal moves on, while
		// m_allocation_hint points at entry_index so the next add reuses the freed slot.
		// When leaf_lane_step_mask is non-zero, fill the joblet lane so +1 carries to lane 0 of
		// the next leaf. See docs/details/descent_bias.md and k_max_leaf_residency.
		context.m_descent_bias = (entry_index | leaf_lane_step_mask) + 1;
		context.m_allocation_hint = entry_index;

		// Tail-jump out of line if we must clear work masks or hand the entry to a spilled joblet.
		// Must stay a tail jump; see docs/details/descent_and_tail_calls.md.
		if (must_clear_work_masks || has_spilled_work()) [[unlikely]]
		{
			const uint32_t packed_entry = (entry_index << k_finish_entry_shift) | (uint32_t(must_clear_work_masks) << k_descent_priority_bits) | priority;
			return finish_removal_slow(context, packed_entry);
		}

		joblet_handle_t joblet = m_joblets[entry_index];

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Clear debug ownership state so the caller can add this joblet again
		address_of(joblet)->m_state.store(joblet_t::k_joblet_not_added, std::memory_order_release);
#endif

		keep_released_entry(context, leaf_node, entry_index);
		return joblet;
	}

	// Stores a released entry in the release cache or add cache, or flushes the release cache to
	// re-anchor it here. Called only when no spilled joblets wait for an entry. See docs/details/free_entry_cache.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::keep_released_entry(thread_context_t& context, leaf_t& leaf_node, uint32_t entry_index)
		requires (settings_t::k_split_drain)
	{
		const uint64_t entry_bit_within_leaf = 1ULL << (entry_index % joblet_tree_t::k_num_joblets_per_leaf_node);

		if constexpr (settings_t::k_free_entry_release_cache)
		{
			// Check the release cache before the add cache: drains and steals hit it >95% of the
			// time, and stolen entries can never match the add cache. The two caches never name
			// the same leaf.
			if (&leaf_node == context.m_release_leaf_node.value)
			{
				context.m_release_entry_mask.value |= entry_bit_within_leaf;
				return;
			}

			// Add cache only names a leaf of our own subtree, so a pointer match proves ownership
			if (&leaf_node == context.m_cached_leaf_node)
			{
				context.m_cached_entry_mask |= entry_bit_within_leaf;
				return;
			}

			// Flush the old release cache in one RMW and anchor it on this leaf
			release_entry_run(context.m_release_leaf_node.value, context.m_release_entry_mask.value);

			if constexpr (!settings_t::k_free_entry_cache_by_pointer)
			{
				context.m_release_leaf_node_index.value = entry_index / joblet_tree_t::k_num_joblets_per_leaf_node;
			}

			context.m_release_leaf_node.value = &leaf_node;
			context.m_release_entry_mask.value = entry_bit_within_leaf;
		}
		else
		{
			if (&leaf_node == context.m_cached_leaf_node)
			{
				context.m_cached_entry_mask |= entry_bit_within_leaf;
				return;
			}

			release_entry_run(&leaf_node, entry_bit_within_leaf);
		}
	}

	// Out-of-line slow completion for finish_removal when a leaf must be cleared or work is spilled.
	// Packs entry_index, must_clear_work_masks, and priority into one argument for the Win64 ABI.
	// Loads the joblet pointer here and does not take it as a parameter: if a function returns a
	// parameter, the optimizer keeps it live across the call, which turns the tail jump into a call.
	// See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::finish_removal_slow(thread_context_t& context, uint32_t packed_entry)
		requires (settings_t::k_split_drain)
	{
		const uint32_t priority = packed_entry & k_descent_priority_mask;
		const bool must_clear_work_masks = (packed_entry & (1U << k_descent_priority_bits)) != 0;
		const uint32_t entry_index = packed_entry >> k_finish_entry_shift;

		const uint32_t leaf_node_index = entry_index / joblet_tree_t::k_num_joblets_per_leaf_node;
		const uint32_t subtree_index = k_single_subtree ? 0 : (leaf_node_index / joblet_tree_t::k_num_leaf_nodes_per_subtree);
		const uint64_t leaf_node_bit_within_subtree = 1ULL << (leaf_node_index % joblet_tree_t::k_num_leaf_nodes_per_subtree);

		leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

		JOBLET_ASSERT(entry_index < m_num_joblets, "entry_index out of range");

		// Read the joblet before try_give_entry_to_spilled_joblet or release_entry_run can overwrite the slot
		joblet_handle_t joblet = m_joblets[entry_index];

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Clear debug ownership state so the caller can add this joblet again
		address_of(joblet)->m_state.store(joblet_t::k_joblet_not_added, std::memory_order_release);
#endif

		if (must_clear_work_masks)
		{
			clear_work_masks(priority, subtree_index, leaf_node, leaf_node_bit_within_subtree);
		}

		// Hand the freed slot directly to a spilled joblet before we release it to the free masks,
		// so a concurrent add cannot take the slot first. Bypass caches while work is spilled.
		if (has_spilled_work()) [[unlikely]]
		{
			if (!try_give_entry_to_spilled_joblet(subtree_index, entry_index))
			{
				release_entry_run(&leaf_node, 1ULL << (entry_index % joblet_tree_t::k_num_joblets_per_leaf_node));
			}
		}
		else
		{
			keep_released_entry(context, leaf_node, entry_index);
		}

		return joblet;
	}
	// Unsplit local drain wrapper; out of line so try_remove stays frameless. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::drain_local_unsplit(thread_context_t& context, JOBLET_IMPL_DESCENT_TARGET_PARAMS, uint64_t subtree_pending_work_mask)
		requires (!settings_t::k_split_drain)
	{
		joblet_handle_t local_joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_FORWARD, subtree_pending_work_mask);

		if (local_joblet != nullptr) [[likely]]
			return local_joblet;

		// Unpack after the drain call so only one word stays live across it; see docs/details/descent_and_tail_calls.md
		JOBLET_IMPL_DESCENT_TARGET_UNPACK;

		// Must stay a tail jump; see docs/details/descent_and_tail_calls.md
		if constexpr (k_single_subtree)
		{
			return try_remove_from_priorities(context, priority + 1);
		}
		else if constexpr (k_multi_domain)
		{
			return try_remove_from_root(context, priority, m_pending_work_mask[priority].mask.load(std::memory_order_acquire));
		}
		else
		{
			const uint64_t other_subtrees_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire) & ~(1ULL << subtree_index);

			return try_remove_from_root(context, priority, other_subtrees_pending_work_mask);
		}
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_subtree_at_priority_unsplit(thread_context_t& context, JOBLET_IMPL_DESCENT_TARGET_PARAMS, uint64_t subtree_pending_work_mask)
		requires (!settings_t::k_split_drain)
	{
		JOBLET_IMPL_DESCENT_TARGET_UNPACK_SUBTREE;

		JOBLET_ASSERT(subtree_pending_work_mask != 0, "subtree_pending_work_mask must not be zero");
		JOBLET_ASSERT(&subtree == m_subtrees + subtree_index, "subtree pointer mismatch");

		const uint32_t joblet_index_start = subtree_index * joblet_tree_t::k_num_joblets_per_subtree;
		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		// Compute lane masks once outside the leaf loop
		const uint64_t leaf_lane_mask = joblet_impl::lane_and_above_mask(bias_t::leaf_lane(context.m_descent_bias));
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(context.m_descent_bias));

		// Update leaf residency in parallel with the mask loads; reset at joblet lane 0.
		// See k_max_leaf_residency.
		const uint32_t leaf_residency = (bias_t::joblet_lane(context.m_descent_bias) != 0 ? context.m_descent_residency : 0) + 1;
		context.m_descent_residency = leaf_residency;

		// Precompute the OR mask for the bias advance below so it needs no branch
		const uint32_t leaf_lane_step_mask = ((leaf_residency & (joblet_impl::k_max_leaf_residency - 1)) == 0)
			? (joblet_tree_t::k_num_joblets_per_leaf_node - 1) : 0;

		leaf_t* leaf_node = nullptr;
		int32_t reserved_joblet_index = -1;
		bool leaf_is_empty = false;
		uint64_t leaf_node_bit_within_subtree = 0;

		uint64_t tried_leaf_node_mask = 0;

		do
		{
			leaf_node_bit_within_subtree = joblet_impl::scan_bit_from(subtree_pending_work_mask, leaf_lane_mask);
			const uint32_t leaf_node_index_within_subtree = std::countr_zero(leaf_node_bit_within_subtree);
			const uint32_t leaf_node_index = leaf_node_index_within_subtree + leaf_node_index_start;

			JOBLET_ASSERT(leaf_node_index_within_subtree < joblet_tree_t::k_num_leaf_nodes_per_subtree, "leaf_node_index_within_subtree out of range");
			JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

			leaf_node = m_leaf_nodes + leaf_node_index;

			uint64_t leaf_pending_work_mask = leaf_node->pending_work_mask[priority].load(std::memory_order_acquire);
			while (leaf_pending_work_mask != 0) [[likely]]
			{
				const uint64_t joblet_bit_within_leaf = joblet_impl::scan_bit_from(leaf_pending_work_mask, joblet_lane_mask);
				const uint32_t joblet_index_within_leaf = std::countr_zero(joblet_bit_within_leaf);
				const uint32_t joblet_index_within_subtree_start = leaf_node_index_within_subtree * joblet_tree_t::k_num_joblets_per_leaf_node;
				const uint32_t joblet_index_within_subtree = joblet_index_within_leaf + joblet_index_within_subtree_start;
				const uint32_t joblet_index = joblet_index_within_subtree + joblet_index_start;

				JOBLET_ASSERT(joblet_index_within_leaf < joblet_tree_t::k_num_joblets_per_leaf_node, "joblet_index_within_leaf out of range");
				JOBLET_ASSERT(joblet_index_within_subtree < joblet_tree_t::k_num_joblets_per_subtree, "joblet_index_within_subtree out of range");
				JOBLET_ASSERT(joblet_index < m_num_joblets, "joblet_index out of range");

				// Clear one bit with acquire; see docs/details/reservation_memory_order.md
				const uint64_t old_leaf_pending_work_mask = leaf_node->pending_work_mask[priority].fetch_and(
					~joblet_bit_within_leaf, std::memory_order_acquire);

				if ((old_leaf_pending_work_mask & joblet_bit_within_leaf) != 0) [[likely]]
				{
					leaf_is_empty = old_leaf_pending_work_mask == joblet_bit_within_leaf;
					reserved_joblet_index = int32_t(joblet_index);
					break;
				}

				// Another thread won this bit; arm bulk steal and retry against the returned mask. See docs/details/bulk_steal.md.
				context.m_bulk_steal_armed = 1;

				leaf_pending_work_mask = old_leaf_pending_work_mask;
			}

			if (reserved_joblet_index >= 0) [[likely]]
				break;

			// Clear the stale leaf bit so future scans skip this empty leaf
			clear_work_masks(priority, subtree_index, *leaf_node, leaf_node_bit_within_subtree);

			tried_leaf_node_mask |= leaf_node_bit_within_subtree;
			subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire) & ~tried_leaf_node_mask;
		} while (subtree_pending_work_mask != 0);

		if (reserved_joblet_index < 0) [[unlikely]]
			return nullptr;

		if (leaf_is_empty) [[unlikely]]
		{
			bool must_clear_work_masks = true;

			if constexpr (settings_t::k_defer_cached_leaf_clear)
			{
				// Defer the clear only when this is our add-cache leaf and no lower priority holds
				// local work; see finish_removal.
				uint64_t lower_priority_work_mask = 0;
				for (uint32_t lower_priority = priority + 1; lower_priority < k_num_priorities; ++lower_priority)
					lower_priority_work_mask |= subtree.pending_work_mask[lower_priority].load(std::memory_order_relaxed);

				must_clear_work_masks = leaf_node != context.m_cached_leaf_node || lower_priority_work_mask != 0;
			}

			if (must_clear_work_masks)
			{
				clear_work_masks(priority, subtree_index, *leaf_node, leaf_node_bit_within_subtree);
			}
		}

		const uint32_t entry_index = uint32_t(reserved_joblet_index);

		joblet_handle_t joblet = m_joblets[entry_index];

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Clear debug ownership state so the caller can add this joblet again
		address_of(joblet)->m_state.store(joblet_t::k_joblet_not_added, std::memory_order_release);
#endif

		// Advance m_descent_bias past entry_index and point m_allocation_hint at the freed slot.
		// See docs/details/descent_bias.md and k_max_leaf_residency.
		context.m_descent_bias = (entry_index | leaf_lane_step_mask) + 1;
		context.m_allocation_hint = entry_index;

		// Hand the freed slot directly to a spilled joblet before we release it to the free masks
		if (has_spilled_work()) [[unlikely]]
		{
			if (try_give_entry_to_spilled_joblet(subtree_index, entry_index))
				return joblet;
		}
		else
		{
			// Cache the released entry and skip the free mask write; see keep_released_entry and docs/details/free_entry_cache.md
			const uint64_t entry_bit_within_leaf = 1ULL << (entry_index % joblet_tree_t::k_num_joblets_per_leaf_node);

			if constexpr (settings_t::k_free_entry_release_cache)
			{
				if (leaf_node == context.m_release_leaf_node.value)
				{
					context.m_release_entry_mask.value |= entry_bit_within_leaf;
					return joblet;
				}

				if (leaf_node == context.m_cached_leaf_node)
				{
					context.m_cached_entry_mask |= entry_bit_within_leaf;
					return joblet;
				}

				release_entry_run(context.m_release_leaf_node.value, context.m_release_entry_mask.value);

				if constexpr (!settings_t::k_free_entry_cache_by_pointer)
				{
					context.m_release_leaf_node_index.value = entry_index / joblet_tree_t::k_num_joblets_per_leaf_node;
				}

				context.m_release_leaf_node.value = leaf_node;
				context.m_release_entry_mask.value = entry_bit_within_leaf;
				return joblet;
			}
			else
			{
				if (leaf_node == context.m_cached_leaf_node)
				{
					context.m_cached_entry_mask |= entry_bit_within_leaf;
					return joblet;
				}
			}
		}

		// Release the entry to the leaf free mask; another thread can claim it immediately
		{
			// Rebuild the bit from entry_index to lower register pressure
			const uint64_t joblet_bit_within_leaf = 1ULL << (entry_index % joblet_tree_t::k_num_joblets_per_leaf_node);

			// Release pairs with the next allocation's acquire and with a concurrent clear's re-check.
			// We own this entry, so its free bit is clear; see docs/details/descent_and_tail_calls.md.
			const uint64_t old_free_joblet_mask = joblet_impl::fetch_set_owned_bits(leaf_node->free_joblet_mask, joblet_bit_within_leaf, std::memory_order_release);

			// Publish the leaf bit when the leaf transitions from full to non-full (unconditional
			// write to avoid the store-buffer race in docs/details/work_mask_invariant.md)
			if (old_free_joblet_mask == 0) [[unlikely]]
			{
				publish_free_leaf(subtree, subtree_index, leaf_node_bit_within_subtree);
			}
		}

		return joblet;
	}

	// Steals up to k_bulk_steal_max_joblets from one leaf of victim_subtree_index at priority,
	// returns one joblet, and seats the rest in our own subtree. Returns nullptr if the leaf has
	// too few joblets or another thread took them first. Out of line so the root scan keeps its
	// register shape. See docs/details/bulk_steal.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_bulk_steal_from_subtree(thread_context_t& context, uint32_t victim_subtree_index, uint32_t priority, uint64_t subtree_pending_work_mask)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		JOBLET_ASSERT(priority < k_num_priorities, "priority out of range");
		JOBLET_ASSERT(subtree_pending_work_mask != 0, "subtree_pending_work_mask must not be zero");
		JOBLET_ASSERT(victim_subtree_index < m_num_subtrees, "victim_subtree_index out of range");
		JOBLET_ASSERT(victim_subtree_index != context.m_subtree_index, "a bulk steal moves a run between two subtrees");

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		// Pick the same leaf that the ordinary drain would scan
		const uint64_t leaf_lane_mask = joblet_impl::lane_and_above_mask(bias_t::leaf_lane(context.m_descent_bias));
		const uint64_t leaf_node_bit_within_subtree = joblet_impl::scan_bit_from(subtree_pending_work_mask, leaf_lane_mask);
		const uint32_t leaf_node_index_within_subtree = uint32_t(std::countr_zero(leaf_node_bit_within_subtree));
		const uint32_t leaf_node_index = leaf_node_index_within_subtree + (victim_subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree);

		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

		leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

		const uint64_t leaf_pending_work_mask = leaf_node.pending_work_mask[priority].load(std::memory_order_acquire);

		if (!joblet_impl::has_at_least_bits(leaf_pending_work_mask, joblet_impl::k_bulk_steal_min_joblets))
			return nullptr;	// Too few joblets to amortize migration; let the ordinary drain handle it

		// Cap the take at k_bulk_steal_max_joblets for fairness; see docs/details/bulk_steal.md
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(context.m_descent_bias));
		const uint64_t wanted_mask = joblet_impl::scan_bits_from(leaf_pending_work_mask, joblet_lane_mask, joblet_impl::k_bulk_steal_max_joblets);

		// Reserve the run with acquire; see docs/details/reservation_memory_order.md
		const uint64_t old_leaf_pending_work_mask = leaf_node.pending_work_mask[priority].fetch_and(~wanted_mask, std::memory_order_acquire);
		const uint64_t stolen_mask = old_leaf_pending_work_mask & wanted_mask;

		if (stolen_mask == 0) [[unlikely]]
			return nullptr;	// Another thread took the run first

		if ((old_leaf_pending_work_mask & ~wanted_mask) == 0) [[unlikely]]
		{
			clear_work_masks(priority, victim_subtree_index, leaf_node, leaf_node_bit_within_subtree);
		}

		const uint32_t joblet_index_start = leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node;

		// Return the first stolen joblet at or above our lane and migrate the rest
		const uint64_t returned_bit = joblet_impl::scan_bit_from(stolen_mask, joblet_lane_mask);
		const uint64_t migrated_mask = stolen_mask & ~returned_bit;
		const uint32_t entry_index = joblet_index_start + uint32_t(std::countr_zero(returned_bit));

		joblet_handle_t joblet = m_joblets[entry_index];

		// Copy handles out of the victim leaf before we release any victim entries
		joblet_handle_t migrated_joblets[joblet_tree_t::k_num_joblets_per_leaf_node];
		uint32_t num_migrated = 0;

		for (uint64_t remaining_mask = migrated_mask; remaining_mask != 0; remaining_mask &= remaining_mask - 1)
		{
			migrated_joblets[num_migrated] = m_joblets[joblet_index_start + uint32_t(std::countr_zero(remaining_mask))];
			++num_migrated;
		}

		// See docs/details/template_parameters.md for the cast
		const uint32_t num_seated = seat_stolen_joblets(context, migrated_joblets, num_migrated, uint8_t(priority));

		uint64_t released_mask = stolen_mask;

		if (num_seated != num_migrated) [[unlikely]]
		{
			// Our subtree filled up; republish the leftover joblets in their original victim entries
			// and exclude those entries from the release below.
			uint64_t leftover_mask = migrated_mask;

			for (uint32_t index = 0; index < num_seated; ++index)
				leftover_mask &= leftover_mask - 1;

			// See docs/details/template_parameters.md for the cast
			publish_work_masks(leaf_node, leaf_node_index, leftover_mask, uint8_t(priority));

			released_mask &= ~leftover_mask;
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Clear debug ownership only on the returned joblet; migrated joblets stay owned by the tree
		address_of(joblet)->m_state.store(joblet_t::k_joblet_not_added, std::memory_order_release);
#endif

		// Release all vacated victim entries in one RMW and leave both entry caches alone
		release_entry_run(&leaf_node, released_mask);

		// Disarm after one migration; future contention will re-arm it
		context.m_bulk_steal_armed = 0;

		// Advance bias past the returned entry; see docs/details/descent_bias.md
		context.m_descent_bias = entry_index + 1;
		context.m_allocation_hint = entry_index;

		return joblet;
	}

	// Seats stolen joblets into free entries of our own subtree and publishes them.
	// Returns the count seated. Does not borrow, evict, or spill because unseated joblets still
	// hold their original victim entries.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::seat_stolen_joblets(const thread_context_t& context, const joblet_handle_t* joblets, uint32_t count, uint32_t priority)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		if (count == 0) [[unlikely]]
			return 0;

		const uint32_t subtree_index = context.m_subtree_index;

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		// Try the allocation-hint leaf first
		const uint32_t leaf_lane = bias_t::leaf_lane(context.m_allocation_hint);
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(context.m_allocation_hint));
		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;
		const uint32_t hint_leaf_node_index = leaf_node_index_start + leaf_lane;

		JOBLET_ASSERT(leaf_lane < joblet_tree_t::k_num_leaf_nodes_per_subtree, "leaf_lane out of range");
		JOBLET_ASSERT(hint_leaf_node_index < m_num_leaf_nodes, "hint_leaf_node_index out of range");

		uint32_t num_seated = 0;

		const uint64_t hint_reserved_mask = try_reserve_free_entries(m_leaf_nodes[hint_leaf_node_index], joblet_lane_mask, count);

		if (hint_reserved_mask != 0) [[likely]]
		{
			publish_entries(hint_leaf_node_index, hint_reserved_mask, joblets, priority);

			num_seated = uint32_t(std::popcount(hint_reserved_mask));

			if (num_seated == count) [[likely]]
				return num_seated;

			joblets += num_seated;
			count -= num_seated;
		}

		// The hint leaf could not fit the whole run, so clear its free-leaf bit before we scan others
		const uint64_t hint_leaf_node_bit_within_subtree = 1ULL << leaf_lane;

		clear_free_leaf_mask(m_subtrees[subtree_index], m_leaf_nodes[hint_leaf_node_index], hint_leaf_node_bit_within_subtree);

		uint64_t tried_leaf_node_mask = hint_leaf_node_bit_within_subtree;

		// Seat the rest of the joblets across other leaves in our subtree
		while (count != 0)
		{
			uint32_t leaf_node_index;
			const uint64_t reserved_mask = try_reserve_free_entries_by_scan(subtree_index, leaf_lane,
				joblet_lane_mask, count, tried_leaf_node_mask, leaf_node_index);

			if (reserved_mask == 0)
				break;	// Subtree is full; caller republishes leftovers in the victim leaf

			publish_entries(leaf_node_index, reserved_mask, joblets, priority);

			const uint32_t num_added = uint32_t(std::popcount(reserved_mask));

			joblets += num_added;
			count -= num_added;
			num_seated += num_added;
		}

		return num_seated;
	}
}
