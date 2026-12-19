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

// Included only once from joblet_tree.h, after joblet_tree.masked_removal.impl.h

// Heartbeat priority boost (resident and spilled). See docs/details/boost.md.


namespace joblet
{
	// See docs/details/boost.md
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::boost_n(boost_context_t& context, uint32_t num_joblets)
		requires (num_priorities > joblet_impl::k_first_boosted_priority)
	{
		// Always validate context regardless of k_validate_context because boost_n is off the hot path
		if (context.m_tree != this) [[unlikely]]
			return 0;

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		JOBLET_ASSERT(context.m_tree_generation == m_generation, "the boost context was bound to a destroyed tree");
#endif

		uint32_t num_boosted = 0;

		// Walk from highest boostable priority down so one call never boosts a joblet twice
		for (uint32_t priority = joblet_impl::k_first_boosted_priority; priority < k_num_priorities; ++priority)
		{
			// Skip when no higher-priority work exists to starve this priority
			if (!contains_below(priority))
				continue;

			// Alternate which store goes first on every k_boost_spilled_first_period call; see docs/details/boost.md
			const bool is_spilled_first = ++context.m_num_boosts_since_spilled_first[priority] == settings_t::k_boost_spilled_first_period;
			uint32_t num_boosted_at_priority = 0;

			if (is_spilled_first)
			{
				num_boosted_at_priority = boost_spilled_joblets(context, priority, num_joblets);

				if (num_boosted_at_priority < num_joblets)
					num_boosted_at_priority += boost_resident_joblets(context, priority, num_joblets - num_boosted_at_priority);

				context.m_num_boosts_since_spilled_first[priority] = 0;
			}
			else
			{
				num_boosted_at_priority = boost_resident_joblets(context, priority, num_joblets);

				if (num_boosted_at_priority < num_joblets)
					num_boosted_at_priority += boost_spilled_joblets(context, priority, num_joblets - num_boosted_at_priority);
			}

			num_boosted += num_boosted_at_priority;
		}

		return num_boosted;
	}

	// Moves up to num_joblets resident work bits from priority to priority - 1 in entry order from
	// context.m_cursor[priority]. See docs/details/boost.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::boost_resident_joblets(boost_context_t& context, uint32_t priority, uint32_t num_joblets)
		requires (num_priorities > joblet_impl::k_first_boosted_priority)
	{
		JOBLET_ASSERT(priority >= joblet_impl::k_first_boosted_priority && priority < k_num_priorities, "priority out of boostable range");

		const uint32_t cursor = context.m_cursor[priority];
		const uint32_t start_entry_index = cursor < m_num_joblets ? cursor : 0;

		uint32_t last_boosted_entry_index = joblet_impl::k_invalid_entry_index;

		// Scan [start_entry_index, m_num_joblets) then wrap once to [0, start_entry_index)
		uint32_t num_boosted = boost_resident_joblets_in_range(priority, start_entry_index, m_num_joblets, num_joblets, last_boosted_entry_index);

		if (num_boosted < num_joblets && start_entry_index != 0)
			num_boosted += boost_resident_joblets_in_range(priority, 0, start_entry_index, num_joblets - num_boosted, last_boosted_entry_index);

		// Advance cursor past the last boosted entry so the next call continues forward
		if (last_boosted_entry_index != joblet_impl::k_invalid_entry_index)
			context.m_cursor[priority] = last_boosted_entry_index + 1;

		return num_boosted;
	}

	namespace joblet_impl
	{
		// Returns a bit mask with bits [lo, hi) set (0 <= lo <= hi <= 64)
		JOBLET_FORCE_INLINE uint64_t bit_range_mask(uint32_t lo, uint32_t hi)
		{
			JOBLET_ASSERT(lo <= hi && hi <= 64, "bit range out of bounds");

			const uint64_t below_hi = hi >= 64 ? ~0ULL : (1ULL << hi) - 1;
			const uint64_t below_lo = lo >= 64 ? ~0ULL : (1ULL << lo) - 1;

			return below_hi & ~below_lo;
		}
	}

