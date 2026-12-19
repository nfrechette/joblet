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

// Included only once from joblet_tree.h, after joblet_tree.starved_removal.impl.h

namespace joblet
{
	// Restricted try_remove limited to priority_mask and steal_mask. See docs/details/masked_removal.md.
	template<uint32_t num_priorities, class settings_t>
	inline joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask)
	{
		if constexpr (settings_t::k_validate_context)
		{
			if (context.m_tree != this) [[unlikely]]
				return joblet_impl::invalid_context_trap<joblet_handle_t, settings_t>();	// Jump, see docs/details/descent_and_tail_calls.md
		}
		else
		{
			JOBLET_ASSERT(context.m_tree == this, "the context is not bound to this tree");
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		JOBLET_ASSERT(context.m_tree_generation == m_generation, "the context was bound to a destroyed tree");

		if (!context.m_is_unflushed)
		{
			m_num_unflushed_contexts.fetch_add(1, std::memory_order_relaxed);
			context.m_is_unflushed = true;
		}
#endif

		// Periodically serve a starved priority within priority_mask and steal_mask; see docs/details/starved_removal.md
		if constexpr (settings_t::k_starved_removal_period != 0)
		{
			if (--context.m_starved_removal.countdown == 0) [[unlikely]]
				return try_remove_starved_masked(context, priority_mask & k_all_priorities_mask, steal_mask);
		}

		return try_remove_masked(context, priority_mask, steal_mask);
	}

	// Final masked check before parking: retries up to popcount(priority_mask) + 1 times so stale
	// local subtree bits clear and the final attempt reaches the root scan and spill lists.
	// See docs/details/miss_and_parking_guarantee.md.
	template<uint32_t num_priorities, class settings_t>
	inline joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_final(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask)
	{
		const uint32_t masked_priorities = priority_mask & k_all_priorities_mask;
		const uint32_t max_attempts = uint32_t(std::popcount(masked_priorities)) + 1;

		for (uint32_t attempt = 0; attempt < max_attempts; ++attempt)
		{
			if (joblet_handle_t joblet = try_remove(context, priority_mask, steal_mask))
				return joblet;
		}

		return joblet_handle_t(nullptr);
	}

	// One unrolled step of the frameless masked search. Instantiated per priority so every
	// compiler (MSVC too) emits constant offsets and tail jumps. See docs/details/masked_removal.md.
	template<uint32_t num_priorities, class settings_t>
	template<uint32_t priority>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked_step(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index, uint32_t priority_mask, uint64_t steal_mask)
	{
		if ((priority_mask & (1U << priority)) != 0)
		{
			// Check our own subtree first; tail-jump to the drain on a hit (see docs/details/descent_and_tail_calls.md)
			const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

			if (subtree_pending_work_mask != 0) [[unlikely]]
			{
				if constexpr (settings_t::k_split_drain)
					return try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);
				else
					return try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);
			}

			// Test the root mask before we apply steal_mask so empty misses pay only one check
			if constexpr (!k_single_subtree)
			{
				const uint64_t tree_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire);

				if (tree_pending_work_mask != 0) [[unlikely]]
				{
					if constexpr (k_multi_domain)
					{
						// Include our own domain so the walk can inspect sibling subtrees and clear stale bits. See docs/details/multi_domain_tree.md.
						if ((tree_pending_work_mask & (steal_mask | (1ULL << domain_of(subtree_index)))) != 0)
							return try_remove_masked_from(context, priority_mask, priority, steal_mask);

						return try_remove_masked_held(context, (priority_mask & k_all_priorities_mask) | (priority << joblet_impl::k_masked_priority_shift), steal_mask);
					}
					else
					{
						// Include our own subtree bit so the walk clears a stale root bit if needed.
						// Compute here so local hits and empty misses skip the shift and OR.
						const uint64_t effective_steal_mask = steal_mask | (1ULL << subtree_index);

						if ((tree_pending_work_mask & effective_steal_mask) != 0)
							return try_remove_masked_from(context, priority_mask, priority, effective_steal_mask);

						// Work exists only outside steal_mask; tail-jump to the held test
						return try_remove_masked_held(context, (priority_mask & k_all_priorities_mask) | (priority << joblet_impl::k_masked_priority_shift), effective_steal_mask);
					}
				}
			}
		}

		if constexpr (priority + 1 < k_num_priorities)
		{
			return try_remove_masked_step<priority + 1>(context, subtree, subtree_index, priority_mask, steal_mask);
		}
		else
		{
			// No resident work found; jump to the spill pass if spilled work exists
			if (has_spilled_work()) [[unlikely]]
				return try_remove_masked_from(context, priority_mask, k_num_priorities, steal_mask);

			return nullptr;
		}
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask)
	{
		const uint32_t subtree_index = subtree_index_of(context);

		JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");

		subtree_t& subtree = get_subtree(subtree_index);

		return try_remove_masked_step<0>(context, subtree, subtree_index, priority_mask, steal_mask);
	}

	// Packs priority_mask (low 16 bits) and the resume priority (high 16 bits) and tail-jumps to
	// try_remove_masked_slow (or try_remove_masked_spilled for single_subtree). See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked_from(thread_context_t& context, uint32_t priority_mask, uint32_t priority, uint64_t steal_mask)
	{
		if constexpr (k_single_subtree)
		{
			(void)priority;
			(void)steal_mask;
			return try_remove_masked_spilled(context, priority_mask & k_all_priorities_mask);
		}
		else
		{
			return try_remove_masked_slow(context, (priority_mask & k_all_priorities_mask) | (priority << joblet_impl::k_masked_priority_shift), steal_mask);
		}
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	// One unrolled step of the walk's next-priority search. Records the highest priority with work
	// outside steal_mask in outside_priority.
	template<uint32_t num_priorities, class settings_t>
	template<uint32_t priority>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::find_next_masked_priority(
		subtree_t& subtree, uint32_t subtree_index, uint64_t subtree_index_mask,
		uint32_t remaining_priority_mask, uint64_t other_subtree_mask, uint64_t outside_subtree_mask,
		uint32_t& outside_priority, uint64_t& subtree_pending_work_mask, uint64_t& other_subtrees_pending_work_mask)
	{
		if ((remaining_priority_mask & (1U << priority)) != 0)
		{
			subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

			if (subtree_pending_work_mask != 0) [[unlikely]]
				return priority;

			uint64_t tree_pending_work_mask;

			if constexpr (k_multi_domain)
				tree_pending_work_mask = load_other_domains_mask(priority, subtree_index, subtree);
			else
				tree_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire);

			if (tree_pending_work_mask != 0) [[unlikely]]
			{
				if constexpr (!k_multi_domain)
				{
					if ((tree_pending_work_mask & subtree_index_mask) != 0) [[unlikely]]
						clear_set_root_work_mask(priority, subtree_index, subtree);
				}

				other_subtrees_pending_work_mask = tree_pending_work_mask & other_subtree_mask;

				if (other_subtrees_pending_work_mask != 0) [[unlikely]]
					return priority;

				// Track the highest priority that holds work only outside steal_mask
				if (outside_priority == k_num_priorities && (tree_pending_work_mask & outside_subtree_mask) != 0)
					outside_priority = priority;
			}
		}

		if constexpr (priority + 1 < k_num_priorities)
			return find_next_masked_priority<priority + 1>(subtree, subtree_index, subtree_index_mask, remaining_priority_mask, other_subtree_mask, outside_subtree_mask, outside_priority, subtree_pending_work_mask, other_subtrees_pending_work_mask);
		else
			return k_num_priorities;
	}

	// Out-of-line slow walk for masked try_remove. Resumes at the priority packed in the upper 16
	// bits of packed_priority_mask (k_num_priorities jumps straight to spill lists).
	// Before it takes work below outside_priority, it tries try_remove_masked_outside first. See docs/details/masked_removal.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked_slow(thread_context_t& context, uint32_t packed_priority_mask, uint64_t steal_mask)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		const uint32_t priority_mask = packed_priority_mask & k_all_priorities_mask;
		const uint32_t subtree_index = context.m_subtree_index;

		JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");

		// Cache m_subtrees locally across drain calls
		subtree_t* subtrees = m_subtrees;
		subtree_t& subtree = subtrees[subtree_index];

		// Avoid a >63-bit shift in multi_domain; all uses sit under !k_multi_domain
		const uint64_t subtree_index_mask = k_multi_domain ? 0ULL : (1ULL << subtree_index);

		const uint64_t other_subtree_mask = k_multi_domain ? steal_mask : (steal_mask & ~subtree_index_mask);
		const uint64_t outside_subtree_mask = k_multi_domain ? ~steal_mask : ~(steal_mask | subtree_index_mask);

		// Highest priority in priority_mask with work only outside steal_mask
		uint32_t outside_priority = k_num_priorities;

		uint32_t priority = packed_priority_mask >> joblet_impl::k_masked_priority_shift;

		uint32_t remaining_priority_mask = 0;

		uint64_t subtree_pending_work_mask = 0;
		uint64_t other_subtrees_pending_work_mask = 0;

		// Reload masks at the resume priority because they may have changed since the leaf search
		if (priority < k_num_priorities)
		{
			JOBLET_ASSERT((priority_mask & (1U << priority)) != 0, "priority is not set in priority_mask");

			remaining_priority_mask = priority_mask & ~((2U << priority) - 1);

			subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

			if (subtree_pending_work_mask == 0)
			{
				uint64_t tree_pending_work_mask;

				if constexpr (k_multi_domain)
				{
					tree_pending_work_mask = load_other_domains_mask(priority, subtree_index, subtree);
				}
				else
				{
					tree_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire);

					// Clear a stale root bit for our empty subtree
					if ((tree_pending_work_mask & subtree_index_mask) != 0) [[unlikely]]
						clear_set_root_work_mask(priority, subtree_index, subtree);
				}

				other_subtrees_pending_work_mask = tree_pending_work_mask & other_subtree_mask;

				if (other_subtrees_pending_work_mask == 0 && (tree_pending_work_mask & outside_subtree_mask) != 0)
					outside_priority = priority;
			}
		}

		while (priority < k_num_priorities)
		{
			// Drain higher-priority work outside steal_mask before we take lower-priority work
			if (outside_priority < priority) [[unlikely]]
			{
				if (joblet_handle_t joblet = try_remove_masked_outside(context, outside_priority))
					return joblet;

				outside_priority = k_num_priorities;
			}

			if (subtree_pending_work_mask != 0)
			{
				joblet_handle_t local_joblet;

				if constexpr (settings_t::k_split_drain)
					local_joblet = try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);
				else
					local_joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);

				if (local_joblet != nullptr)
					return local_joblet;

				// Local drain missed; reload remote subtrees in steal_mask at this priority
				if constexpr (k_multi_domain)
					other_subtrees_pending_work_mask = load_other_domains_mask(priority, subtree_index, subtree) & other_subtree_mask;
				else
					other_subtrees_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire) & other_subtree_mask;
			}

			if (other_subtrees_pending_work_mask != 0)
			{
				if constexpr (k_multi_domain)
				{
					uint32_t lane_domain_index;
					uint32_t lane_local_index;
					decode_bias_lanes(context.m_descent_bias, lane_domain_index, lane_local_index);

					if (joblet_handle_t joblet = try_remove_from_domains_at_priority(context, priority, other_subtrees_pending_work_mask, lane_domain_index, lane_local_index, subtree_index))
						return joblet;
				}
				else
				{
					using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

					const uint64_t subtree_lane_mask = joblet_impl::lane_and_above_mask(bias_t::subtree_lane(context.m_descent_bias));

					if (joblet_handle_t joblet = try_remove_from_root_at_priority(context, subtrees, priority, other_subtrees_pending_work_mask, subtree_lane_mask))
						return joblet;
				}
			}

			// Advance to the next priority in remaining_priority_mask via an unrolled search
			subtree_pending_work_mask = 0;
			other_subtrees_pending_work_mask = 0;

			// Bit 0 is already cleared in remaining_priority_mask because priority 0 was tested first
			if constexpr (k_num_priorities > 1)
				priority = find_next_masked_priority<1>(subtree, subtree_index, subtree_index_mask, remaining_priority_mask, other_subtree_mask, outside_subtree_mask, outside_priority, subtree_pending_work_mask, other_subtrees_pending_work_mask);
			else
				priority = k_num_priorities;

			remaining_priority_mask &= ~((2U << priority) - 1);
		}

		// Check spill lists for priorities in priority_mask (our own subtree and steal_mask)
		if (has_spilled_work()) [[unlikely]]
		{
			const uint64_t spill_subtree_mask = k_multi_domain ? steal_mask : (steal_mask | subtree_index_mask);
			uint64_t spill_test_mask = spill_subtree_mask;

			if constexpr (k_multi_domain)
				spill_test_mask |= 1ULL << domain_of(subtree_index);

			for (uint32_t spill_priority_mask = priority_mask; spill_priority_mask != 0; spill_priority_mask &= spill_priority_mask - 1)
			{
				const uint32_t spill_priority = uint32_t(std::countr_zero(spill_priority_mask));

				if ((m_spilled_subtree_mask_by_priority[spill_priority].load(std::memory_order_relaxed) & spill_test_mask) == 0)
					continue;

				// Enforce the outside-priority rule before we pop lower-priority spilled work
				if (outside_priority < spill_priority) [[unlikely]]
				{
					if (joblet_handle_t joblet = try_remove_masked_outside(context, outside_priority))
						return joblet;

					outside_priority = k_num_priorities;
				}

				if (joblet_handle_t joblet = try_pop_spilled_joblet_at_priority_anywhere(subtree_index, spill_priority, spill_subtree_mask))
					return joblet;
			}
		}

		return nullptr;
	}

	// One unrolled step of the frameless held test
	template<uint32_t num_priorities, class settings_t>
	template<uint32_t priority>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked_held_step(thread_context_t& context, const subtree_t& subtree, uint32_t packed_priority_mask, uint32_t remaining_priority_mask, uint64_t steal_mask)
	{
		if ((remaining_priority_mask & (1U << priority)) != 0)
		{
			if (subtree.pending_work_mask[priority].load(std::memory_order_acquire) != 0) [[unlikely]]
				return try_remove_masked_slow(context, packed_priority_mask, steal_mask);

			if ((m_pending_work_mask[priority].mask.load(std::memory_order_acquire) & steal_mask) != 0) [[unlikely]]
				return try_remove_masked_slow(context, packed_priority_mask, steal_mask);
		}

		if constexpr (priority + 1 < k_num_priorities)
			return try_remove_masked_held_step<priority + 1>(context, subtree, packed_priority_mask, remaining_priority_mask, steal_mask);
		else if (has_spilled_work()) [[unlikely]]
			return try_remove_masked_slow(context, packed_priority_mask, steal_mask);
		else
			return nullptr;
	}

	// Frameless leaf test reached when work at the packed priority sits only outside steal_mask.
	// Tail-jumps to try_remove_masked_slow only if lower-priority work exists in scope; otherwise
	// returns nullptr and opens no stack frame. See docs/details/masked_removal.md and docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked_held(thread_context_t& context, uint32_t packed_priority_mask, uint64_t steal_mask)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		const subtree_t& subtree = m_subtrees[context.m_subtree_index];

		const uint32_t held_priority = packed_priority_mask >> joblet_impl::k_masked_priority_shift;
		const uint32_t remaining_priority_mask = packed_priority_mask & k_all_priorities_mask & ~((2U << held_priority) - 1);

		// Bit 0 is always clear in remaining_priority_mask because held_priority >= 0
		if constexpr (k_num_priorities > 1)
			return try_remove_masked_held_step<1>(context, subtree, packed_priority_mask, remaining_priority_mask, steal_mask);
		else if (has_spilled_work()) [[unlikely]]
			return try_remove_masked_slow(context, packed_priority_mask, steal_mask);
		else
			return nullptr;
	}

	// Drains work at priority from any remote subtree to prevent priority inversion in the masked walk.
	// Out-of-line member function instead of a lambda to avoid a Win64 stack cookie in try_remove_masked_slow.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked_outside(thread_context_t& context, uint32_t priority)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		if constexpr (k_multi_domain)
		{
			const uint32_t subtree_index = context.m_subtree_index;
			const uint64_t other_domains_mask = load_other_domains_mask(priority, subtree_index, m_subtrees[subtree_index]);

			if (other_domains_mask == 0)
				return nullptr;

			uint32_t lane_domain_index;
			uint32_t lane_local_index;
			decode_bias_lanes(context.m_descent_bias, lane_domain_index, lane_local_index);

			return try_remove_from_domains_at_priority(context, priority, other_domains_mask, lane_domain_index, lane_local_index, subtree_index);
		}
		else
		{
			const uint64_t pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire) & ~(1ULL << context.m_subtree_index);

			if (pending_work_mask == 0)
				return nullptr;

			using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

			const uint64_t subtree_lane_mask = joblet_impl::lane_and_above_mask(bias_t::subtree_lane(context.m_descent_bias));
			return try_remove_from_root_at_priority(context, m_subtrees, priority, pending_work_mask, subtree_lane_mask);
		}
	}

	// Out-of-line spill pass for single_subtree masked try_remove so the leaf search stays frameless.
	// See docs/details/masked_removal.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_masked_spilled(thread_context_t& context, uint32_t priority_mask)
		requires (joblet_impl::k_is_single_subtree<settings_t>)
	{
		(void)context;

		for (uint32_t spill_priority_mask = priority_mask; spill_priority_mask != 0; spill_priority_mask &= spill_priority_mask - 1)
		{
			const uint32_t spill_priority = uint32_t(std::countr_zero(spill_priority_mask));

			if (joblet_handle_t joblet = try_pop_spilled_joblet_at_priority_anywhere(0, spill_priority, k_all_subtrees_mask))
				return joblet;
		}

		return nullptr;
	}
#endif
}
