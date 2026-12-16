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

// Included only once from joblet_tree.h, after joblet_tree.spill.impl.h

namespace joblet
{
	// Periodic lower-priority removal on worker threads. See docs/details/starved_removal.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_starved(thread_context_t& context)
		requires (settings_t::k_starved_removal_period != 0)
	{
		const uint32_t served_priority = choose_starved_priority(context, k_all_priorities_mask, k_all_subtrees_mask);

		if (served_priority < k_num_priorities)
		{
			if (joblet_handle_t joblet = serve_starved_priority(context, served_priority, k_all_subtrees_mask, false))
				return joblet;
		}

		return try_remove_from_subtree(context, subtree_index_of(context));
	}

	// Starved removal turn for masked try_remove. Limits selection and resident scans to
	// priority_mask and steal_mask, and falls back to try_remove_masked on a miss. See docs/details/masked_removal.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_starved_masked(thread_context_t& context, uint32_t priority_mask, uint64_t steal_mask)
		requires (settings_t::k_starved_removal_period != 0)
	{
		// Include our own subtree (or our own domain for multi_domain priority selection). See docs/details/multi_domain_tree.md.
		uint64_t subtree_mask;
		uint64_t choice_mask;

		if constexpr (k_multi_domain)
		{
			subtree_mask = steal_mask;
			choice_mask = steal_mask | (1ULL << domain_of(subtree_index_of(context)));
		}
		else
		{
			subtree_mask = steal_mask | (1ULL << subtree_index_of(context));
			choice_mask = subtree_mask;
		}

		const uint32_t served_priority = choose_starved_priority(context, priority_mask, choice_mask);

		if (served_priority < k_num_priorities)
		{
			if (joblet_handle_t joblet = serve_starved_priority(context, served_priority, subtree_mask, true))
				return joblet;
		}

		return try_remove_masked(context, priority_mask, steal_mask);
	}

	// Resets the period countdown and returns the next starved priority to serve, or
	// k_num_priorities when this call should run as an ordinary removal.
	// Uses relaxed loads as hints; only priorities in priority_mask and subtrees in subtree_mask participate.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::choose_starved_priority(thread_context_t& context, uint32_t priority_mask, uint64_t subtree_mask)
		requires (settings_t::k_starved_removal_period != 0)
	{
		auto& state = context.m_starved_removal;

		// Period 0 disables starved turns; reload ~0U if the 32-bit countdown ever wrapped to 0
		state.countdown = state.period != 0 ? state.period : ~0U;

		if (state.period == 0) [[unlikely]]
			return k_num_priorities;

		// Collect every priority that holds resident or spilled work in scope
		uint32_t pending_priority_mask = 0;

		for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
		{
			uint64_t pending_mask;

			if constexpr (k_single_subtree)
			{
				(void)subtree_mask;
				const subtree_t& subtree = get_subtree(0);

				pending_mask = subtree.pending_work_mask[priority].load(std::memory_order_relaxed)
					| subtree.num_spilled_by_priority[priority].load(std::memory_order_relaxed);
			}
			else
			{
				pending_mask = (m_pending_work_mask[priority].mask.load(std::memory_order_relaxed)
					| m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed)) & subtree_mask;
			}

			pending_priority_mask |= uint32_t(pending_mask != 0) << priority;
		}

		pending_priority_mask &= priority_mask;

		// Never bypass priority 0, and skip if no work exists in scope
		if ((pending_priority_mask & 1) != 0 || pending_priority_mask == 0)
			return k_num_priorities;

		// Keep only priorities below the highest active priority
		const uint32_t most_important_priority = std::countr_zero(pending_priority_mask);
		const uint32_t waiting_priority_mask = pending_priority_mask & ~((2U << most_important_priority) - 1);

		if (waiting_priority_mask == 0)
			return k_num_priorities;

		// Rotate from state.next_priority upward and wrap to the highest starved priority
		const uint32_t waiting_from_next_mask = waiting_priority_mask & ~((1U << state.next_priority) - 1);
		const uint32_t served_priority = std::countr_zero(waiting_from_next_mask != 0 ? waiting_from_next_mask : waiting_priority_mask);

		state.next_priority = served_priority + 1;