	// Boosts resident joblets in flat entry order over [begin_entry_index, end_entry_index). See docs/details/boost.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::boost_resident_joblets_in_range(uint32_t priority, uint32_t begin_entry_index, uint32_t end_entry_index,
		uint32_t num_joblets, uint32_t& last_boosted_entry_index)
		requires (num_priorities > joblet_impl::k_first_boosted_priority)
	{
		if (begin_entry_index >= end_entry_index || num_joblets == 0)
			return 0;

		const uint32_t last_entry_index = end_entry_index - 1;

		const uint32_t begin_subtree_index = begin_entry_index / joblet_tree_t::k_num_joblets_per_subtree;
		const uint32_t last_subtree_index = last_entry_index / joblet_tree_t::k_num_joblets_per_subtree;

		JOBLET_ASSERT(last_subtree_index < m_num_subtrees, "last_subtree_index out of range");

		if constexpr (k_multi_domain)
		{
			const uint32_t begin_domain_index = domain_of(begin_subtree_index);
			const uint32_t last_domain_index = domain_of(last_subtree_index);

			uint64_t top_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire)
				& joblet_impl::bit_range_mask(begin_domain_index, last_domain_index + 1);

			uint32_t num_boosted = 0;

			while (top_pending_work_mask != 0 && num_boosted < num_joblets)
			{
				const uint32_t domain_index = uint32_t(std::countr_zero(top_pending_work_mask));
				top_pending_work_mask &= top_pending_work_mask - 1;

				const uint32_t first_local_index = domain_index == begin_domain_index ? local_of(begin_subtree_index) : 0;
				const uint32_t end_local_index = domain_index == last_domain_index ? local_of(last_subtree_index) + 1 : k_max_subtrees_per_domain;

				uint64_t domain_pending_work_mask = get_domain(domain_index).pending_work_mask[priority].mask.load(std::memory_order_acquire)
					& joblet_impl::bit_range_mask(first_local_index, end_local_index);

				while (domain_pending_work_mask != 0 && num_boosted < num_joblets)
				{
					const uint32_t subtree_index = first_subtree_of(domain_index) + uint32_t(std::countr_zero(domain_pending_work_mask));
					domain_pending_work_mask &= domain_pending_work_mask - 1;

					num_boosted += boost_resident_joblets_in_subtree(priority, subtree_index, begin_entry_index, last_entry_index, num_joblets - num_boosted, last_boosted_entry_index);
				}
			}

			return num_boosted;
		}
		else
		{
			const uint32_t target_priority = priority - 1;

			uint64_t root_pending_work_mask;

			if constexpr (k_single_subtree)
			{
				(void)begin_subtree_index;
				root_pending_work_mask = 1;
			}
			else
			{
				root_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire)
					& joblet_impl::bit_range_mask(begin_subtree_index, last_subtree_index + 1);
			}

			uint32_t num_boosted = 0;

			while (root_pending_work_mask != 0 && num_boosted < num_joblets)
			{
				const uint32_t subtree_index = uint32_t(std::countr_zero(root_pending_work_mask));
				root_pending_work_mask &= root_pending_work_mask - 1;

				const uint32_t subtree_entry_index = subtree_index * joblet_tree_t::k_num_joblets_per_subtree;
				const uint32_t first_leaf = begin_entry_index > subtree_entry_index ? (begin_entry_index - subtree_entry_index) / joblet_tree_t::k_num_joblets_per_leaf_node : 0;
				const uint32_t max_subtree_offset = last_entry_index - subtree_entry_index;
				const uint32_t last_leaf = (max_subtree_offset < joblet_tree_t::k_num_joblets_per_subtree - 1 ? max_subtree_offset : joblet_tree_t::k_num_joblets_per_subtree - 1) / joblet_tree_t::k_num_joblets_per_leaf_node;

				uint64_t subtree_pending_work_mask = get_subtree(subtree_index).pending_work_mask[priority].load(std::memory_order_acquire)
					& joblet_impl::bit_range_mask(first_leaf, last_leaf + 1);

				while (subtree_pending_work_mask != 0 && num_boosted < num_joblets)
				{
					const uint64_t leaf_node_bit_within_subtree = subtree_pending_work_mask & -subtree_pending_work_mask;
					subtree_pending_work_mask ^= leaf_node_bit_within_subtree;

					const uint32_t leaf_node_index = (subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree) + uint32_t(std::countr_zero(leaf_node_bit_within_subtree));
					const uint32_t leaf_entry_index = leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node;

					leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

					const uint32_t first_joblet = begin_entry_index > leaf_entry_index ? begin_entry_index - leaf_entry_index : 0;
					const uint32_t max_leaf_offset = last_entry_index - leaf_entry_index;
					const uint32_t last_joblet = max_leaf_offset < joblet_tree_t::k_num_joblets_per_leaf_node - 1 ? max_leaf_offset : joblet_tree_t::k_num_joblets_per_leaf_node - 1;

					// Relaxed load to select candidate bits; do not clear stale leaf bits here (see docs/details/boost.md)
					const uint64_t leaf_pending_work_mask = leaf_node.pending_work_mask[priority].load(std::memory_order_relaxed)
						& joblet_impl::bit_range_mask(first_joblet, last_joblet + 1);

					if (leaf_pending_work_mask == 0)
						continue;

					const uint64_t wanted_mask = joblet_impl::scan_bits_from(leaf_pending_work_mask, ~0ULL, num_joblets - num_boosted);

					// Acquire chains the original add's release publish to the target publish below; see docs/details/boost.md
					const uint64_t old_leaf_pending_work_mask = leaf_node.pending_work_mask[priority].fetch_and(~wanted_mask, std::memory_order_acquire);
					const uint64_t boosted_mask = old_leaf_pending_work_mask & wanted_mask;

					if (boosted_mask == 0)
						continue;

					// Publish at target before we clear source so parent masks stay non-empty across the move.
					// See docs/details/template_parameters.md for the cast.
					publish_work_masks(leaf_node, leaf_node_index, boosted_mask, uint8_t(target_priority));

					if (old_leaf_pending_work_mask == boosted_mask)
						clear_work_masks(priority, subtree_index, leaf_node, leaf_node_bit_within_subtree);

					num_boosted += uint32_t(std::popcount(boosted_mask));
					last_boosted_entry_index = leaf_entry_index + 63 - uint32_t(std::countl_zero(boosted_mask));
				}
			}

			return num_boosted;
		}
	}

	// Inner subtree walk for multi_domain resident boosts; mirrors boost_resident_joblets_in_range. See docs/details/boost.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::boost_resident_joblets_in_subtree(uint32_t priority, uint32_t subtree_index, uint32_t begin_entry_index, uint32_t last_entry_index,
		uint32_t num_joblets, uint32_t& last_boosted_entry_index)
		requires (num_priorities > joblet_impl::k_first_boosted_priority && joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t target_priority = priority - 1;

		const uint32_t subtree_entry_index = subtree_index * joblet_tree_t::k_num_joblets_per_subtree;
		const uint32_t first_leaf = begin_entry_index > subtree_entry_index ? (begin_entry_index - subtree_entry_index) / joblet_tree_t::k_num_joblets_per_leaf_node : 0;
		const uint32_t max_subtree_offset = last_entry_index - subtree_entry_index;
		const uint32_t last_leaf = (max_subtree_offset < joblet_tree_t::k_num_joblets_per_subtree - 1 ? max_subtree_offset : joblet_tree_t::k_num_joblets_per_subtree - 1) / joblet_tree_t::k_num_joblets_per_leaf_node;

		uint64_t subtree_pending_work_mask = get_subtree(subtree_index).pending_work_mask[priority].load(std::memory_order_acquire)
			& joblet_impl::bit_range_mask(first_leaf, last_leaf + 1);

		uint32_t num_boosted = 0;

		while (subtree_pending_work_mask != 0 && num_boosted < num_joblets)
		{
			const uint64_t leaf_node_bit_within_subtree = subtree_pending_work_mask & -subtree_pending_work_mask;
			subtree_pending_work_mask ^= leaf_node_bit_within_subtree;

			const uint32_t leaf_node_index = (subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree) + uint32_t(std::countr_zero(leaf_node_bit_within_subtree));
			const uint32_t leaf_entry_index = leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node;

			leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

			const uint32_t first_joblet = begin_entry_index > leaf_entry_index ? begin_entry_index - leaf_entry_index : 0;
			const uint32_t max_leaf_offset = last_entry_index - leaf_entry_index;
			const uint32_t last_joblet = max_leaf_offset < joblet_tree_t::k_num_joblets_per_leaf_node - 1 ? max_leaf_offset : joblet_tree_t::k_num_joblets_per_leaf_node - 1;

			// Relaxed load to select candidate bits; see boost_resident_joblets_in_range
			const uint64_t leaf_pending_work_mask = leaf_node.pending_work_mask[priority].load(std::memory_order_relaxed)
				& joblet_impl::bit_range_mask(first_joblet, last_joblet + 1);

			if (leaf_pending_work_mask == 0)
				continue;

			const uint64_t wanted_mask = joblet_impl::scan_bits_from(leaf_pending_work_mask, ~0ULL, num_joblets - num_boosted);

			const uint64_t old_leaf_pending_work_mask = leaf_node.pending_work_mask[priority].fetch_and(~wanted_mask, std::memory_order_acquire);
			const uint64_t boosted_mask = old_leaf_pending_work_mask & wanted_mask;

			if (boosted_mask == 0)
				continue;

			// See docs/details/template_parameters.md for the cast
			publish_work_masks(leaf_node, leaf_node_index, boosted_mask, uint8_t(target_priority));

			if (old_leaf_pending_work_mask == boosted_mask)
				clear_work_masks(priority, subtree_index, leaf_node, leaf_node_bit_within_subtree);

			num_boosted += uint32_t(std::popcount(boosted_mask));
			last_boosted_entry_index = leaf_entry_index + 63 - uint32_t(std::countl_zero(boosted_mask));
		}

		return num_boosted;
	}

	// Moves up to num_joblets spilled joblets from priority to priority - 1, from
	// context.m_spill_cursor[priority] onward. See docs/details/boost.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::boost_spilled_joblets(boost_context_t& context, uint32_t priority, uint32_t num_joblets)
		requires (num_priorities > joblet_impl::k_first_boosted_priority)
	{
		JOBLET_ASSERT(priority >= joblet_impl::k_first_boosted_priority && priority < k_num_priorities, "priority out of boostable range");

		// Relaxed hint load; see docs/details/spill_list.md
		uint64_t spilled_subtree_mask;

		if constexpr (k_single_subtree)
			spilled_subtree_mask = get_subtree(0).num_spilled_by_priority[priority].load(std::memory_order_relaxed) != 0 ? 1 : 0;
		else
			spilled_subtree_mask = m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed);

		if (spilled_subtree_mask == 0) [[likely]]
			return 0;

		JOBLET_ASSERT(m_num_subtrees != 0, "m_num_subtrees must not be zero");

		const uint32_t target_priority = priority - 1;
		const uint32_t start_subtree_index = context.m_spill_cursor[priority] % m_num_subtrees;

		uint32_t num_boosted = 0;

		const auto boost_subtree = [&](uint32_t subtree_index)
		{
			subtree_t& subtree = get_subtree(subtree_index);

			// Try once and skip this subtree if another thread currently holds spill_claim
			spill_claim_t expected_claim = spill_claim_t::unclaimed;
			if (!subtree.spill_claim.compare_exchange_strong(expected_claim, spill_claim_t::claimed, std::memory_order_acquire, std::memory_order_relaxed))
				return;

			// Drain pending producer stacks into FIFO order on both source and target first
			move_spilled_joblets_to_drain_list(subtree, priority);
			move_spilled_joblets_to_drain_list(subtree, target_priority);

			const uintptr_t chain_head = subtree.spill_drain_head[priority];

			if (chain_head != 0)
			{
				// Walk up to the budget under spill_claim; relaxed accesses are ordered by the claim
				joblet_t* chain_tail = (joblet_t*)chain_head;
				uintptr_t chain_tail_state = chain_tail->m_state.load(std::memory_order_relaxed);
				uintptr_t next = spill_next(chain_tail_state);
				uint32_t num_taken = 1;

				while (next != 0 && num_boosted + num_taken < num_joblets)
				{
					chain_tail = (joblet_t*)next;
					chain_tail_state = chain_tail->m_state.load(std::memory_order_relaxed);
					next = spill_next(chain_tail_state);
					++num_taken;
				}

				// Unlink the chain from source and clear source tail if empty
				subtree.spill_drain_head[priority] = next;

				if (next == 0)
					subtree.spill_drain_tail[priority] = 0;

				// Terminate the chain and append it to target's drain list
				chain_tail->m_state.store(spill_state(0, spill_tag(chain_tail_state)), std::memory_order_relaxed);

				JOBLET_ASSERT((subtree.spill_drain_head[target_priority] == 0) == (subtree.spill_drain_tail[target_priority] == 0), "spill drain head and tail must match emptiness");

				if (subtree.spill_drain_tail[target_priority] != 0)
				{
					joblet_t* old_tail = (joblet_t*)subtree.spill_drain_tail[target_priority];
					uint32_t old_tail_tag = 0;
					if constexpr (settings_t::k_joblet_tags)
						old_tail_tag = spill_tag(old_tail->m_state.load(std::memory_order_relaxed));

					old_tail->m_state.store(spill_state(chain_head, old_tail_tag), std::memory_order_relaxed);
				}
				else
				{
					subtree.spill_drain_head[target_priority] = chain_head;
				}

				subtree.spill_drain_tail[target_priority] = uintptr_t(chain_tail);

				// Increment target before we decrement source so total spilled count never dips low
				increase_spilled_count(subtree, subtree_index, target_priority, num_taken);
				decrease_spilled_count(subtree, priority, num_taken);

				num_boosted += num_taken;

				// Advance cursor past this subtree so future boosts distribute across subtrees
				context.m_spill_cursor[priority] = subtree_index + 1;
			}

			// Clear a stale per-priority spilled bit when source is empty; see docs/details/spill_list.md
			if constexpr (!k_single_subtree)
			{
				if (subtree.spill_drain_head[priority] == 0)
					clear_spilled_priority_bit(subtree, subtree_index, priority);
			}

			subtree.spill_claim.store(spill_claim_t::unclaimed, std::memory_order_release);
		};

		if constexpr (k_multi_domain)
		{
			// Scan [begin_subtree_index, end_subtree_index) in flat order via top and domain masks
			const auto boost_domain_range = [&](uint32_t begin_subtree_index, uint32_t end_subtree_index)
			{
				if (begin_subtree_index >= end_subtree_index || num_boosted >= num_joblets)
					return;

				const uint32_t last_subtree_index = end_subtree_index - 1;
				const uint32_t begin_domain_index = domain_of(begin_subtree_index);
				const uint32_t last_domain_index = domain_of(last_subtree_index);

				uint64_t top_mask = spilled_subtree_mask & joblet_impl::bit_range_mask(begin_domain_index, last_domain_index + 1);

				while (top_mask != 0 && num_boosted < num_joblets)
				{
					const uint32_t domain_index = uint32_t(std::countr_zero(top_mask));
					top_mask &= top_mask - 1;

					const uint64_t full_domain_mask = domain_spilled_mask(domain_index, priority).load(std::memory_order_relaxed);
					if (full_domain_mask == 0) [[unlikely]]
					{
						clear_spilled_top_bit(priority, domain_index);
						spilled_subtree_mask &= ~(1ULL << domain_index);
						continue;
					}

					const uint32_t first_local_index = domain_index == begin_domain_index ? local_of(begin_subtree_index) : 0;
					const uint32_t end_local_index = domain_index == last_domain_index ? local_of(last_subtree_index) + 1 : k_max_subtrees_per_domain;

					uint64_t local_mask = full_domain_mask & joblet_impl::bit_range_mask(first_local_index, end_local_index);
					const uint32_t first_subtree_index = first_subtree_of(domain_index);

					while (local_mask != 0 && num_boosted < num_joblets)
					{
						const uint32_t subtree_index = first_subtree_index + uint32_t(std::countr_zero(local_mask));
						local_mask &= local_mask - 1;

						boost_subtree(subtree_index);
					}
				}
			};

			boost_domain_range(start_subtree_index, m_num_subtrees);
			if (start_subtree_index != 0)
				boost_domain_range(0, start_subtree_index);
		}
		else
		{
			for (uint32_t offset = 0; offset < m_num_subtrees && num_boosted < num_joblets; ++offset)
			{
				const uint32_t subtree_index = (start_subtree_index + offset) % m_num_subtrees;

				// Skip subtrees with no spilled work at this priority so we do not touch their spill line
				if ((spilled_subtree_mask & (1ULL << subtree_index)) == 0)
					continue;

				boost_subtree(subtree_index);
			}
		}

		return num_boosted;
	}
}
