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

// Included only once from joblet_tree.h, after joblet_tree.add.impl.h

// Spill lists, per-subtree spill counts, eviction, and spill drains.
// See docs/details/spill_list.md.


namespace joblet
{
	// Increments a subtree's spill count before push (or under the claim) and sets spilled masks on
	// the 0 -> non-zero transition. See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::increase_spilled_count(subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint32_t num_joblets)
	{
		// Acquire synchronizes with a clearer's fetch_add(0, acq_rel) when this increment lands after
		// it, which makes the load-guarded mask writes below sound. See docs/details/spill_list.md.
		const uint32_t old_count = subtree.num_spilled_by_priority[priority].fetch_add(num_joblets, std::memory_order_acquire);

		if constexpr (k_single_subtree)
		{
			(void)old_count;
			(void)subtree_index;
		}
		else
		{
			if (old_count != 0) [[likely]]
				return;

			if constexpr (k_multi_domain)
			{
				set_spilled_domain_bit(priority, subtree_index);
				set_spilled_domain_bit(k_any_spill_priority, subtree_index);
			}
			else
			{
				// Load-guarded write is sound here because clear_spilled_* re-checks with fetch_add(0); see docs/details/spill_list.md
				const uint64_t subtree_bit_mask = 1ULL << subtree_index;

				if ((m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_acquire) & subtree_bit_mask) == 0)
					m_spilled_subtree_mask_by_priority[priority].fetch_or(subtree_bit_mask, std::memory_order_release);

				if ((m_spilled_subtree_mask.load(std::memory_order_acquire) & subtree_bit_mask) == 0)
					m_spilled_subtree_mask.fetch_or(subtree_bit_mask, std::memory_order_release);
			}
		}
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE std::atomic<uint64_t>& joblet_tree_t<num_priorities, settings_t>::top_spilled_mask(uint32_t spill_priority)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		return spill_priority == k_any_spill_priority ? m_spilled_subtree_mask : m_spilled_subtree_mask_by_priority[spill_priority];
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE std::atomic<uint64_t>& joblet_tree_t<num_priorities, settings_t>::domain_spilled_mask(uint32_t domain_index, uint32_t spill_priority) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		domain_t& domain = get_domain(domain_index);