		return served_priority;
	}

	// Alternates between spill lists and resident entries for priority, with fallback to the other store.
	// is_one_priority is a compile-time constant at each call site.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::serve_starved_priority(thread_context_t& context, uint32_t priority, uint64_t subtree_mask, bool is_one_priority)
		requires (settings_t::k_starved_removal_period != 0)
	{
		auto& state = context.m_starved_removal;

		const uint32_t served_priority_bit = 1U << priority;
		const bool is_spilled_first = (state.spilled_first_mask & served_priority_bit) != 0;

		state.spilled_first_mask ^= served_priority_bit;

		if (is_spilled_first)
		{
			if (joblet_handle_t joblet = try_remove_starved_spilled(context, priority, subtree_mask))
				return joblet;
		}

		if (joblet_handle_t joblet = try_remove_starved_resident(context, priority, subtree_mask, is_one_priority))
			return joblet;

		if (!is_spilled_first)
		{
			if (joblet_handle_t joblet = try_remove_starved_spilled(context, priority, subtree_mask))
				return joblet;
		}

		return nullptr;
	}

	// Spilled half of a starved turn: pops the oldest spilled joblet at priority within subtree_mask
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_starved_spilled(thread_context_t& context, uint32_t priority, uint64_t subtree_mask)
		requires (settings_t::k_starved_removal_period != 0)
	{
		if constexpr (k_multi_domain)
		{
			const uint64_t test_mask = subtree_mask | (1ULL << domain_of(subtree_index_of(context)));

			if ((m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed) & test_mask) == 0)
				return nullptr;
		}
		else if constexpr (!k_single_subtree)
		{
			if ((m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed) & subtree_mask) == 0)
				return nullptr;
		}

		return try_pop_spilled_joblet_at_priority_anywhere(subtree_index_of(context), priority, subtree_mask);
	}

	// Resident half of a starved turn: scans priority (and lower priorities when !is_one_priority)
	// with that priority's saved bias and residency count swapped into context.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_starved_resident(thread_context_t& context, uint32_t priority, uint64_t subtree_mask, bool is_one_priority)
		requires (settings_t::k_starved_removal_period != 0)
	{
		uint64_t root_mask;

		if constexpr (k_single_subtree)
		{
			(void)subtree_mask;
			root_mask = get_subtree(0).pending_work_mask[priority].load(std::memory_order_acquire);
		}
		else if constexpr (k_multi_domain)
		{
			// Include our own domain for our own subtree; see docs/details/multi_domain_tree.md
			root_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire) & (subtree_mask | (1ULL << domain_of(context.m_subtree_index)));
		}
		else
		{
			root_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire) & subtree_mask;
		}

		if (root_mask == 0)
			return nullptr;

		auto& state = context.m_starved_removal;

		// Swap this priority's cursor into context so the drain advances it and leaves the main bias intact
		const uint32_t ordinary_descent_bias = context.m_descent_bias;
		const uint32_t ordinary_descent_residency = context.m_descent_residency;

		context.m_descent_bias = state.descent_bias[priority];
		context.m_descent_residency = state.descent_residency[priority];

		joblet_handle_t joblet;

		if constexpr (k_single_subtree)
		{
			if (is_one_priority)
			{
				[[maybe_unused]] subtree_t& subtree = get_subtree(0);

				if constexpr (settings_t::k_split_drain)
					joblet = try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, 0, priority), root_mask);
				else
					joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, 0, priority), root_mask);
			}
			else
			{
				joblet = try_remove_from_priorities(context, priority);
			}
		}
		else if constexpr (k_multi_domain)
		{
			// If steal_mask excludes our own domain, drain our own subtree directly and scan only steal_mask
			const uint32_t own_subtree_index = context.m_subtree_index;
			const uint64_t own_domain_bit = 1ULL << domain_of(own_subtree_index);

			joblet = nullptr;

			if ((subtree_mask & own_domain_bit) == 0)
			{
				subtree_t& subtree = m_subtrees[own_subtree_index];
				const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

				if (subtree_pending_work_mask != 0)
				{
					if constexpr (settings_t::k_split_drain)
						joblet = try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, own_subtree_index, priority), subtree_pending_work_mask);
					else
						joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, own_subtree_index, priority), subtree_pending_work_mask);
				}

				root_mask &= ~own_domain_bit;
			}

			if (joblet == nullptr && root_mask != 0)
			{
				if (is_one_priority)
				{
					uint32_t lane_domain_index;
					uint32_t lane_local_index;
					decode_bias_lanes(context.m_descent_bias, lane_domain_index, lane_local_index);

					joblet = try_remove_from_domains_at_priority(context, priority, root_mask, lane_domain_index, lane_local_index, joblet_impl::k_invalid_entry_index);
				}
				else
				{
					joblet = try_remove_from_domains(context, priority, root_mask, false);
				}
			}
		}
		else if (is_one_priority)
		{
			using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

			const uint64_t subtree_lane_mask = joblet_impl::lane_and_above_mask(bias_t::subtree_lane(context.m_descent_bias));
			joblet = try_remove_from_root_at_priority(context, m_subtrees, priority, root_mask, subtree_lane_mask);
		}
		else
		{
			joblet = try_remove_from_root(context, priority, root_mask);
		}

		state.descent_bias[priority] = context.m_descent_bias;
		state.descent_residency[priority] = context.m_descent_residency;

		context.m_descent_bias = ordinary_descent_bias;
		context.m_descent_residency = ordinary_descent_residency;

		return joblet;
	}
}
