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

// Included only once from joblet_tree.h, after joblet_tree.layout.impl.h

namespace joblet
{
	// Clears this subtree's root work bit when the caller already saw it set. See docs/details/work_mask_invariant.md.
	// Avoids a second acquire load of the shared root line after try_remove already read it.
	// Force-inlined and header-visible so clear_root_work_mask and try_remove_masked stay frameless.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_set_root_work_mask(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		// In multi_domain trees, clear the domain bit and then the top bit if the domain empties. See docs/details/multi_domain_tree.md.
		if constexpr (k_multi_domain)
		{
			clear_domain_work_bit(priority, subtree_index, subtree);
		}
		else
		{
			const uint64_t subtree_index_mask = 1ULL << subtree_index;

			JOBLET_IMPL_COUNT_CASCADE(subtree, num_clear_to_root);

			// Clear our root bit. Pause only when another subtree holds work so single-threaded
			// clears pay no barrier.
			const uint64_t old_root_mask = m_pending_work_mask[priority].mask.fetch_and(~subtree_index_mask, std::memory_order_acq_rel);
			if ((old_root_mask & ~subtree_index_mask) != 0)
				joblet_impl::root_clear_pause();

			// Re-check the subtree mask (acquire) after the clear and restore our root bit if work appeared
			const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);
			if (subtree_pending_work_mask != 0) [[unlikely]]
			{
				m_pending_work_mask[priority].mask.fetch_or(subtree_index_mask, std::memory_order_release);
				joblet_impl::root_clear_pause();
			}
		}
	}

	// Guards clear_set_root_work_mask with a load so callers skip the RMW when the bit is already clear.
	// Takes subtree by reference to avoid a second m_subtrees load on the hot path.
	// Force-inlined and header-visible so clear_work_masks stays frameless.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_root_work_mask(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		if constexpr (k_multi_domain)
		{
			const uint64_t domain_pending_work_mask = get_domain(domain_of(subtree_index)).pending_work_mask[priority].mask.load(std::memory_order_acquire);

			if ((domain_pending_work_mask & (1ULL << local_of(subtree_index))) == 0)
				return;	// Already clear

			clear_domain_work_bit(priority, subtree_index, subtree);
		}
		else
		{
			const uint64_t subtree_index_mask = 1ULL << subtree_index;
			const uint64_t tree_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire);

			if ((tree_pending_work_mask & subtree_index_mask) == 0)
				return;	// Already clear

			clear_set_root_work_mask(priority, subtree_index, subtree);
		}
	}

	// Publishes a subtree bit to its domain mask, and to the top mask when the domain transitions from 0.
	// The old == 0 check uses our own RMW return value (sound under docs/details/work_mask_invariant.md).
	// See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::publish_domain_work_bit(uint32_t priority, uint32_t subtree_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t domain_index = domain_of(subtree_index);

		const uint64_t old_domain_pending_work_mask = get_domain(domain_index).pending_work_mask[priority].mask.fetch_or(1ULL << local_of(subtree_index), std::memory_order_release);

		if (old_domain_pending_work_mask == 0) [[unlikely]]
			m_pending_work_mask[priority].mask.fetch_or(1ULL << domain_index, std::memory_order_release);
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)

	// Unconditionally restores both the domain bit and the top bit after a clear finds work.
	// See docs/details/work_mask_invariant.md and docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::restore_domain_work_bit(uint32_t priority, uint32_t subtree_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t domain_index = domain_of(subtree_index);

		get_domain(domain_index).pending_work_mask[priority].mask.fetch_or(1ULL << local_of(subtree_index), std::memory_order_release);
		m_pending_work_mask[priority].mask.fetch_or(1ULL << domain_index, std::memory_order_release);
	}

	// Clears a subtree's bit in its domain mask, re-checks the subtree, and clears the top bit if the
	// domain mask becomes empty. See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_domain_work_bit(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t domain_index = domain_of(subtree_index);
		const uint64_t local_bit = 1ULL << local_of(subtree_index);

		JOBLET_IMPL_COUNT_CASCADE(subtree, num_clear_to_root);

		const uint64_t old_domain_pending_work_mask = get_domain(domain_index).pending_work_mask[priority].mask.fetch_and(~local_bit, std::memory_order_acq_rel);

		// Re-check the subtree mask; restore both levels because another thread may have cleared the top bit
		if (subtree.pending_work_mask[priority].load(std::memory_order_acquire) != 0) [[unlikely]]
		{
			restore_domain_work_bit(priority, subtree_index);
			return;
		}

		// Clear the top bit when this subtree was the last bit in its domain
		if ((old_domain_pending_work_mask & ~local_bit) == 0)
			clear_top_work_mask(priority, domain_index);
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_top_work_mask(uint32_t priority, uint32_t domain_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint64_t domain_bit = 1ULL << domain_index;

		m_pending_work_mask[priority].mask.fetch_and(~domain_bit, std::memory_order_acq_rel);

		// Re-check the domain mask and restore the top bit if any subtree in the domain gained work
		if (get_domain(domain_index).pending_work_mask[priority].mask.load(std::memory_order_acquire) != 0) [[unlikely]]
			m_pending_work_mask[priority].mask.fetch_or(domain_bit, std::memory_order_release);
	}

	// Clears a leaf bit in its subtree mask, re-checks the leaf, and cascades to the root if empty.
	// See docs/details/work_mask_invariant.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_work_masks(uint32_t priority, uint32_t subtree_index, leaf_t& leaf_node, uint64_t leaf_node_bit_within_subtree)
	{
		subtree_t& subtree = get_subtree(subtree_index);

		const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

		// Skip the RMW if another thread already cleared this leaf bit
		if ((subtree_pending_work_mask & leaf_node_bit_within_subtree) == 0)
			return;

		JOBLET_IMPL_COUNT_CASCADE(subtree, num_clear_to_subtree);

		// Must be an RMW so the clear and concurrent adds share modification order
		const uint64_t old_subtree_pending_work_mask = subtree.pending_work_mask[priority].fetch_and(
			~leaf_node_bit_within_subtree, std::memory_order_acq_rel);
		[[maybe_unused]] const uint64_t new_subtree_pending_work_mask = old_subtree_pending_work_mask & ~leaf_node_bit_within_subtree;

		// Re-check the leaf mask (acquire) after the clear
		const uint64_t leaf_pending_work_mask = leaf_node.pending_work_mask[priority].load(std::memory_order_acquire);
		if (leaf_pending_work_mask != 0) [[unlikely]]
		{
			// Restore the leaf bit in the subtree mask
			subtree.pending_work_mask[priority].fetch_or(leaf_node_bit_within_subtree, std::memory_order_release);

			// Also restore the parent bit(s) unconditionally: our clear above may have emptied the
			// subtree long enough for another thread to clear the root bit. Do not guard this write
			// with a load of the root mask. See docs/details/work_mask_invariant.md and docs/details/multi_domain_tree.md.
			if constexpr (k_multi_domain)
			{
				restore_domain_work_bit(priority, subtree_index);
			}
			else if constexpr (!k_single_subtree)
			{
				const uint64_t subtree_index_mask = 1ULL << subtree_index;
				m_pending_work_mask[priority].mask.fetch_or(subtree_index_mask, std::memory_order_release);
			}

			return;
		}

		// Cascade the clear to the root if this was the last leaf with work in the subtree
		if constexpr (!k_single_subtree)
		{
			if (new_subtree_pending_work_mask == 0) [[unlikely]]
			{
				clear_root_work_mask(priority, subtree_index, subtree);
			}
		}
	}

	// Scans every subtree set in tree_pending_work_mask at one priority, from subtree_lane_mask upward.
	// Force-inlined into try_remove_from_root and the masked walk so both share the same loop.
	// See docs/details/masked_removal.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_root_at_priority(thread_context_t& context, subtree_t* subtrees, uint32_t priority, uint64_t tree_pending_work_mask, uint64_t subtree_lane_mask)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		while (tree_pending_work_mask != 0)
		{
			// Pick the next subtree at or above our lane (wraps to bit 0 if our lane is past the last set bit)
			const uint64_t subtree_bit_within_root = joblet_impl::scan_bit_from(tree_pending_work_mask, subtree_lane_mask);
			const uint32_t subtree_index = std::countr_zero(subtree_bit_within_root);

			// Load the subtree mask here so stale root bits are cleared before we enter the drain
			const uint64_t subtree_pending_work_mask = subtrees[subtree_index].pending_work_mask[priority].load(std::memory_order_acquire);

			if (subtree_pending_work_mask == 0) [[unlikely]]
			{
				// Root bit is stale; clear it here
				clear_root_work_mask(priority, subtree_index, subtrees[subtree_index]);
			}
			else
			{
				// Attempt a bulk steal when armed and the victim is a different subtree with enough leaves.
				// Check subtree_index != context.m_subtree_index here because priority drops reload our
				// own bit into the root mask, which accounts for most hits. See docs/details/bulk_steal.md.
				if constexpr (k_num_leaf_nodes_per_subtree >= joblet_impl::k_bulk_steal_min_leaves)
				{
					if (context.m_bulk_steal_armed != 0 && subtree_index != context.m_subtree_index
						&& joblet_impl::has_at_least_bits(subtree_pending_work_mask, joblet_impl::k_bulk_steal_min_leaves) && !has_spilled_work())
					{
						if (joblet_handle_t joblet = try_bulk_steal_from_subtree(context, subtree_index, priority, subtree_pending_work_mask))
							return joblet;
					}
				}

				// Dispatch to the active drain variant; see docs/details/descent_and_tail_calls.md
				joblet_handle_t drained_joblet;

				if constexpr (settings_t::k_split_drain)
					drained_joblet = try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtrees[subtree_index], subtree_index, priority), subtree_pending_work_mask);
				else
					drained_joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtrees[subtree_index], subtree_index, priority), subtree_pending_work_mask);

				if (drained_joblet != nullptr)
					return drained_joblet;
			}

			// Advance to the next subtree in our local copy of the mask
			tree_pending_work_mask &= ~subtree_bit_within_root;
		}

		return nullptr;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_root(thread_context_t& context, uint32_t start_priority, uint64_t start_root_mask)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		JOBLET_ASSERT(start_priority < k_num_priorities, "start_priority out of range");

		if constexpr (k_multi_domain)
		{
			// Fast path for multi_domain: try the first candidate subtree in the lane's domain directly
			// with minimal live registers, and tail-jump to try_remove_from_domains_slow for all other
			// cases (miss, stale bit, own subtree, or armed bulk steal).
			// The domain mask address stays dependent on start_root_mask; see try_remove_from_domains.
			// See docs/details/multi_domain_tree.md.
			uint32_t lane_domain_index;
			uint32_t lane_local_index;
			decode_bias_lanes(context, lane_domain_index, lane_local_index);

			const uint64_t lane_domain_bit = 1ULL << lane_domain_index;

			if ((start_root_mask & lane_domain_bit) != 0 && context.m_bulk_steal_armed == 0) [[likely]]
			{
				const uint32_t lane_top_index = uint32_t(std::countr_zero(start_root_mask & joblet_impl::lane_and_above_mask(lane_domain_index)));
				const uint64_t domain_pending_work_mask = get_domain(lane_top_index).pending_work_mask[start_priority].mask.load(std::memory_order_acquire);

				if (domain_pending_work_mask != 0) [[likely]]
				{
					const uint64_t local_bit = joblet_impl::scan_bit_from(domain_pending_work_mask, joblet_impl::lane_and_above_mask(lane_local_index));
					const uint32_t subtree_index = first_subtree_of(lane_domain_index) + uint32_t(std::countr_zero(local_bit));

					if (subtree_index != context.m_subtree_index) [[likely]]
					{
						subtree_t& subtree = m_subtrees[subtree_index];
						const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[start_priority].load(std::memory_order_acquire);

						if (subtree_pending_work_mask != 0) [[likely]]
						{
							joblet_handle_t drained_joblet;

							if constexpr (settings_t::k_split_drain)
								drained_joblet = try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, start_priority), subtree_pending_work_mask);
							else
								drained_joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, start_priority), subtree_pending_work_mask);

							if (drained_joblet != nullptr) [[likely]]
								return drained_joblet;
						}
					}
				}
			}

			return try_remove_from_domains_slow(context, start_priority, start_root_mask);
		}
		else
		{
			using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

			uint64_t subtree_lane_mask = joblet_impl::lane_and_above_mask(bias_t::subtree_lane(context.m_descent_bias));

			// Cache m_subtrees locally so the compiler does not reload it across the drain call
			subtree_t* subtrees = m_subtrees;

			// Caller already confirmed higher priorities are empty and cleared our bit from start_root_mask
			uint64_t tree_pending_work_mask = start_root_mask;

			for (uint32_t priority = start_priority; priority < k_num_priorities; ++priority)
			{
				if (joblet_handle_t joblet = try_remove_from_root_at_priority(context, subtrees, priority, tree_pending_work_mask, subtree_lane_mask))
					return joblet;

				const uint32_t next_priority = priority + 1;
				if (next_priority >= k_num_priorities)
					break;

				tree_pending_work_mask = m_pending_work_mask[next_priority].mask.load(std::memory_order_acquire);

				// Below start_priority, start from our own subtree instead of the bias lane: our own
				// subtree was not checked at these priorities and has the best cache locality.
				subtree_lane_mask = joblet_impl::lane_and_above_mask(context.m_subtree_index);
			}

			// Must stay a tail jump; see docs/details/descent_and_tail_calls.md
			return try_remove_spilled_joblet_on_miss(context);
		}
	}

	// Scans domains set in top_mask at one priority and clears stale top or domain bits along the way.
	// Skips excluded_subtree_index if the caller already drained it. See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_domains_at_priority(thread_context_t& context, uint32_t priority,
		uint64_t top_mask, uint32_t lane_domain_index, uint32_t lane_local_index, uint32_t excluded_subtree_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint64_t domain_lane_mask = joblet_impl::lane_and_above_mask(lane_domain_index);

		while (top_mask != 0)
		{
			const uint64_t domain_bit = joblet_impl::scan_bit_from(top_mask, domain_lane_mask);
			const uint32_t domain_index = uint32_t(std::countr_zero(domain_bit));

			top_mask &= ~domain_bit;

			if (domain_index >= m_domain_tables.num_domains) [[unlikely]]
				continue;	// Ignore out-of-range bits from a caller steal mask

			uint64_t domain_pending_work_mask = get_domain(domain_index).pending_work_mask[priority].mask.load(std::memory_order_acquire);

			if (domain_pending_work_mask == 0) [[unlikely]]
			{
				// Top bit is stale; clear it if it is still set. See docs/details/multi_domain_tree.md.
				if ((m_pending_work_mask[priority].mask.load(std::memory_order_relaxed) & domain_bit) != 0)
					clear_top_work_mask(priority, domain_index);

				continue;
			}

			const uint64_t local_lane_mask = joblet_impl::lane_and_above_mask(domain_index == lane_domain_index ? lane_local_index : 0);

			if (joblet_handle_t joblet = try_remove_from_domain_at_priority(context, priority, domain_index, domain_pending_work_mask, local_lane_mask, excluded_subtree_index))
				return joblet;
		}

		return nullptr;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_domain_at_priority(thread_context_t& context, uint32_t priority,
		uint32_t domain_index, uint64_t domain_pending_work_mask, uint64_t local_lane_mask, uint32_t excluded_subtree_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t first_subtree_index = first_subtree_of(domain_index);

		while (domain_pending_work_mask != 0)
		{
			const uint64_t local_bit = joblet_impl::scan_bit_from(domain_pending_work_mask, local_lane_mask);
			const uint32_t subtree_index = first_subtree_index + uint32_t(std::countr_zero(local_bit));

			domain_pending_work_mask &= ~local_bit;

			subtree_t& subtree = m_subtrees[subtree_index];

			// Load the subtree mask here so stale domain bits are cleared before we enter the drain
			const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

			if (subtree_pending_work_mask == 0) [[unlikely]]
			{
				clear_root_work_mask(priority, subtree_index, subtree);
				continue;
			}

			if (subtree_index == excluded_subtree_index)
				continue;	// Caller already drained our own subtree

			// Attempt a bulk steal under the same conditions as single_domain; see docs/details/bulk_steal.md
			if constexpr (k_num_leaf_nodes_per_subtree >= joblet_impl::k_bulk_steal_min_leaves)
			{
				if (context.m_bulk_steal_armed != 0 && subtree_index != context.m_subtree_index
					&& joblet_impl::has_at_least_bits(subtree_pending_work_mask, joblet_impl::k_bulk_steal_min_leaves) && !has_spilled_work())
				{
					if (joblet_handle_t joblet = try_bulk_steal_from_subtree(context, subtree_index, priority, subtree_pending_work_mask))
						return joblet;
				}
			}

			joblet_handle_t drained_joblet;

			if constexpr (settings_t::k_split_drain)
				drained_joblet = try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);
			else
				drained_joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);

			if (drained_joblet != nullptr)
				return drained_joblet;
		}

		return nullptr;
	}

	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_domains_slow(thread_context_t& context, uint32_t start_priority, uint64_t start_top_mask)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		return try_remove_from_domains(context, start_priority, start_top_mask, true);
	}

	// Multi-domain root scan from start_priority downward.
	// Starts at the bias lanes on start_priority (and skips our own subtree if requested) and switches
	// to our own domain and subtree on lower priorities. See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_domains(thread_context_t& context, uint32_t start_priority, uint64_t start_top_mask, bool is_own_subtree_excluded)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t own_subtree_index = context.m_subtree_index;

		uint32_t lane_domain_index;
		uint32_t lane_local_index;
		decode_bias_lanes(context, lane_domain_index, lane_local_index);

		uint32_t excluded_subtree_index = is_own_subtree_excluded ? own_subtree_index : joblet_impl::k_invalid_entry_index;
		uint64_t top_mask = start_top_mask;

		for (uint32_t priority = start_priority; priority < k_num_priorities; ++priority)
		{
			// Try the lane's domain first with the cached lane indices so first_subtree_of and
			// lane_and_above_mask do not wait on top_mask.
			const uint64_t lane_domain_bit = 1ULL << lane_domain_index;

			if ((top_mask & lane_domain_bit) != 0) [[likely]]
			{
				// Keep the domain address dependent on top_mask so the CPU does not speculatively
				// load the shared domain mask when the top bit is clear (costs 6% to 9% on Zen+).
				// See docs/details/multi_domain_tree.md.
				const uint32_t lane_top_index = uint32_t(std::countr_zero(top_mask & joblet_impl::lane_and_above_mask(lane_domain_index)));

				top_mask &= ~lane_domain_bit;

				const uint64_t lane_domain_pending_work_mask = get_domain(lane_top_index).pending_work_mask[priority].mask.load(std::memory_order_acquire);

				if (lane_domain_pending_work_mask != 0) [[likely]]
				{
					if (joblet_handle_t joblet = try_remove_from_domain_at_priority(context, priority, lane_domain_index, lane_domain_pending_work_mask,
						joblet_impl::lane_and_above_mask(lane_local_index), excluded_subtree_index))
						return joblet;
				}
				else if ((m_pending_work_mask[priority].mask.load(std::memory_order_relaxed) & lane_domain_bit) != 0)
				{
					// Top bit is stale; see docs/details/multi_domain_tree.md
					clear_top_work_mask(priority, lane_domain_index);
				}
			}

			if (joblet_handle_t joblet = try_remove_from_domains_at_priority(context, priority, top_mask, lane_domain_index, lane_local_index, excluded_subtree_index))
				return joblet;

			const uint32_t next_priority = priority + 1;
			if (next_priority >= k_num_priorities)
				break;

			top_mask = m_pending_work_mask[next_priority].mask.load(std::memory_order_acquire);

			// Below start_priority, scan from our own domain and subtree and include our own subtree
			lane_domain_index = domain_of(own_subtree_index);
			lane_local_index = local_of(own_subtree_index);
			excluded_subtree_index = joblet_impl::k_invalid_entry_index;
		}

		// Must stay a tail jump; see docs/details/descent_and_tail_calls.md
		return try_remove_spilled_joblet_on_miss(context);
	}

	// Loads the top mask for a masked multi_domain removal after the caller saw our subtree empty.
	// Clears stale domain/subtree bits and keeps our own domain bit only if another subtree in our
	// domain holds work.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint64_t joblet_tree_t<num_priorities, settings_t>::load_other_domains_mask(uint32_t priority, uint32_t subtree_index, const subtree_t& subtree)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint64_t top_pending_work_mask = m_pending_work_mask[priority].mask.load(std::memory_order_acquire);

		const uint32_t own_domain_index = domain_of(subtree_index);
		const uint64_t own_domain_bit = 1ULL << own_domain_index;

		if ((top_pending_work_mask & own_domain_bit) == 0)
			return top_pending_work_mask;

		const uint64_t domain_pending_work_mask = get_domain(own_domain_index).pending_work_mask[priority].mask.load(std::memory_order_acquire);

		if (domain_pending_work_mask == 0) [[unlikely]]
		{
			clear_top_work_mask(priority, own_domain_index);
			return top_pending_work_mask & ~own_domain_bit;
		}

		const uint64_t own_local_bit = 1ULL << local_of(subtree_index);

		if ((domain_pending_work_mask & own_local_bit) != 0) [[unlikely]]
			clear_domain_work_bit(priority, subtree_index, subtree);

		if ((domain_pending_work_mask & ~own_local_bit) != 0)
			return top_pending_work_mask;

		return top_pending_work_mask & ~own_domain_bit;
	}

	// Fallback scan for single_subtree trees when the local drain misses (for example, on a stale
	// bit left by k_defer_cached_leaf_clear). Walks lower priorities so a thread does not miss
	// pending work before it parks. Out of line so callers keep no stack frame.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_priorities(thread_context_t& context, uint32_t start_priority)
		requires (joblet_impl::k_is_single_subtree<settings_t>)
	{
		subtree_t& subtree = get_subtree(0);

		for (uint32_t priority = start_priority; priority < k_num_priorities; ++priority)
		{
			const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(std::memory_order_acquire);

			if (subtree_pending_work_mask == 0)
				continue;

			// Dispatch to the active drain variant; see docs/details/descent_and_tail_calls.md
			joblet_handle_t drained_joblet;

			if constexpr (settings_t::k_split_drain)
				drained_joblet = try_remove_from_subtree_at_priority(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, 0, priority), subtree_pending_work_mask);
			else
				drained_joblet = try_remove_from_subtree_at_priority_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, 0, priority), subtree_pending_work_mask);

			if (drained_joblet != nullptr)
				return drained_joblet;
		}

		// Must stay a tail jump; see docs/details/descent_and_tail_calls.md
		return try_remove_spilled_joblet_on_miss(context);
	}

	// Cold tail-called helper for single_domain trees when our subtree is empty under a set root bit.
	// Clears the stale root bit, then enters the root scan or restarts the local walk.
	// Kept out of line so try_remove stays frameless without register spills on Win64.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::clear_root_work_mask_and_retry(thread_context_t& context, uint32_t priority, uint32_t subtree_index)
		requires (!joblet_impl::k_is_single_subtree<settings_t> && !joblet_impl::k_is_multi_domain<settings_t>)
	{
		subtree_t& subtree = m_subtrees[subtree_index];
		clear_set_root_work_mask(priority, subtree_index, subtree);

		const uint64_t tree_pending_work_mask = m_pending_work_mask[priority].mask.load(k_priority_walk_order);
		const uint64_t other_subtrees_pending_work_mask = tree_pending_work_mask & ~(1ULL << subtree_index);

		if (other_subtrees_pending_work_mask != 0) [[unlikely]]
			return try_remove_from_root(context, priority, other_subtrees_pending_work_mask);

		return try_remove_from_subtree(context, subtree_index);
	}