		return spill_priority == k_any_spill_priority ? domain.spilled_subtree_mask : domain.spilled_subtree_mask_by_priority[spill_priority];
	}

	// Sets a subtree's spilled bit in its domain mask and (on 0 -> non-zero) its domain's top bit.
	// Uses acq_rel on the domain mask so it synchronizes with clear_spilled_top_bit's fetch_or(0).
	// See docs/details/multi_domain_tree.md and docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::set_spilled_domain_bit(uint32_t spill_priority, uint32_t subtree_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t domain_index = domain_of(subtree_index);
		const uint64_t local_bit = 1ULL << local_of(subtree_index);

		std::atomic<uint64_t>& domain_mask = domain_spilled_mask(domain_index, spill_priority);

		if ((domain_mask.load(std::memory_order_acquire) & local_bit) != 0)
			return;

		if (domain_mask.fetch_or(local_bit, std::memory_order_acq_rel) != 0)
			return;

		std::atomic<uint64_t>& top_mask = top_spilled_mask(spill_priority);
		const uint64_t domain_bit = 1ULL << domain_index;

		if ((top_mask.load(std::memory_order_acquire) & domain_bit) == 0)
			top_mask.fetch_or(domain_bit, std::memory_order_release);
	}

	// Unconditionally restores both domain and top spilled bits after a clear re-check finds work
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::restore_spilled_domain_bit(uint32_t spill_priority, uint32_t subtree_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t domain_index = domain_of(subtree_index);

		domain_spilled_mask(domain_index, spill_priority).fetch_or(1ULL << local_of(subtree_index), std::memory_order_release);
		top_spilled_mask(spill_priority).fetch_or(1ULL << domain_index, std::memory_order_release);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE bool joblet_tree_t<num_priorities, settings_t>::test_spilled_domain_bit(uint32_t spill_priority, uint32_t subtree_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		return (domain_spilled_mask(domain_of(subtree_index), spill_priority).load(std::memory_order_relaxed) & (1ULL << local_of(subtree_index))) != 0;
	}

	// Clears a domain's top spilled bit and re-checks the domain mask with fetch_or(0) so
	// load-guarded writes in set_spilled_domain_bit remain sound. See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_spilled_top_bit(uint32_t spill_priority, uint32_t domain_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		std::atomic<uint64_t>& top_mask = top_spilled_mask(spill_priority);
		const uint64_t domain_bit = 1ULL << domain_index;

		top_mask.fetch_and(~domain_bit, std::memory_order_acq_rel);

		if (domain_spilled_mask(domain_index, spill_priority).fetch_or(0, std::memory_order_acq_rel) != 0) [[unlikely]]
			top_mask.fetch_or(domain_bit, std::memory_order_release);
	}

	// Visits subtrees with spilled work in domain_mask from start_subtree_index upward, then wraps.
	// Clears stale top bits over empty domain masks and stops when visit returns true.
	template<uint32_t num_priorities, class settings_t>
	template<class visit_t>
	JOBLET_IMPL_INLINE bool joblet_tree_t<num_priorities, settings_t>::visit_spilled_subtrees(uint32_t spill_priority, uint32_t start_subtree_index, uint64_t domain_mask, uint32_t excluded_subtree_index, visit_t&& visit)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t start_domain_index = domain_of(start_subtree_index);
		const uint32_t start_local_index = local_of(start_subtree_index);
		const uint64_t domain_lane_mask = joblet_impl::lane_and_above_mask(start_domain_index);

		uint64_t remaining_domain_mask = top_spilled_mask(spill_priority).load(std::memory_order_relaxed) & domain_mask;

		while (remaining_domain_mask != 0)
		{
			const uint64_t domain_bit = joblet_impl::scan_bit_from(remaining_domain_mask, domain_lane_mask);
			const uint32_t domain_index = uint32_t(std::countr_zero(domain_bit));

			remaining_domain_mask &= ~domain_bit;

			if (domain_index >= m_domain_tables.num_domains) [[unlikely]]
				continue;

			uint64_t local_mask = domain_spilled_mask(domain_index, spill_priority).load(std::memory_order_relaxed);

			if (local_mask == 0) [[unlikely]]
			{
				clear_spilled_top_bit(spill_priority, domain_index);
				continue;
			}

			const uint32_t first_subtree_index = first_subtree_of(domain_index);
			const uint64_t local_lane_mask = joblet_impl::lane_and_above_mask(domain_index == start_domain_index ? start_local_index : 0);

			while (local_mask != 0)
			{
				const uint64_t local_bit = joblet_impl::scan_bit_from(local_mask, local_lane_mask);
				const uint32_t subtree_index = first_subtree_index + uint32_t(std::countr_zero(local_bit));

				local_mask &= ~local_bit;

				if (subtree_index == excluded_subtree_index)
					continue;

				if (visit(subtree_index))
					return true;
			}
		}

		return false;
	}

	// Decrements a subtree's spill count under the claim; leaves spilled masks for lazy clear. See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::decrease_spilled_count(subtree_t& subtree, uint32_t priority, uint32_t num_joblets)
	{
		const uint32_t old_count = subtree.num_spilled_by_priority[priority].fetch_sub(num_joblets, std::memory_order_relaxed);

		JOBLET_ASSERT(old_count >= num_joblets, "a subtree's spill count went below zero");
		(void)old_count;
	}

	// Clears a subtree's per-priority spilled bit under the claim and re-checks the count with
	// fetch_add(0, acq_rel). See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_spilled_priority_bit(subtree_t& subtree, uint32_t subtree_index, uint32_t priority)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		if constexpr (k_multi_domain)
		{
			const uint64_t local_bit = 1ULL << local_of(subtree_index);
			const uint64_t old_domain_mask = domain_spilled_mask(domain_of(subtree_index), priority).fetch_and(~local_bit, std::memory_order_acq_rel);

			if (subtree.num_spilled_by_priority[priority].fetch_add(0, std::memory_order_acq_rel) != 0) [[unlikely]]
				restore_spilled_domain_bit(priority, subtree_index);
			else if ((old_domain_mask & ~local_bit) == 0)
				clear_spilled_top_bit(priority, domain_of(subtree_index));
		}
		else
		{
			const uint64_t subtree_bit_mask = 1ULL << subtree_index;

			m_spilled_subtree_mask_by_priority[priority].fetch_and(~subtree_bit_mask, std::memory_order_acq_rel);

			// RMW re-check (not a load) orders with increase_spilled_count; see docs/details/spill_list.md
			if (subtree.num_spilled_by_priority[priority].fetch_add(0, std::memory_order_acq_rel) != 0) [[unlikely]]
				m_spilled_subtree_mask_by_priority[priority].fetch_or(subtree_bit_mask, std::memory_order_release);
		}
	}

	// Clears a subtree's any-priority spilled bit under the claim and re-checks all priority counts
	// with fetch_add(0, acq_rel). See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_spilled_subtree_bit(subtree_t& subtree, uint32_t subtree_index)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		if constexpr (k_multi_domain)
		{
			const uint64_t local_bit = 1ULL << local_of(subtree_index);
			const uint64_t old_domain_mask = domain_spilled_mask(domain_of(subtree_index), k_any_spill_priority).fetch_and(~local_bit, std::memory_order_acq_rel);

			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				if (subtree.num_spilled_by_priority[priority].fetch_add(0, std::memory_order_acq_rel) != 0) [[unlikely]]
				{
					restore_spilled_domain_bit(k_any_spill_priority, subtree_index);
					return;
				}
			}

			if ((old_domain_mask & ~local_bit) == 0)
				clear_spilled_top_bit(k_any_spill_priority, domain_of(subtree_index));
		}
		else
		{
			const uint64_t subtree_bit_mask = 1ULL << subtree_index;

			m_spilled_subtree_mask.fetch_and(~subtree_bit_mask, std::memory_order_acq_rel);

			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				if (subtree.num_spilled_by_priority[priority].fetch_add(0, std::memory_order_acq_rel) != 0) [[unlikely]]
				{
					m_spilled_subtree_mask.fetch_or(subtree_bit_mask, std::memory_order_release);
					return;
				}
			}
		}
	}

	// Pushes joblet onto subtree's lock-free spill stack, then opportunistically moves pending
	// stacks onto the FIFO drain lists if spill_claim is free. See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::spill_joblet(joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index)
	{
		subtree_t& subtree = get_subtree(subtree_index);
		std::atomic<uintptr_t>& spill_head = subtree.spill_head[priority];

		// Increment count before publishing so any consumer that sees the joblet sees the count/mask
		increase_spilled_count(subtree, subtree_index, priority, 1);

		uintptr_t head = spill_head.load(std::memory_order_relaxed);

		while (true)
		{
			// Store successor before the release CAS makes this joblet visible
			joblet_of(joblet).m_state.store(spill_state(head, tag_of(joblet)), std::memory_order_relaxed);

			// Use strong CAS under JOBLET_GENMC to avoid unbounded spurious failures
#if defined(JOBLET_GENMC)
			if (spill_head.compare_exchange_strong(
				head, uintptr_t(&joblet_of(joblet)),
				std::memory_order_release,
				std::memory_order_relaxed)) [[likely]]
				break;
#else
			if (spill_head.compare_exchange_weak(
				head, uintptr_t(&joblet_of(joblet)),
				std::memory_order_release,
				std::memory_order_relaxed)) [[likely]]
				break;
#endif
		}

		// Best-effort claim: if another thread already holds spill_claim, return immediately
		spill_claim_t expected_claim = spill_claim_t::unclaimed;
		if (!subtree.spill_claim.compare_exchange_strong(expected_claim, spill_claim_t::claimed, std::memory_order_acquire, std::memory_order_relaxed))
			return;

		for (uint32_t drain_priority = 0; drain_priority < k_num_priorities; ++drain_priority)
			move_spilled_joblets_to_drain_list(subtree, drain_priority);

		subtree.spill_claim.store(spill_claim_t::unclaimed, std::memory_order_release);
	}

	// Moves all joblets pushed to spill_head[priority] onto the FIFO drain list (oldest first).
	// Caller must hold spill_claim. See docs/details/spill_list.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::move_spilled_joblets_to_drain_list(subtree_t& subtree, uint32_t priority)
	{
		std::atomic<uintptr_t>& spill_head = subtree.spill_head[priority];

		// Fast skip when empty; a stale 0 merely defers reversal to the next claim holder
		if (spill_head.load(std::memory_order_relaxed) == 0)
			return;

		// Acquire joins the release sequence of all producer CASes on spill_head
		const uintptr_t taken = spill_head.exchange(0, std::memory_order_acquire);

		// Under spill_claim only producer CASes write non-zero to spill_head, so taken cannot be 0
		JOBLET_ASSERT(taken != 0, "a spill head that held a joblet cannot go empty under the claim");

		// Reverse the LIFO batch into FIFO order; relaxed accesses are ordered by the acquire
		// exchange above and published by the claim's release store.
		uintptr_t oldest_first = 0;
		uintptr_t remaining = taken;

		while (remaining != 0)
		{
			joblet_t* spilled = (joblet_t*)remaining;
			const uintptr_t spilled_state = spilled->m_state.load(std::memory_order_relaxed);
			const uintptr_t next = spill_next(spilled_state);

			spilled->m_state.store(spill_state(oldest_first, spill_tag(spilled_state)), std::memory_order_relaxed);

			oldest_first = remaining;
			remaining = next;
		}

		// The newest joblet in the batch becomes the new drain tail
		const uintptr_t batch_tail = taken;

		JOBLET_ASSERT((subtree.spill_drain_head[priority] == 0) == (subtree.spill_drain_tail[priority] == 0), "spill drain head and tail must match emptiness");

		if (subtree.spill_drain_tail[priority] != 0)
		{
			// Ordered by spill_claim's acquire/release pair across claim holders
			joblet_t* old_tail = (joblet_t*)subtree.spill_drain_tail[priority];
			uint32_t old_tail_tag = 0;
			if constexpr (settings_t::k_joblet_tags)
				old_tail_tag = spill_tag(old_tail->m_state.load(std::memory_order_relaxed));

			old_tail->m_state.store(spill_state(oldest_first, old_tail_tag), std::memory_order_relaxed);
		}
		else
		{
			subtree.spill_drain_head[priority] = oldest_first;
		}

		subtree.spill_drain_tail[priority] = batch_tail;
	}

	// Pops the oldest spilled joblet at priority under spill_claim, or returns nullptr if empty.
	// Clears stale per-priority spilled mask bits when empty.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::pop_claimed_spilled_joblet(subtree_t& subtree, uint32_t subtree_index, uint32_t priority, uint32_t& out_priority)
	{
		JOBLET_ASSERT((subtree.spill_drain_head[priority] == 0) == (subtree.spill_drain_tail[priority] == 0), "spill drain head and tail must match emptiness");

		// Drain any pending stack batch when the FIFO list is empty
		if (subtree.spill_drain_head[priority] == 0)
			move_spilled_joblets_to_drain_list(subtree, priority);

		const uintptr_t head = subtree.spill_drain_head[priority];
		if (head == 0)
		{
			// Priority is empty; clear a stale per-priority spilled bit if set. See docs/details/spill_list.md.
			if constexpr (k_multi_domain)
			{
				if (test_spilled_domain_bit(priority, subtree_index)) [[unlikely]]
					clear_spilled_priority_bit(subtree, subtree_index, priority);
			}
			else if constexpr (!k_single_subtree)
			{
				if ((m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed) & (1ULL << subtree_index)) != 0) [[unlikely]]
					clear_spilled_priority_bit(subtree, subtree_index, priority);
			}

			return nullptr;
		}

		// Safe to dereference under spill_claim; relaxed load is ordered by the claim's acquire CAS
		joblet_t* candidate = (joblet_t*)head;
		const uintptr_t candidate_state = candidate->m_state.load(std::memory_order_relaxed);
		const uintptr_t next = spill_next(candidate_state);

		subtree.spill_drain_head[priority] = next;

		// Clear tail when the list empties so a future append cannot write into a returned joblet
		if (next == 0)
			subtree.spill_drain_tail[priority] = 0;

		out_priority = priority;
		decrease_spilled_count(subtree, priority, 1);
		return spilled_handle(candidate, candidate_state);
	}

	// Pops the highest-priority oldest spilled joblet from subtree_index, or returns nullptr if
	// empty or claimed by another thread.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_pop_spilled_joblet(uint32_t subtree_index, uint32_t& out_priority)
	{
		subtree_t& subtree = get_subtree(subtree_index);

		spill_claim_t expected_claim = spill_claim_t::unclaimed;
		if (!subtree.spill_claim.compare_exchange_strong(expected_claim, spill_claim_t::claimed, std::memory_order_acquire, std::memory_order_relaxed))
			return nullptr;

		joblet_handle_t joblet = nullptr;

		for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
		{
			joblet = pop_claimed_spilled_joblet(subtree, subtree_index, priority, out_priority);

			if (joblet != nullptr)
				break;
		}

		// All priorities are empty; clear a stale any-priority spilled bit if set
		if constexpr (k_multi_domain)
		{
			if (joblet == nullptr && test_spilled_domain_bit(k_any_spill_priority, subtree_index))
				clear_spilled_subtree_bit(subtree, subtree_index);
		}
		else if constexpr (!k_single_subtree)
		{
			if (joblet == nullptr && (m_spilled_subtree_mask.load(std::memory_order_relaxed) & (1ULL << subtree_index)) != 0)
				clear_spilled_subtree_bit(subtree, subtree_index);
		}

		subtree.spill_claim.store(spill_claim_t::unclaimed, std::memory_order_release);

		return joblet;
	}

	// Pops a spilled joblet from our own subtree first, then from any other subtree set in
	// m_spilled_subtree_mask. Releases each subtree's claim before it tries the next.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_pop_spilled_joblet_anywhere(uint32_t subtree_index, uint32_t& out_priority)
	{
		if constexpr (k_single_subtree)
			return try_pop_spilled_joblet(subtree_index, out_priority);
		else if constexpr (k_multi_domain)
		{
			joblet_handle_t joblet = nullptr;

			visit_spilled_subtrees(k_any_spill_priority, subtree_index, k_all_domains_mask, joblet_impl::k_invalid_entry_index,
				[&](uint32_t spilled_subtree_index)
				{
					joblet = try_pop_spilled_joblet(spilled_subtree_index, out_priority);
					return joblet != nullptr;
				});

			return joblet;
		}
		else
		{
			const uint64_t spilled_subtree_mask = m_spilled_subtree_mask.load(std::memory_order_relaxed);

			// Check our own subtree first outside the loop to avoid a modulo on the common case
			if ((spilled_subtree_mask & (1ULL << subtree_index)) != 0)
			{
				if (joblet_handle_t joblet = try_pop_spilled_joblet(subtree_index, out_priority))
					return joblet;
			}

			for (uint32_t offset = 1; offset < m_num_subtrees; ++offset)
			{
				const uint32_t other_subtree_index = (subtree_index + offset) % m_num_subtrees;

				if ((spilled_subtree_mask & (1ULL << other_subtree_index)) == 0)
					continue;

				if (joblet_handle_t joblet = try_pop_spilled_joblet(other_subtree_index, out_priority))
					return joblet;
			}

			return nullptr;
		}
	}

	// Reserves a joblet slot at priority in subtree_index for eviction and returns its entry index,
	// or k_invalid_entry_index if none exists. Keeps the free bit clear so the caller can reuse
	// the slot directly. Reads subtree.pending_work_mask directly and does not touch the root mask.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_RESERVE_JOBLET_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::try_reserve_joblet_at_priority(uint32_t priority, uint32_t subtree_index, joblet_handle_t& out_joblet)
	{
		JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");

		subtree_t& subtree = get_subtree(subtree_index);
		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;
		const uint32_t joblet_index_start = subtree_index * joblet_tree_t::k_num_joblets_per_subtree;

		uint64_t tried_leaf_node_mask = 0;
		uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

		while (subtree_pending_work_mask != 0)
		{
			const uint64_t leaf_node_bit_within_subtree = subtree_pending_work_mask & -subtree_pending_work_mask;
			const uint32_t leaf_node_index_within_subtree = std::countr_zero(leaf_node_bit_within_subtree);
			const uint32_t leaf_node_index = leaf_node_index_within_subtree + leaf_node_index_start;

			JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

			leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];
			uint64_t leaf_pending_work_mask = leaf_node.pending_work_mask[priority].load(std::memory_order_acquire);

			while (leaf_pending_work_mask != 0)
			{
				const uint64_t joblet_bit_within_leaf = leaf_pending_work_mask & -leaf_pending_work_mask;
				const uint32_t joblet_index_within_leaf = std::countr_zero(joblet_bit_within_leaf);
				const uint32_t joblet_index = joblet_index_start
					+ leaf_node_index_within_subtree * joblet_tree_t::k_num_joblets_per_leaf_node
					+ joblet_index_within_leaf;

				JOBLET_ASSERT(joblet_index < m_num_joblets, "joblet_index out of range");

				// Reserve one bit with acquire; see docs/details/reservation_memory_order.md
				const uint64_t old_leaf_pending_work_mask = leaf_node.pending_work_mask[priority].fetch_and(
					~joblet_bit_within_leaf, std::memory_order_acquire);

				if ((old_leaf_pending_work_mask & joblet_bit_within_leaf) != 0) [[likely]]
				{
					if (old_leaf_pending_work_mask == joblet_bit_within_leaf) [[unlikely]]
						clear_work_masks(priority, subtree_index, leaf_node, leaf_node_bit_within_subtree);

					out_joblet = m_joblets[joblet_index];
					return joblet_index;
				}

				leaf_pending_work_mask = old_leaf_pending_work_mask;
			}

			// Leaf is empty; clear its bit before we move to the next leaf
			clear_work_masks(priority, subtree_index, leaf_node, leaf_node_bit_within_subtree);

			tried_leaf_node_mask |= leaf_node_bit_within_subtree;
			subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire) & ~tried_leaf_node_mask;
		}

		return joblet_impl::k_invalid_entry_index;
	}

	// Handles overflow when the whole tree is full: evicts the lowest-priority joblet below
	// priority from our own subtree (and spills it), or spills the new joblet directly.
	// Searches only our own subtree: removals are already globally priority-ordered, and remote
	// evictions would contend on foreign leaf lines and would not bring our joblet forward.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::evict_or_spill_joblet(joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index)
	{
		// Scan from lowest priority up to priority + 1 so we displace the least important joblet
		for (uint32_t evicted_priority = k_num_priorities - 1; evicted_priority > priority; --evicted_priority)
		{
			joblet_handle_t evicted_joblet = nullptr;
			const uint32_t joblet_index = try_reserve_joblet_at_priority(evicted_priority, subtree_index, evicted_joblet);

			if (joblet_index == joblet_impl::k_invalid_entry_index)
				continue;

			JOBLET_ASSERT(evicted_joblet != nullptr, "evicted_joblet must not be null");

			// Spill the displaced joblet before we overwrite and publish its slot
			spill_joblet(arg_of(evicted_joblet), evicted_priority, subtree_index);

#if defined(JOBLET_EVICTION_STATS)
			get_subtree(subtree_index).num_evictions.fetch_add(1, std::memory_order_relaxed);
#endif

			return publish_entry_for_add(joblet_index, joblet, priority);
		}

		// No lower-priority joblet exists in our subtree; spill the new joblet
		spill_joblet(joblet, priority, subtree_index);

		if constexpr (settings_t::k_idle_wake)
		{
			// spill_joblet can end on a release store of spill_claim (not a locked RMW), so emit a
			// seq_cst fence before the relaxed idle-mask load on all architectures.
			std::atomic_thread_fence(std::memory_order_seq_cst);
			return joblet_idle_mask_t(m_idle_subtree_mask.mask.load(std::memory_order_relaxed));
		}
	}

	// Hands an about-to-be-released slot directly to a spilled joblet. Returns true if taken
	// (caller skips the slot release), or false if no spilled joblet was popped (e.g. lost claim).
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE bool joblet_tree_t<num_priorities, settings_t>::try_give_entry_to_spilled_joblet(uint32_t subtree_index, uint32_t entry_index)
	{
		uint32_t spilled_priority = 0;
		joblet_handle_t spilled = try_pop_spilled_joblet_anywhere(subtree_index, spilled_priority);

		if (spilled == nullptr)
			return false;

		// See docs/details/template_parameters.md for the cast
		publish_entry(entry_index, arg_of(spilled), uint8_t(spilled_priority));
		return true;
	}

	// Pops a spilled joblet directly for a caller whose descent missed all work masks.
	// Out of line so try_remove_spilled_joblet_on_miss stays frameless and tail-jumps here.
	// See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_spilled_joblet(uint32_t subtree_index)
	{
		uint32_t spilled_priority = 0;
		joblet_handle_t joblet = try_pop_spilled_joblet_anywhere(subtree_index, spilled_priority);

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Clear debug ownership after the pop unlinked this joblet from the drain list
		if (joblet != nullptr)
			address_of(joblet)->m_state.store(joblet_t::k_joblet_not_added, std::memory_order_release);
#endif

		return joblet;
	}

	// Cold spill gate reached by every descent miss. Checks has_spilled_work() and tail-jumps to
	// try_remove_spilled_joblet only when spilled work exists. Kept out of line so try_remove
	// stays frameless. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_spilled_joblet_on_miss(const thread_context_t& context)
	{
		if (!has_spilled_work()) [[likely]]
			return nullptr;

		// Read subtree_index only on the spilled path; must stay a tail jump (see docs/details/descent_and_tail_calls.md)
		return try_remove_spilled_joblet(subtree_index_of(context));
	}

	// Pops the oldest spilled joblet of one priority from subtree_index.
	// Leaves the any-priority spilled bit untouched because other priorities may still hold work.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_pop_spilled_joblet_at_priority(uint32_t subtree_index, uint32_t priority)
	{
		subtree_t& subtree = get_subtree(subtree_index);

		spill_claim_t expected_claim = spill_claim_t::unclaimed;
		if (!subtree.spill_claim.compare_exchange_strong(expected_claim, spill_claim_t::claimed, std::memory_order_acquire, std::memory_order_relaxed))
			return nullptr;

		uint32_t popped_priority = 0;
		joblet_handle_t joblet = pop_claimed_spilled_joblet(subtree, subtree_index, priority, popped_priority);

		subtree.spill_claim.store(spill_claim_t::unclaimed, std::memory_order_release);

		return joblet;
	}

	// Pops a spilled joblet of one priority from our own subtree first, then from any subtree
	// permitted by subtree_mask (a domain mask in multi_domain trees).
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_pop_spilled_joblet_at_priority_anywhere(uint32_t subtree_index, uint32_t priority, uint64_t subtree_mask)
	{
		joblet_handle_t joblet = nullptr;

		if constexpr (k_single_subtree)
		{
			(void)subtree_mask;

			if (get_subtree(subtree_index).num_spilled_by_priority[priority].load(std::memory_order_relaxed) != 0)
				joblet = try_pop_spilled_joblet_at_priority(subtree_index, priority);
		}
		else if constexpr (k_multi_domain)
		{
			// Try our own subtree unconditionally; other subtrees require their domain bit in subtree_mask
			if (test_spilled_domain_bit(priority, subtree_index))
				joblet = try_pop_spilled_joblet_at_priority(subtree_index, priority);

			if (joblet == nullptr)
			{
				visit_spilled_subtrees(priority, subtree_index, subtree_mask, subtree_index,
					[&](uint32_t spilled_subtree_index)
					{
						joblet = try_pop_spilled_joblet_at_priority(spilled_subtree_index, priority);
						return joblet != nullptr;
					});
			}
		}
		else
		{
			const uint64_t spilled_subtree_mask = m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed) & subtree_mask;

			for (uint32_t offset = 0; offset < m_num_subtrees && joblet == nullptr; ++offset)
			{
				const uint32_t other_subtree_index = (subtree_index + offset) % m_num_subtrees;

				if ((spilled_subtree_mask & (1ULL << other_subtree_index)) != 0)
					joblet = try_pop_spilled_joblet_at_priority(other_subtree_index, priority);
			}
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		if (joblet != nullptr)
			address_of(joblet)->m_state.store(joblet_t::k_joblet_not_added, std::memory_order_release);
#endif

		return joblet;
	}
}