#endif

	// One step of the priority walk, instantiated once per priority so every compiler (MSVC too)
	// unrolls the walk and gives each priority its own branch targets and immediate offsets.
	template<uint32_t num_priorities, class settings_t>
	template<uint32_t priority>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_subtree_step(thread_context_t& context, subtree_t& subtree, uint32_t subtree_index)
	{
		const uint64_t subtree_pending_work_mask = subtree.pending_work_mask[priority].load(k_priority_walk_order);

		if (subtree_pending_work_mask != 0) [[unlikely]]
		{
			if constexpr (settings_t::k_relaxed_priority_walk)
			{
				// Pair the relaxed walk load with the release publish before we enter the drain.
				// Misses and root-scan hand-overs skip this fence because the root scan loads
				// each candidate subtree mask with acquire.
				std::atomic_thread_fence(std::memory_order_acquire);
			}

			// Hand the priority and non-empty subtree mask to the drain. Must stay a tail jump
			// so try_remove stays frameless. See docs/details/descent_and_tail_calls.md.
			if constexpr (settings_t::k_split_drain)
				return drain_local(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);
			else
				return drain_local_unsplit(context, JOBLET_IMPL_DESCENT_TARGET_ARGS(subtree, subtree_index, priority), subtree_pending_work_mask);
		}

		// Our subtree has no work at this priority; check other subtrees unless this is single_subtree
		if constexpr (k_multi_domain)
		{
			// Any set top bit may belong to another subtree in our domain; the root scan resolves
			// stale bits and skips our own subtree. Must stay a tail jump; see docs/details/multi_domain_tree.md and docs/details/descent_and_tail_calls.md.
			const uint64_t top_pending_work_mask = m_pending_work_mask[priority].mask.load(k_priority_walk_order);

			if (top_pending_work_mask != 0) [[unlikely]]
				return try_remove_from_root(context, priority, top_pending_work_mask);
		}
		else if constexpr (!k_single_subtree)
		{
			const uint64_t tree_pending_work_mask = m_pending_work_mask[priority].mask.load(k_priority_walk_order);

			// Fast-skip empty root masks so the fall-through does not compute our bit or its complement
			if (tree_pending_work_mask != 0) [[unlikely]]
			{
				const uint64_t subtree_index_mask = 1ULL << subtree_index;

				if ((tree_pending_work_mask & subtree_index_mask) != 0) [[unlikely]]
				{
					// Root bit is stale; clear it via a cold tail jump to keep try_remove frameless
					return clear_root_work_mask_and_retry(context, priority, subtree_index);
				}

				const uint64_t other_subtrees_pending_work_mask = tree_pending_work_mask & ~subtree_index_mask;
				if (other_subtrees_pending_work_mask != 0) [[unlikely]]
				{
					// Work exists in another subtree at this priority. Hand the mask (minus our bit)
					// to the root scan. Must stay a tail jump; see docs/details/descent_and_tail_calls.md.
					return try_remove_from_root(context, priority, other_subtrees_pending_work_mask);
				}
			}
		}

		if constexpr (priority + 1 < k_num_priorities)
		{
			return try_remove_from_subtree_step<priority + 1>(context, subtree, subtree_index);
		}
		else
		{
			// All priorities read empty across the tree, so skip the root scan and check spill lists.
			// Must stay a tail jump; see docs/details/descent_and_tail_calls.md.
			return try_remove_spilled_joblet_on_miss(context);
		}
	}

	// Force-inlined into try_remove so both form a single frameless leaf function
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove_from_subtree(thread_context_t& context, uint32_t subtree_index)
	{
		subtree_t& subtree = get_subtree(subtree_index);

		return try_remove_from_subtree_step<0>(context, subtree, subtree_index);
	}

	template<uint32_t num_priorities, class settings_t>
	inline joblet_impl::joblet_handle_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::try_remove(thread_context_t& context)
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

		// Periodically serve a lower priority via a tail jump so try_remove stays frameless.
		// See docs/details/starved_removal.md.
		if constexpr (settings_t::k_starved_removal_period != 0)
		{
			if (--context.m_starved_removal.countdown == 0) [[unlikely]]
				return try_remove_starved(context);
		}

		const uint32_t subtree_index = subtree_index_of(context);

		JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");

		// Descend by our own subtree index to keep cache locality.
		// try_remove_from_subtree hands over to the root scan directly if higher-priority work
		// exists elsewhere, or to spill lists if every priority reads empty.
		return try_remove_from_subtree(context, subtree_index);
	}

	template<uint32_t num_priorities, class settings_t>
	inline bool joblet_tree_t<num_priorities, settings_t>::contains(uint32_t priority_mask) const
	{
		uint32_t remaining = priority_mask & k_all_priorities_mask;

		// Relaxed loads suffice: this query orders no data, and any subsequent removal or boost
		// synchronizes on its own.
		if constexpr (k_single_subtree)
		{
			const subtree_t& subtree = get_subtree(0);

			while (remaining != 0)
			{
				const uint32_t priority = uint32_t(std::countr_zero(remaining));
				remaining &= remaining - 1;

				if (subtree.pending_work_mask[priority].load(std::memory_order_relaxed) != 0)
					return true;

				if (subtree.num_spilled_by_priority[priority].load(std::memory_order_relaxed) != 0)
					return true;
			}

			return false;
		}
		else
		{
			while (remaining != 0)
			{
				const uint32_t priority = uint32_t(std::countr_zero(remaining));
				remaining &= remaining - 1;

				if (m_pending_work_mask[priority].mask.load(std::memory_order_relaxed) != 0)
					return true;

				// Check spilled masks too because spilled joblets set no work mask bit
				if (m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed) != 0)
					return true;
			}

			return false;
		}
	}

	template<uint32_t num_priorities, class settings_t>
	inline bool joblet_tree_t<num_priorities, settings_t>::empty() const
	{
		// Relaxed loads suffice: this query orders no data, and any subsequent removal or boost
		// synchronizes on its own. Check pending work masks first so a non-empty tree exits
		// without touching the spilled line; then combine all spilled masks with one branch.
		if constexpr (k_single_subtree)
		{
			const subtree_t& subtree = get_subtree(0);

			JOBLET_FORCE_UNROLL(k_max_priorities)
			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				if (subtree.pending_work_mask[priority].load(std::memory_order_relaxed) != 0)
					return false;
			}

			uint32_t spilled = 0;
			JOBLET_FORCE_UNROLL(k_max_priorities)
			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
				spilled |= subtree.num_spilled_by_priority[priority].load(std::memory_order_relaxed);

			return spilled == 0;
		}
		else
		{
			JOBLET_FORCE_UNROLL(k_max_priorities)
			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				if (m_pending_work_mask[priority].mask.load(std::memory_order_relaxed) != 0)
					return false;
			}

			// All per-priority spilled masks share one cache line, so OR them before one branch.
			uint64_t spilled = 0;
			JOBLET_FORCE_UNROLL(k_max_priorities)
			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
				spilled |= m_spilled_subtree_mask_by_priority[priority].load(std::memory_order_relaxed);

			return spilled == 0;
		}
	}

	template<uint32_t num_priorities, class settings_t>
	inline bool joblet_tree_t<num_priorities, settings_t>::contains_below(uint32_t priority) const
	{
		JOBLET_ASSERT(priority <= k_num_priorities, "priority out of range");

		// Relaxed loads suffice: this query orders no data, and any subsequent removal or boost
		// synchronizes on its own.
		if constexpr (k_single_subtree)
		{
			const subtree_t& subtree = get_subtree(0);

			for (uint32_t more_important_priority = 0; more_important_priority < priority; ++more_important_priority)
			{
				if (subtree.pending_work_mask[more_important_priority].load(std::memory_order_relaxed) != 0)
					return true;

				if (subtree.num_spilled_by_priority[more_important_priority].load(std::memory_order_relaxed) != 0)
					return true;
			}

			return false;
		}
		else
		{
			for (uint32_t more_important_priority = 0; more_important_priority < priority; ++more_important_priority)
			{
				if (m_pending_work_mask[more_important_priority].mask.load(std::memory_order_relaxed) != 0)
					return true;

				// Check spilled masks too because spilled joblets set no work mask bit
				if (m_spilled_subtree_mask_by_priority[more_important_priority].load(std::memory_order_relaxed) != 0)
					return true;
			}

			return false;
		}
	}
}
