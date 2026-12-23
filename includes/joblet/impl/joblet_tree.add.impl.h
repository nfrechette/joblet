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

// Included only once from joblet_tree.h, after joblet_tree.drain.impl.h

// Entry allocation, free-entry cache, free subtree mask, idle-wake helpers, and add paths.
// See docs/details/free_entry_cache.md and docs/details/free_mask_invariant.md.


namespace joblet
{
#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	// Clears a full leaf's bit in free_leaf_mask and re-checks the leaf.
	// Does not cascade up to m_free_subtree_mask (only the borrow scan clears that mask), but a
	// restore cascades through publish_free_leaf because our clear may have emptied free_leaf_mask.
	// See docs/details/work_mask_invariant.md, and docs/details/free_mask_invariant.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_free_leaf_mask(subtree_t& subtree, const leaf_t& leaf_node, uint64_t leaf_node_bit_within_subtree)
	{
		const uint64_t free_leaf_mask = subtree.free_leaf_mask.load(std::memory_order_acquire);

		// Skip the RMW if another thread already cleared this bit
		if ((free_leaf_mask & leaf_node_bit_within_subtree) == 0)
			return;

		// Use acq_rel so this RMW orders in modification order with publish_free_leaf (release)
		// and makes any concurrent free_joblet_mask write visible to the re-check below.
		subtree.free_leaf_mask.fetch_and(~leaf_node_bit_within_subtree, std::memory_order_acq_rel);

		// Re-check the leaf free mask and restore the bit if an entry was freed during the clear
		if (leaf_node.free_joblet_mask.load(std::memory_order_acquire) != 0) [[unlikely]]
		{
			publish_free_leaf(subtree, k_single_subtree ? 0 : uint32_t(&subtree - m_subtrees), leaf_node_bit_within_subtree);
		}
	}

	// Sets a leaf bit in free_leaf_mask and cascades to m_free_subtree_mask (or domain masks) when
	// free_leaf_mask transitions from 0. See docs/details/free_mask_invariant.md and docs/details/work_mask_invariant.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::publish_free_leaf(subtree_t& subtree, [[maybe_unused]] uint32_t subtree_index, uint64_t leaf_node_bit_within_subtree)
	{
		if constexpr (k_single_subtree)
		{
			subtree.free_leaf_mask.fetch_or(leaf_node_bit_within_subtree, std::memory_order_release);
		}
		else
		{
			const uint64_t old_free_leaf_mask = subtree.free_leaf_mask.fetch_or(leaf_node_bit_within_subtree, std::memory_order_release);

			if (old_free_leaf_mask == 0) [[unlikely]]
			{
				if constexpr (k_multi_domain)
					publish_domain_free_bit(subtree_index);
				else
					m_free_subtree_mask.fetch_or(1ULL << subtree_index, std::memory_order_release);
			}
		}
	}

	// Sets a subtree's free bit in its domain and cascades to the top free mask when the domain
	// transitions from 0. See docs/details/multi_domain_tree.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::publish_domain_free_bit(uint32_t subtree_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t domain_index = domain_of(subtree_index);

		const uint64_t old_free_subtree_mask = get_domain(domain_index).free_subtree_mask.fetch_or(1ULL << local_of(subtree_index), std::memory_order_release);

		if (old_free_subtree_mask == 0) [[unlikely]]
			m_free_subtree_mask.fetch_or(1ULL << domain_index, std::memory_order_release);
	}

	// Clears a domain's bit in the top free mask and restores it if the domain regained a free subtree
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_free_top_mask(uint32_t domain_index)
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint64_t domain_bit = 1ULL << domain_index;

		m_free_subtree_mask.fetch_and(~domain_bit, std::memory_order_acq_rel);

		if (get_domain(domain_index).free_subtree_mask.load(std::memory_order_acquire) != 0) [[unlikely]]
			m_free_subtree_mask.fetch_or(domain_bit, std::memory_order_release);
	}

	// Returns true if another domain or another subtree in our domain may hold a free entry (relaxed hint)
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE bool joblet_tree_t<num_priorities, settings_t>::has_free_subtree_other_than(uint32_t subtree_index) const
		requires (joblet_impl::k_is_multi_domain<settings_t>)
	{
		const uint32_t domain_index = domain_of(subtree_index);

		if ((m_free_subtree_mask.load(std::memory_order_relaxed) & ~(1ULL << domain_index)) != 0)
			return true;

		return (get_domain(domain_index).free_subtree_mask.load(std::memory_order_relaxed) & ~(1ULL << local_of(subtree_index))) != 0;
	}

	// Clears a full lender subtree's bit in m_free_subtree_mask (or its domain mask) and re-checks
	// free_leaf_mask. See docs/details/free_mask_invariant.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::clear_free_subtree_mask(uint32_t subtree_index)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		if constexpr (k_multi_domain)
		{
			const uint32_t domain_index = domain_of(subtree_index);
			const uint64_t local_bit = 1ULL << local_of(subtree_index);

			const uint64_t old_free_subtree_mask = get_domain(domain_index).free_subtree_mask.fetch_and(~local_bit, std::memory_order_acq_rel);

			// Re-check free_leaf_mask; restore both domain and top bits if a leaf became free
			if (m_subtrees[subtree_index].free_leaf_mask.load(std::memory_order_acquire) != 0) [[unlikely]]
			{
				publish_domain_free_bit(subtree_index);
				return;
			}

			if ((old_free_subtree_mask & ~local_bit) == 0)
				clear_free_top_mask(domain_index);
		}
		else
		{
			const uint64_t subtree_bit = 1ULL << subtree_index;

			m_free_subtree_mask.fetch_and(~subtree_bit, std::memory_order_acq_rel);

			// Re-check free_leaf_mask and restore our bit if a leaf became free
			if (m_subtrees[subtree_index].free_leaf_mask.load(std::memory_order_acquire) != 0) [[unlikely]]
				m_free_subtree_mask.fetch_or(subtree_bit, std::memory_order_release);
		}
	}

	// Reserves one free entry from leaf_node. Returns false if the leaf is full.
	// Deliberately does not clear free_leaf_mask when it takes the last slot: an active set near a
	// leaf boundary would otherwise clear and restore the subtree line on every add-remove pair.
	// Callers clear the bit only when a scan hits a full leaf. See docs/details/reservation_memory_order.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE bool joblet_tree_t<num_priorities, settings_t>::try_reserve_free_entry(leaf_t& leaf_node, uint64_t joblet_lane_mask, uint32_t& out_joblet_index_within_leaf)
	{
		uint64_t free_joblet_mask = leaf_node.free_joblet_mask.load(std::memory_order_acquire);

		while (free_joblet_mask != 0) [[likely]]
		{
			const uint64_t joblet_bit_within_leaf = joblet_impl::scan_bit_from(free_joblet_mask, joblet_lane_mask);

			// Clear one free bit with acquire; see docs/details/reservation_memory_order.md
			const uint64_t old_free_joblet_mask = leaf_node.free_joblet_mask.fetch_and(
				~joblet_bit_within_leaf, std::memory_order_acquire);

			if ((old_free_joblet_mask & joblet_bit_within_leaf) != 0) [[likely]]
			{
				out_joblet_index_within_leaf = std::countr_zero(joblet_bit_within_leaf);
				return true;
			}

			// Another thread won this slot; retry against the returned mask
			free_joblet_mask = old_free_joblet_mask;
		}

		return false;
	}
#endif

	// Reserves up to num_wanted free entries from leaf_node in as few RMWs as possible.
	// Keeps partial wins under contention and retries for the remainder against the returned mask.
	// Does not clear free_leaf_mask when it empties the leaf; callers clear it when a leaf returns 0.
	// See docs/details/reservation_memory_order.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint64_t joblet_tree_t<num_priorities, settings_t>::try_reserve_free_entries(leaf_t& leaf_node, uint64_t joblet_lane_mask, uint32_t num_wanted)
	{
		uint64_t free_joblet_mask = leaf_node.free_joblet_mask.load(std::memory_order_acquire);
		uint64_t reserved_mask = 0;

		while (free_joblet_mask != 0 && num_wanted != 0)
		{
			const uint64_t wanted_mask = joblet_impl::scan_bits_from(free_joblet_mask, joblet_lane_mask, num_wanted);

			// Reserve the run with acquire; see docs/details/reservation_memory_order.md
			const uint64_t old_free_joblet_mask = leaf_node.free_joblet_mask.fetch_and(
				~wanted_mask, std::memory_order_acquire);

			const uint64_t won_mask = old_free_joblet_mask & wanted_mask;

			reserved_mask |= won_mask;
			num_wanted -= uint32_t(std::popcount(won_mask));

			// Remove both the bits we won and the bits we lost before the next pass
			free_joblet_mask = old_free_joblet_mask & ~wanted_mask;
		}

		return reserved_mask;
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	// Scans a subtree's free_leaf_mask for one free entry and skips leaves in tried_leaf_node_mask.
	// Clears stale free_leaf_mask bits for full leaves encountered along the way.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE bool joblet_tree_t<num_priorities, settings_t>::try_allocate_entry_by_scan(uint32_t subtree_index, uint32_t leaf_lane, uint64_t joblet_lane_mask, uint64_t tried_leaf_node_mask, uint32_t& out_joblet_index)
	{
		subtree_t& subtree = get_subtree(subtree_index);

		const uint32_t joblet_index_start = subtree_index * joblet_tree_t::k_num_joblets_per_subtree;
		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;

		const uint64_t leaf_lane_mask = joblet_impl::lane_and_above_mask(leaf_lane);

		uint64_t free_leaf_mask = subtree.free_leaf_mask.load(std::memory_order_acquire) & ~tried_leaf_node_mask;

		while (free_leaf_mask != 0)
		{
			const uint64_t leaf_node_bit_within_subtree = joblet_impl::scan_bit_from(free_leaf_mask, leaf_lane_mask);
			const uint32_t leaf_node_index_within_subtree = std::countr_zero(leaf_node_bit_within_subtree);
			const uint32_t leaf_node_index = leaf_node_index_within_subtree + leaf_node_index_start;

			JOBLET_ASSERT(leaf_node_index_within_subtree < joblet_tree_t::k_num_leaf_nodes_per_subtree, "leaf_node_index_within_subtree out of range");
			JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

			leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

			uint32_t joblet_index_within_leaf;
			if (try_reserve_free_entry(leaf_node, joblet_lane_mask, joblet_index_within_leaf))
			{
				out_joblet_index = joblet_index_start
					+ (leaf_node_index_within_subtree * joblet_tree_t::k_num_joblets_per_leaf_node)
					+ joblet_index_within_leaf;
				return true;
			}

			// Leaf is full; clear its bit so future scans skip it
			clear_free_leaf_mask(subtree, leaf_node, leaf_node_bit_within_subtree);

			tried_leaf_node_mask |= leaf_node_bit_within_subtree;
			free_leaf_mask = subtree.free_leaf_mask.load(std::memory_order_acquire) & ~tried_leaf_node_mask;
		}

		return false;
	}

	// Scans a subtree's free_leaf_mask for a run of up to num_wanted free entries in one leaf.
	// Updates tried_leaf_node_mask in place so a batch loop does not revisit full leaves.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint64_t joblet_tree_t<num_priorities, settings_t>::try_reserve_free_entries_by_scan(uint32_t subtree_index, uint32_t leaf_lane, uint64_t joblet_lane_mask, uint32_t num_wanted, uint64_t& tried_leaf_node_mask, uint32_t& out_leaf_node_index)
	{
		subtree_t& subtree = get_subtree(subtree_index);

		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;

		const uint64_t leaf_lane_mask = joblet_impl::lane_and_above_mask(leaf_lane);

		uint64_t free_leaf_mask = subtree.free_leaf_mask.load(std::memory_order_acquire) & ~tried_leaf_node_mask;

		while (free_leaf_mask != 0)
		{
			const uint64_t leaf_node_bit_within_subtree = joblet_impl::scan_bit_from(free_leaf_mask, leaf_lane_mask);
			const uint32_t leaf_node_index_within_subtree = std::countr_zero(leaf_node_bit_within_subtree);
			const uint32_t leaf_node_index = leaf_node_index_within_subtree + leaf_node_index_start;

			JOBLET_ASSERT(leaf_node_index_within_subtree < joblet_tree_t::k_num_leaf_nodes_per_subtree, "leaf_node_index_within_subtree out of range");
			JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

			leaf_t& leaf_node = m_leaf_nodes[leaf_node_index];

			const uint64_t reserved_mask = try_reserve_free_entries(leaf_node, joblet_lane_mask, num_wanted);

			if (reserved_mask != 0)
			{
				out_leaf_node_index = leaf_node_index;
				return reserved_mask;
			}

			// Leaf is full; clear its bit so future scans skip it
			clear_free_leaf_mask(subtree, leaf_node, leaf_node_bit_within_subtree);

			tried_leaf_node_mask |= leaf_node_bit_within_subtree;
			free_leaf_mask = subtree.free_leaf_mask.load(std::memory_order_acquire) & ~tried_leaf_node_mask;
		}

		return 0;
	}

	// Allocates one free entry from subtree_index. Probes the allocation-hint leaf directly to skip
	// a subtree mask load on the common path, then falls back to try_allocate_entry_by_scan.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE bool joblet_tree_t<num_priorities, settings_t>::try_allocate_entry(uint32_t subtree_index, uint32_t allocation_hint, uint32_t& out_joblet_index)
	{
		const uint32_t joblet_index_start = subtree_index * joblet_tree_t::k_num_joblets_per_subtree;
		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		const uint32_t leaf_lane = bias_t::leaf_lane(allocation_hint);
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(allocation_hint));

		JOBLET_ASSERT(leaf_lane < joblet_tree_t::k_num_leaf_nodes_per_subtree, "leaf_lane out of range");
		JOBLET_ASSERT(leaf_node_index_start + leaf_lane < m_num_leaf_nodes, "leaf_node_index out of range");

		// Probe the hint leaf directly and do not load free_leaf_mask
		leaf_t& hint_leaf_node = m_leaf_nodes[leaf_node_index_start + leaf_lane];

		uint32_t joblet_index_within_leaf;
		if (try_reserve_free_entry(hint_leaf_node, joblet_lane_mask, joblet_index_within_leaf)) [[likely]]
		{
			out_joblet_index = joblet_index_start
				+ (leaf_lane * joblet_tree_t::k_num_joblets_per_leaf_node)
				+ joblet_index_within_leaf;
			return true;
		}

		// Hint leaf is full; clear its bit and scan the other leaves
		const uint64_t hint_leaf_node_bit_within_subtree = 1ULL << leaf_lane;

		clear_free_leaf_mask(get_subtree(subtree_index), hint_leaf_node, hint_leaf_node_bit_within_subtree);

		return try_allocate_entry_by_scan(subtree_index, leaf_lane, joblet_lane_mask,
			hint_leaf_node_bit_within_subtree, out_joblet_index);
	}

	// Borrows a free entry from another subtree via m_free_subtree_mask, or returns
	// k_invalid_entry_index if the whole tree is full. See docs/details/free_mask_invariant.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::try_borrow_free_entry(uint32_t subtree_index, uint32_t allocation_hint)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		const uint32_t leaf_lane = bias_t::leaf_lane(allocation_hint);
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(allocation_hint));

		// In multi_domain trees, check sibling subtrees in our own domain before other domains. See docs/details/multi_domain_tree.md.
		if constexpr (k_multi_domain)
		{
			const uint32_t own_domain_index = domain_of(subtree_index);
			const uint64_t domain_lane_mask = joblet_impl::lane_and_above_mask(own_domain_index);

			uint64_t tried_domain_mask = 0;
			uint32_t domain_index = own_domain_index;

			while (true)
			{
				const bool is_own_domain = domain_index == own_domain_index;
				const uint32_t local_lane = is_own_domain ? local_of(subtree_index) : 0;
				const uint64_t local_lane_mask = joblet_impl::lane_and_above_mask(local_lane);
				const uint32_t first_subtree_index = first_subtree_of(domain_index);

				domain_t& domain = get_domain(domain_index);

				uint64_t tried_local_mask = is_own_domain ? (1ULL << local_lane) : 0;
				uint64_t lender_mask = domain.free_subtree_mask.load(std::memory_order_relaxed) & ~tried_local_mask;

				while (lender_mask != 0)
				{
					const uint64_t lender_local_bit = joblet_impl::scan_bit_from(lender_mask, local_lane_mask);
					const uint32_t lender_subtree_index = first_subtree_index + uint32_t(std::countr_zero(lender_local_bit));

					JOBLET_ASSERT(lender_subtree_index < m_num_subtrees, "lender_subtree_index out of range");

					uint32_t joblet_index;
					if (try_allocate_entry_by_scan(lender_subtree_index, leaf_lane, joblet_lane_mask, 0, joblet_index))
						return joblet_index;

					// Lender is full; clear its domain bit (and top bit if domain empties)
					clear_free_subtree_mask(lender_subtree_index);

					tried_local_mask |= lender_local_bit;
					lender_mask = domain.free_subtree_mask.load(std::memory_order_relaxed) & ~tried_local_mask;
				}

				const uint64_t domain_bit = 1ULL << domain_index;

				// Clear a stale top bit if another domain's free_subtree_mask is empty
				if (!is_own_domain && domain.free_subtree_mask.load(std::memory_order_relaxed) == 0
					&& (m_free_subtree_mask.load(std::memory_order_relaxed) & domain_bit) != 0)
					clear_free_top_mask(domain_index);

				tried_domain_mask |= domain_bit;

				const uint64_t lender_domain_mask = m_free_subtree_mask.load(std::memory_order_relaxed) & ~tried_domain_mask;

				if (lender_domain_mask == 0)
					return joblet_impl::k_invalid_entry_index;

				domain_index = uint32_t(std::countr_zero(joblet_impl::scan_bit_from(lender_domain_mask, domain_lane_mask)));

				if (domain_index >= m_domain_tables.num_domains) [[unlikely]]
					return joblet_impl::k_invalid_entry_index;
			}
		}
		else
		{
			// Scan lenders from one past our own subtree and wrap
			const uint64_t subtree_lane_mask = joblet_impl::lane_and_above_mask(subtree_index);

			uint64_t tried_subtree_mask = 1ULL << subtree_index;
			uint64_t lender_mask = m_free_subtree_mask.load(std::memory_order_relaxed) & ~tried_subtree_mask;

			while (lender_mask != 0)
			{
				const uint64_t lender_subtree_bit = joblet_impl::scan_bit_from(lender_mask, subtree_lane_mask);
				const uint32_t lender_subtree_index = std::countr_zero(lender_subtree_bit);

				JOBLET_ASSERT(lender_subtree_index < m_num_subtrees, "lender_subtree_index out of range");

				uint32_t joblet_index;
				if (try_allocate_entry_by_scan(lender_subtree_index, leaf_lane, joblet_lane_mask, 0, joblet_index))
					return joblet_index;

				// Lender is full; clear its bit so future borrows skip it
				clear_free_subtree_mask(lender_subtree_index);

				tried_subtree_mask |= lender_subtree_bit;
				lender_mask = m_free_subtree_mask.load(std::memory_order_relaxed) & ~tried_subtree_mask;
			}

			return joblet_impl::k_invalid_entry_index;
		}
	}

	// Moves the release cache into the empty add cache and spends one entry, if the release cache
	// holds a leaf of our own subtree. Costs no atomics and runs ahead of has_spilled_work()
	// because it takes no new entries from the tree. See docs/details/free_entry_cache.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE bool joblet_tree_t<num_priorities, settings_t>::try_take_release_cache_entry(thread_context_t& context, uint32_t subtree_index, uint32_t& out_joblet_index)
		requires (settings_t::k_free_entry_release_cache)
	{
		JOBLET_ASSERT(context.m_cached_entry_mask == 0, "cached entry mask must be empty before refill");

		const uint64_t release_entry_mask = context.m_release_entry_mask.value;

		if (release_entry_mask == 0)
			return false;

		uint32_t release_leaf_node_index;

		if constexpr (settings_t::k_free_entry_cache_by_pointer)
			release_leaf_node_index = leaf_node_index_of(context.m_release_leaf_node.value);
		else
			release_leaf_node_index = context.m_release_leaf_node_index.value;

		// Only adopt leaves from our own subtree so adds preserve subtree locality
		if ((release_leaf_node_index / joblet_tree_t::k_num_leaf_nodes_per_subtree) != subtree_index)
			return false;

		const uint64_t transferred_bit = release_entry_mask & -release_entry_mask;

		context.m_cached_leaf_node_index = release_leaf_node_index;
		context.m_cached_leaf_node = context.m_release_leaf_node.value;
		context.m_cached_leaf_joblets = m_joblets + (release_leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node);
		context.m_cached_entry_mask = release_entry_mask ^ transferred_bit;

		if constexpr (!settings_t::k_free_entry_cache_by_pointer)
			context.m_release_leaf_node_index.value = thread_context_t::k_no_cached_leaf_node;

		context.m_release_leaf_node.value = nullptr;
		context.m_release_entry_mask.value = 0;

		out_joblet_index = (release_leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node)
			+ uint32_t(std::countr_zero(transferred_bit));

		return true;
	}

	// Refills the empty add cache with up to k_num_cached_free_entries from our subtree and returns
	// one entry. Takes a bounded run instead of a full leaf so it avoids clear_free_leaf_mask
	// on every refill. See docs/details/free_entry_cache.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE bool joblet_tree_t<num_priorities, settings_t>::try_refill_free_entry_cache(thread_context_t& context, uint32_t subtree_index, uint32_t& out_joblet_index)
	{
		JOBLET_ASSERT(context.m_cached_entry_mask == 0, "cached entry mask must be empty before refill");

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		// Probe the hint leaf directly before we scan free_leaf_mask
		const uint32_t leaf_lane = bias_t::leaf_lane(context.m_allocation_hint);
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(context.m_allocation_hint));

		uint32_t leaf_node_index = (subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree) + leaf_lane;

		JOBLET_ASSERT(leaf_lane < joblet_tree_t::k_num_leaf_nodes_per_subtree, "leaf_lane out of range");
		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

		uint64_t reserved_mask = try_reserve_free_entries(m_leaf_nodes[leaf_node_index], joblet_lane_mask,
			joblet_tree_t::k_num_cached_free_entries);

		if (reserved_mask == 0) [[unlikely]]
		{
			// Hint leaf is full; clear its bit and scan the other leaves
			const uint64_t hint_leaf_node_bit_within_subtree = 1ULL << leaf_lane;

			clear_free_leaf_mask(get_subtree(subtree_index), m_leaf_nodes[leaf_node_index], hint_leaf_node_bit_within_subtree);

			uint64_t tried_leaf_node_mask = hint_leaf_node_bit_within_subtree;

			reserved_mask = try_reserve_free_entries_by_scan(subtree_index, leaf_lane, joblet_lane_mask,
				joblet_tree_t::k_num_cached_free_entries, tried_leaf_node_mask, leaf_node_index);

			if (reserved_mask == 0) [[unlikely]]
				return false;
		}

		// Spend the lowest reserved bit and cache the rest
		const uint64_t taken_bit = reserved_mask & -reserved_mask;

		context.m_cached_leaf_node_index = leaf_node_index;
		context.m_cached_leaf_node = &m_leaf_nodes[leaf_node_index];
		context.m_cached_leaf_joblets = m_joblets + (leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node);
		context.m_cached_entry_mask = reserved_mask ^ taken_bit;

		out_joblet_index = (leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node) + uint32_t(std::countr_zero(taken_bit));

		return true;
	}

	// Returns the flat leaf index for leaf_node (used by the pointer-only release cache)
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE uint32_t joblet_tree_t<num_priorities, settings_t>::leaf_node_index_of(const leaf_t* leaf_node) const
	{
		return uint32_t(leaf_node - m_leaf_nodes);
	}

	// Returns a mask of owned entries in one leaf back to the tree in a single RMW.
	// Checks entry_mask == 0 before it dereferences leaf_node_ptr because an empty cache holds nullptr.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::release_entry_run(leaf_t* leaf_node_ptr, uint64_t entry_mask)
	{
		if (entry_mask == 0)
			return;

		leaf_t& leaf_node = *leaf_node_ptr;
		const uint32_t leaf_node_index = leaf_node_index_of(leaf_node_ptr);

		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

		// Release orders prior reads/writes before another thread claims these slots.
		// All bits in entry_mask are owned and therefore clear; see docs/details/descent_and_tail_calls.md.
		const uint64_t old_free_joblet_mask = joblet_impl::fetch_set_owned_bits(leaf_node.free_joblet_mask, entry_mask, std::memory_order_release);

		if (old_free_joblet_mask == 0) [[unlikely]]
		{
			// Leaf transitioned from full to non-full; publish unconditionally (see docs/details/work_mask_invariant.md).
			// Derive owner_subtree_index from leaf_node_index because the release cache can hold a foreign leaf.
			const uint32_t owner_subtree_index = k_single_subtree ? 0 : (leaf_node_index / joblet_tree_t::k_num_leaf_nodes_per_subtree);
			const uint64_t leaf_node_bit_within_subtree = 1ULL << (leaf_node_index % joblet_tree_t::k_num_leaf_nodes_per_subtree);

			publish_free_leaf(get_subtree(owner_subtree_index), owner_subtree_index, leaf_node_bit_within_subtree);
		}
	}

	// Flushes both entry caches of context back to the tree. Called by thread_context_t::flush and ~thread_context_t.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE void joblet_tree_t<num_priorities, settings_t>::flush_free_entry_cache(thread_context_t& context)
	{
		// Clear context fields before we release so a repeated flush is a no-op
		const uint32_t cached_leaf_node_index = context.m_cached_leaf_node_index;
		const uint64_t cached_entry_mask = context.m_cached_entry_mask;

		context.m_cached_entry_mask = 0;
		context.m_cached_leaf_node = nullptr;
		context.m_cached_leaf_joblets = nullptr;

		leaf_t* release_leaf_node = nullptr;
		uint64_t release_entry_mask = 0;

		if constexpr (settings_t::k_free_entry_release_cache)
		{
			release_leaf_node = context.m_release_leaf_node.value;
			release_entry_mask = context.m_release_entry_mask.value;

			context.m_release_entry_mask.value = 0;
			if constexpr (!settings_t::k_free_entry_cache_by_pointer)
				context.m_release_leaf_node_index.value = thread_context_t::k_no_cached_leaf_node;
			context.m_release_leaf_node.value = nullptr;
		}

		release_entry_run(&m_leaf_nodes[cached_leaf_node_index], cached_entry_mask);

		if constexpr (settings_t::k_free_entry_release_cache)
			release_entry_run(release_leaf_node, release_entry_mask);
	}
#endif

	// Stores a joblet into an owned entry and publishes it bottom-up.
	template<uint32_t num_priorities, class settings_t>
	inline void joblet_tree_t<num_priorities, settings_t>::publish_entry(leaf_t& leaf_node, uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority)
	{
		m_joblets[joblet_index] = handle_of(joblet);

		JOBLET_ASSERT(joblet_index < m_num_joblets, "joblet_index out of range");
		JOBLET_ASSERT(&leaf_node == &m_leaf_nodes[joblet_index / joblet_tree_t::k_num_joblets_per_leaf_node],
			"the leaf handed in has to be the one the entry lives in");

		// Derive leaf_node_index from joblet_index because borrowed entries belong to another subtree
		const uint32_t leaf_node_index = joblet_index / joblet_tree_t::k_num_joblets_per_leaf_node;
		const uint32_t joblet_index_within_leaf = joblet_index % joblet_tree_t::k_num_joblets_per_leaf_node;

		publish_work_masks(leaf_node, leaf_node_index, 1ULL << joblet_index_within_leaf, priority);
	}

	// Overload for callers that hold only joblet_index (borrow, eviction, spill drain).
	// Writes m_joblets before it computes the leaf address so the store issues ahead of the locked
	// publish (worth ~3% on Zen+).
	template<uint32_t num_priorities, class settings_t>
	inline void joblet_tree_t<num_priorities, settings_t>::publish_entry(uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority)
	{
		m_joblets[joblet_index] = handle_of(joblet);

		JOBLET_ASSERT(joblet_index < m_num_joblets, "joblet_index out of range");

		const uint32_t leaf_node_index = joblet_index / joblet_tree_t::k_num_joblets_per_leaf_node;
		const uint32_t joblet_index_within_leaf = joblet_index % joblet_tree_t::k_num_joblets_per_leaf_node;

		publish_work_masks(m_leaf_nodes[leaf_node_index], leaf_node_index, 1ULL << joblet_index_within_leaf, priority);
	}

	// Stores a batch of joblets into owned entries of one leaf and publishes the run in one RMW.
	// Plain stores suffice because the release fetch_add below makes all entries visible together.
	template<uint32_t num_priorities, class settings_t>
	inline void joblet_tree_t<num_priorities, settings_t>::publish_entries(uint32_t leaf_node_index, uint64_t reserved_mask, const joblet_handle_t* joblets, uint32_t priority)
	{
		JOBLET_ASSERT(reserved_mask != 0, "reserved_mask must not be zero");
		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

		const uint32_t joblet_index_start = leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node;

		// Cache m_joblets in a local pointer so clang-cl does not reload it on every iteration
		joblet_handle_t* const entry_joblets = m_joblets;

		uint32_t joblet_offset = 0;

		for (uint64_t remaining_mask = reserved_mask; remaining_mask != 0; remaining_mask &= remaining_mask - 1)
		{
			const uint32_t joblet_index_within_leaf = uint32_t(std::countr_zero(remaining_mask));

			JOBLET_ASSERT(joblet_index_start + joblet_index_within_leaf < m_num_joblets, "joblet_index out of range");

			entry_joblets[joblet_index_start + joblet_index_within_leaf] = joblets[joblet_offset];
			++joblet_offset;
		}

		// Cascade in place rather than via the out-of-line helper so batch add avoids a non-tail call.
		// See docs/details/descent_and_tail_calls.md.
		const uint64_t old_leaf_pending_work_mask = joblet_impl::fetch_set_owned_bits(m_leaf_nodes[leaf_node_index].pending_work_mask[priority], reserved_mask, std::memory_order_release);

		if (old_leaf_pending_work_mask == 0) [[unlikely]]
			publish_work_masks_above_leaf_in_place(leaf_node_index, priority);
	}

	// Sets owned work bit(s) in leaf_node and cascades upward when the leaf transitions from 0.
	// The old == 0 check uses our own RMW return value (sound under docs/details/work_mask_invariant.md).
	// See docs/details/work_mask_invariant.md and docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	inline void joblet_tree_t<num_priorities, settings_t>::publish_work_masks(leaf_t& leaf_node, uint32_t leaf_node_index, uint64_t leaf_work_mask, uint32_t priority)
	{
		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");
		JOBLET_ASSERT(leaf_node_index / joblet_tree_t::k_num_leaf_nodes_per_subtree < m_num_subtrees, "subtree index out of range");
		JOBLET_ASSERT(leaf_work_mask != 0, "leaf_work_mask must not be zero");

		const uint64_t old_leaf_pending_work_mask = joblet_impl::fetch_set_owned_bits(leaf_node.pending_work_mask[priority], leaf_work_mask, std::memory_order_release);

		if (old_leaf_pending_work_mask == 0) [[unlikely]]
			publish_work_masks_above_leaf(leaf_node_index, priority);
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	// Out-of-line parent cascade for single add so the leaf write keeps fewer live registers and
	// add stays frameless on Win64. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE void joblet_tree_t<num_priorities, settings_t>::publish_work_masks_above_leaf(uint32_t leaf_node_index, uint32_t priority)
	{
		publish_work_masks_above_leaf_in_place(leaf_node_index, priority);
	}
#endif

	// Single-add publish wrapper: forwards to publish_entry when k_idle_wake is false, or appends
	// finish_add() when k_idle_wake is true.
	template<uint32_t num_priorities, class settings_t>
	template<class>
	JOBLET_FORCE_INLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::publish_entry_for_add(leaf_t& leaf_node, uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority)
	{
		if constexpr (settings_t::k_idle_wake)
		{
			m_joblets[joblet_index] = handle_of(joblet);

			JOBLET_ASSERT(joblet_index < m_num_joblets, "joblet_index out of range");
			JOBLET_ASSERT(&leaf_node == &m_leaf_nodes[joblet_index / joblet_tree_t::k_num_joblets_per_leaf_node],
				"the leaf handed in has to be the one the entry lives in");

			const uint32_t leaf_node_index = joblet_index / joblet_tree_t::k_num_joblets_per_leaf_node;
			const uint32_t joblet_index_within_leaf = joblet_index % joblet_tree_t::k_num_joblets_per_leaf_node;

			return publish_work_masks_for_add(leaf_node, leaf_node_index, 1ULL << joblet_index_within_leaf, priority);
		}
		else
		{
			publish_entry(leaf_node, joblet_index, joblet, priority);
		}
	}

	template<uint32_t num_priorities, class settings_t>
	template<class>
	JOBLET_FORCE_INLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::publish_entry_for_add(uint32_t joblet_index, joblet_arg_t joblet, uint32_t priority)
	{
		if constexpr (settings_t::k_idle_wake)
		{
			// Write m_joblets before we compute leaf_node_index; see publish_entry
			m_joblets[joblet_index] = handle_of(joblet);

			JOBLET_ASSERT(joblet_index < m_num_joblets, "joblet_index out of range");

			const uint32_t leaf_node_index = joblet_index / joblet_tree_t::k_num_joblets_per_leaf_node;
			const uint32_t joblet_index_within_leaf = joblet_index % joblet_tree_t::k_num_joblets_per_leaf_node;

			return publish_work_masks_for_add(m_leaf_nodes[leaf_node_index], leaf_node_index, 1ULL << joblet_index_within_leaf, priority);
		}
		else
		{
			publish_entry(joblet_index, joblet, priority);
		}
	}

	template<uint32_t num_priorities, class settings_t>
	template<class>
	JOBLET_FORCE_INLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::publish_work_masks_for_add(leaf_t& leaf_node, uint32_t leaf_node_index, uint64_t leaf_work_mask, uint32_t priority)
	{
		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");
		JOBLET_ASSERT(leaf_node_index / joblet_tree_t::k_num_leaf_nodes_per_subtree < m_num_subtrees, "subtree index out of range");
		JOBLET_ASSERT(leaf_work_mask != 0, "leaf_work_mask must not be zero");

		const uint64_t old_leaf_pending_work_mask = joblet_impl::fetch_set_owned_bits(leaf_node.pending_work_mask[priority], leaf_work_mask, std::memory_order_release);

		if (old_leaf_pending_work_mask == 0) [[unlikely]]
			return publish_work_masks_above_leaf_for_add(leaf_node_index, priority);

		return finish_add();
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::publish_work_masks_above_leaf_for_add(uint32_t leaf_node_index, uint32_t priority)
		requires (settings_t::k_idle_wake)
	{
		publish_work_masks_above_leaf_in_place(leaf_node_index, priority);

		return finish_add();
	}
#endif

	// Reads the idle mask after a locked publish so no idle worker can miss the new work.
	// On x86, the prior locked RMW is already a full barrier so a compiler fence suffices;
	// on AArch64 and under JOBLET_GENMC, emit a seq_cst thread fence before the relaxed load.
	template<uint32_t num_priorities, class settings_t>
	template<class>
	JOBLET_FORCE_INLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::finish_add()
	{
		if constexpr (settings_t::k_idle_wake)
		{
#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) && !defined(JOBLET_GENMC)
			std::atomic_signal_fence(std::memory_order_seq_cst);
#else
			std::atomic_thread_fence(std::memory_order_seq_cst);
#endif

			return joblet_idle_mask_t(m_idle_subtree_mask.mask.load(std::memory_order_relaxed));
		}
		else
		{
			return;
		}
	}

	// Marks this worker's subtree idle before it parks.
	// On non-x86 and under JOBLET_GENMC, follow with a seq_cst fence so the worker's final
	// try_remove loads cannot reorder ahead of the idle announcement.
	template<uint32_t num_priorities, class settings_t>
	inline void joblet_tree_t<num_priorities, settings_t>::announce_idle(const thread_context_t& context)
		requires (settings_t::k_idle_wake)
	{
		JOBLET_ASSERT(context.m_tree == this, "the context is not bound to this tree");
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		JOBLET_ASSERT(context.m_tree_generation == m_generation, "the context was bound to a destroyed tree");
#endif

		// In multi_domain trees, set the domain bit first and then the top bit unconditionally. See docs/details/multi_domain_tree.md.
		if constexpr (k_multi_domain)
		{
			const uint32_t domain_index = domain_of(context.m_subtree_index);

			get_domain(domain_index).idle_subtree_mask.fetch_or(1ULL << local_of(context.m_subtree_index), std::memory_order_seq_cst);
			m_idle_subtree_mask.mask.fetch_or(1ULL << domain_index, std::memory_order_seq_cst);
		}
		else
		{
			m_idle_subtree_mask.mask.fetch_or(1ULL << subtree_index_of(context), std::memory_order_seq_cst);
		}

#if !(defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) || defined(JOBLET_GENMC)
		std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
	}

	template<uint32_t num_priorities, class settings_t>
	inline bool joblet_tree_t<num_priorities, settings_t>::cancel_idle(const thread_context_t& context)
		requires (settings_t::k_idle_wake)
	{
		JOBLET_ASSERT(context.m_tree == this, "the context is not bound to this tree");
#if defined(JOBLET_HAS_ASSERT_CHECKS)
		JOBLET_ASSERT(context.m_tree_generation == m_generation, "the context was bound to a destroyed tree");
#endif

		// In multi_domain trees, clear only the domain bit; claim_idle_worker clears stale top bits. See docs/details/multi_domain_tree.md.
		if constexpr (k_multi_domain)
		{
			const uint64_t local_bit = 1ULL << local_of(context.m_subtree_index);

			return (get_domain(domain_of(context.m_subtree_index)).idle_subtree_mask.fetch_and(~local_bit, std::memory_order_acq_rel) & local_bit) != 0;
		}
		else
		{
			const uint64_t subtree_bit_mask = 1ULL << subtree_index_of(context);

			return (m_idle_subtree_mask.mask.fetch_and(~subtree_bit_mask, std::memory_order_acq_rel) & subtree_bit_mask) != 0;
		}
	}

	// Claims one eligible idle worker to wake and tries bits in preferred_mask first (lowest bit first).
	// Retries against the mask returned by a failed fetch_and (filtered by eligible_mask) so newly
	// announced eligible workers are seen.
	template<uint32_t num_priorities, class settings_t>
	inline uint32_t joblet_tree_t<num_priorities, settings_t>::claim_idle_worker(joblet_idle_mask_t idle_mask, uint64_t preferred_mask, uint64_t eligible_mask)
		requires (settings_t::k_idle_wake)
	{
		// In multi_domain trees, clear an empty domain's top bit, re-check, and restore+claim if a
		// worker announced in the clear window. See docs/details/multi_domain_tree.md.
		if constexpr (k_multi_domain)
		{
			uint64_t remaining_domain_mask = uint64_t(idle_mask) & eligible_mask;

			while (remaining_domain_mask != 0)
			{
				const uint64_t preferred_idle_mask = remaining_domain_mask & preferred_mask;
				const uint64_t candidate_mask = preferred_idle_mask != 0 ? preferred_idle_mask : remaining_domain_mask;
				const uint64_t domain_bit = candidate_mask & (0 - candidate_mask);
				const uint32_t domain_index = uint32_t(std::countr_zero(domain_bit));

				remaining_domain_mask &= ~domain_bit;

				if (domain_index >= m_domain_tables.num_domains) [[unlikely]]
					continue;

				std::atomic<uint64_t>& domain_idle_mask = get_domain(domain_index).idle_subtree_mask;
				uint64_t local_mask = domain_idle_mask.load(std::memory_order_acquire);

				while (true)
				{
					while (local_mask != 0)
					{
						const uint64_t local_bit = local_mask & (0 - local_mask);
						const uint64_t old_local_mask = domain_idle_mask.fetch_and(~local_bit, std::memory_order_acq_rel);

						if ((old_local_mask & local_bit) != 0)
							return first_subtree_of(domain_index) + uint32_t(std::countr_zero(local_bit));

						local_mask = old_local_mask;
					}

					m_idle_subtree_mask.mask.fetch_and(~domain_bit, std::memory_order_acq_rel);

					local_mask = domain_idle_mask.load(std::memory_order_acquire);

					if (local_mask == 0)
						break;

					m_idle_subtree_mask.mask.fetch_or(domain_bit, std::memory_order_acq_rel);
				}
			}

			return k_no_idle_worker;
		}
		else
		{
			uint64_t remaining_mask = uint64_t(idle_mask) & eligible_mask;

			while (remaining_mask != 0)
			{
				const uint64_t preferred_idle_mask = remaining_mask & preferred_mask;
				const uint64_t candidate_mask = preferred_idle_mask != 0 ? preferred_idle_mask : remaining_mask;
				const uint64_t subtree_bit_mask = candidate_mask & (0 - candidate_mask);
				const uint64_t old_idle_mask = m_idle_subtree_mask.mask.fetch_and(~subtree_bit_mask, std::memory_order_acq_rel);

				if ((old_idle_mask & subtree_bit_mask) != 0)
					return uint32_t(std::countr_zero(subtree_bit_mask));

				remaining_mask = old_idle_mask & eligible_mask;
			}

			return k_no_idle_worker;
		}
	}

	// Emits a seq_cst fence before it reads the idle mask because boost_n can end on a release store
	// instead of a locked RMW.
	template<uint32_t num_priorities, class settings_t>
	inline joblet_idle_mask_t joblet_tree_t<num_priorities, settings_t>::get_idle_mask() const
		requires (settings_t::k_idle_wake)
	{
		std::atomic_thread_fence(std::memory_order_seq_cst);

		return joblet_idle_mask_t(m_idle_subtree_mask.mask.load(std::memory_order_relaxed));
	}

	// Cascades a leaf-to-subtree (and subtree-to-root/domain) work publish in place.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_FORCE_INLINE void joblet_tree_t<num_priorities, settings_t>::publish_work_masks_above_leaf_in_place(uint32_t leaf_node_index, uint32_t priority)
	{
		const uint32_t owner_subtree_index = k_single_subtree ? 0 : (leaf_node_index / joblet_tree_t::k_num_leaf_nodes_per_subtree);
		const uint32_t leaf_node_index_within_subtree = leaf_node_index % joblet_tree_t::k_num_leaf_nodes_per_subtree;

		subtree_t& subtree = get_subtree(owner_subtree_index);

		JOBLET_IMPL_COUNT_CASCADE(subtree, num_publish_to_subtree);

		const uint64_t subtree_bit_mask = 1ULL << leaf_node_index_within_subtree;

		if constexpr (k_single_subtree)
		{
			subtree.pending_work_mask[priority].fetch_or(subtree_bit_mask, std::memory_order_release);
		}
		else
		{
			const uint64_t old_subtree_pending_work_mask = subtree.pending_work_mask[priority].fetch_or(subtree_bit_mask, std::memory_order_release);

			if (old_subtree_pending_work_mask == 0) [[unlikely]]
			{
				JOBLET_IMPL_COUNT_CASCADE(subtree, num_publish_to_root);

				if constexpr (k_multi_domain)
				{
					publish_domain_work_bit(priority, owner_subtree_index);
				}
				else
				{
					const uint64_t tree_bit_mask = 1ULL << owner_subtree_index;
					m_pending_work_mask[priority].mask.fetch_or(tree_bit_mask, std::memory_order_release);
				}
			}
		}
	}

	// See docs/details/work_mask_invariant.md
	template<uint32_t num_priorities, class settings_t>
	inline joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::add(thread_context_t& context, joblet_arg_t joblet, uint32_t priority)
	{
		if constexpr (settings_t::k_validate_context)
		{
			if (context.m_tree != this) [[unlikely]]
				return joblet_impl::invalid_context_trap<add_result_t, settings_t>();	// Jump, see docs/details/descent_and_tail_calls.md
		}
		else
		{
			JOBLET_ASSERT(context.m_tree == this, "the context is not bound to this tree");
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Detect a context bound to a destroyed tree whose address was reused
		JOBLET_ASSERT(context.m_tree_generation == m_generation, "the context was bound to a destroyed tree");

		if (!context.m_is_unflushed)
		{
			m_num_unflushed_contexts.fetch_add(1, std::memory_order_relaxed);
			context.m_is_unflushed = true;
		}
#endif

		JOBLET_ASSERT(context.m_subtree_index < m_num_subtrees, "subtree_index out of range");

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Reject double-add of the same joblet in debug builds
		uintptr_t joblet_state = joblet_t::k_joblet_not_added;
		const bool claimed_joblet = joblet_of(joblet).m_state.compare_exchange_strong(joblet_state, joblet_t::k_joblet_added, std::memory_order_relaxed);
		JOBLET_ASSERT(claimed_joblet, "joblet is already in a tree, on a spill list, or in freed or reused memory");
#endif

		// Spend a cached free entry after context validation so an invalid context never writes
		// into another tree's leaf.
		const uint64_t cached_entry_mask = context.m_cached_entry_mask;

		if (cached_entry_mask == 0) [[unlikely]]
		{
			// Must stay a tail jump so add remains frameless; see docs/details/descent_and_tail_calls.md
			return add_with_empty_cache(context, joblet, priority);
		}

		const uint64_t remaining_mask = cached_entry_mask & (cached_entry_mask - 1);
		context.m_cached_entry_mask = remaining_mask;

		// Isolate the lowest set bit with XOR and avoid a shift by countr_zero
		const uint64_t leaf_work_mask = cached_entry_mask ^ remaining_mask;
		const uint32_t joblet_index_within_leaf = uint32_t(std::countr_zero(cached_entry_mask));

		JOBLET_ASSERT(context.m_cached_leaf_node_index < m_num_leaf_nodes, "cached_leaf_node_index out of range");
		JOBLET_ASSERT(context.m_cached_leaf_joblets == m_joblets + (context.m_cached_leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node), "cached_leaf_joblets pointer mismatch");

		// Write the entry before the atomic publish so the store issues early
		context.m_cached_leaf_joblets[joblet_index_within_leaf] = handle_of(joblet);

		// Choose between cached leaf pointer and index arithmetic; see k_free_entry_cache_by_pointer
		if constexpr (settings_t::k_free_entry_cache_by_pointer)
		{
			JOBLET_ASSERT(context.m_cached_leaf_node == &m_leaf_nodes[context.m_cached_leaf_node_index],
				"the leaf handed in has to be the one the entry lives in");

			const uint64_t old_leaf_pending_work_mask = joblet_impl::fetch_set_owned_bits(
				context.m_cached_leaf_node->pending_work_mask[priority], leaf_work_mask, std::memory_order_release);

			if (old_leaf_pending_work_mask == 0) [[unlikely]]
			{
				if constexpr (settings_t::k_idle_wake)
					return publish_work_masks_above_leaf_for_add(context.m_cached_leaf_node_index, priority);
				else
					return publish_work_masks_above_leaf(context.m_cached_leaf_node_index, priority);
			}

			return finish_add();
		}
		else
		{
			const uint32_t leaf_node_index = context.m_cached_leaf_node_index;

			if constexpr (settings_t::k_idle_wake)
				return publish_work_masks_for_add(m_leaf_nodes[leaf_node_index], leaf_node_index, leaf_work_mask, priority);
			else
				publish_work_masks(m_leaf_nodes[leaf_node_index], leaf_node_index, leaf_work_mask, priority);
		}
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	// Cold path for add when the add cache is empty: transfers from the release cache, refills, or
	// falls back to add_to_full_tree.
	// Reads subtree_index from context instead of a 4th argument so add fits in 4 Win64
	// registers and tail-jumps here without a stack frame. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::add_with_empty_cache(thread_context_t& context, joblet_arg_t joblet, uint32_t priority)
	{
		const uint32_t subtree_index = subtree_index_of(context);

		uint32_t joblet_index;
		bool allocated;

		if constexpr (settings_t::k_free_entry_release_cache)
		{
			if (try_take_release_cache_entry(context, subtree_index, joblet_index))
			{
				// Spend an already-owned local entry ahead of has_spilled_work(); see docs/details/free_entry_cache.md
				allocated = true;
			}
			else if (has_spilled_work()) [[unlikely]]
			{
				// Allocate a single slot and do not refill a batch while spilled joblets wait
				allocated = try_allocate_entry(subtree_index, context.m_allocation_hint, joblet_index);
			}
			else
			{
				allocated = try_refill_free_entry_cache(context, subtree_index, joblet_index);
			}
		}
		else
		{
			if (has_spilled_work()) [[unlikely]]
			{
				// Allocate a single slot and do not refill a batch while spilled joblets wait
				allocated = try_allocate_entry(subtree_index, context.m_allocation_hint, joblet_index);
			}
			else
			{
				allocated = try_refill_free_entry_cache(context, subtree_index, joblet_index);
			}
		}

		if (!allocated) [[unlikely]]
		{
			// Normal call (not a tail jump) because this function already holds a frame; see docs/details/descent_and_tail_calls.md
			return add_to_full_tree(context, joblet, priority, subtree_index);
		}

		return publish_entry_for_add(joblet_index, joblet, priority);
	}

	// Cold dispatch when our own subtree is full: tail-jumps to add_to_full_subtree to borrow if
	// another subtree may have room, or directly to evict_or_spill_joblet if the tree is full.
	// The borrow loop lives in add_to_full_subtree so this function stays frameless and evictions
	// pay no extra register saves. See docs/details/descent_and_tail_calls.md.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::add_to_full_tree(const thread_context_t& context, joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index)
	{
		// Relaxed hint check; the borrow scan re-reads free masks with acquire
		if constexpr (k_multi_domain)
		{
			if (has_free_subtree_other_than(subtree_index))
				return add_to_full_subtree(context, joblet, priority, subtree_index);	// Jump, see docs/details/descent_and_tail_calls.md
		}
		else if constexpr (!k_single_subtree)
		{
			if ((m_free_subtree_mask.load(std::memory_order_relaxed) & ~(1ULL << subtree_index)) != 0)
				return add_to_full_subtree(context, joblet, priority, subtree_index);	// Jump, see docs/details/descent_and_tail_calls.md
		}
		else
		{
			(void)context;
		}

		// Tree is full; evict lower-priority work or spill onto our spill list
		return evict_or_spill_joblet(joblet, priority, subtree_index);
	}

	// Attempts to borrow a free entry from another subtree, then falls back to evict_or_spill_joblet
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::add_to_full_subtree(const thread_context_t& context, joblet_arg_t joblet, uint32_t priority, uint32_t subtree_index)
		requires (!joblet_impl::k_is_single_subtree<settings_t>)
	{
		const uint32_t joblet_index = try_borrow_free_entry(subtree_index, context.m_allocation_hint);

		if (joblet_index == joblet_impl::k_invalid_entry_index) [[unlikely]]
		{
			return evict_or_spill_joblet(joblet, priority, subtree_index);
		}

		return publish_entry_for_add(joblet_index, joblet, priority);
	}
#endif

	template<uint32_t num_priorities, class settings_t>
	inline joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::add(thread_context_t& context, const joblet_handle_t* joblets, uint32_t count, uint32_t priority)
	{
		if constexpr (settings_t::k_validate_context)
		{
			if (context.m_tree != this) [[unlikely]]
				return joblet_impl::invalid_context_trap<add_result_t, settings_t>();	// Jump, see docs/details/descent_and_tail_calls.md
		}
		else
		{
			JOBLET_ASSERT(context.m_tree == this, "the context is not bound to this tree");
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		JOBLET_ASSERT(context.m_tree_generation == m_generation, "the context was bound to a destroyed tree");
#endif

		if (count == 0) [[unlikely]]
		{
			if constexpr (settings_t::k_idle_wake)
				return joblet_idle_mask_t(0);
			else
				return;
		}

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		if (!context.m_is_unflushed)
		{
			m_num_unflushed_contexts.fetch_add(1, std::memory_order_relaxed);
			context.m_is_unflushed = true;
		}
#endif

		const uint32_t subtree_index = subtree_index_of(context);

		JOBLET_ASSERT(subtree_index < m_num_subtrees, "subtree_index out of range");
		JOBLET_ASSERT(joblets != nullptr, "joblets must not be null");

#if defined(JOBLET_HAS_ASSERT_CHECKS)
		// Reject duplicate or already-added joblets in debug builds
		for (uint32_t index = 0; index < count; ++index)
		{
			uintptr_t joblet_state = joblet_t::k_joblet_not_added;
			const bool claimed_joblet = address_of(joblets[index])->m_state.compare_exchange_strong(joblet_state, joblet_t::k_joblet_added, std::memory_order_relaxed);
			JOBLET_ASSERT(claimed_joblet, "joblet is already in a tree, on a spill list, or in freed or reused memory");
		}
#endif

		// Spend cached entries first so a batch never borrows, evicts, or spills while it holds
		// local free entries. A batch never refills the cache.
		const uint64_t cached_entry_mask = context.m_cached_entry_mask;

		if (cached_entry_mask != 0)
		{
			// Store up to count cached entries and clear their bits in one pass
			JOBLET_ASSERT(context.m_cached_leaf_node_index < m_num_leaf_nodes, "cached_leaf_node_index out of range");

			joblet_handle_t* const leaf_joblets = context.m_cached_leaf_joblets;
			JOBLET_ASSERT(leaf_joblets == m_joblets + (context.m_cached_leaf_node_index * joblet_tree_t::k_num_joblets_per_leaf_node), "leaf_joblets pointer mismatch");

			uint64_t remaining_mask = cached_entry_mask;

			do
			{
				const uint32_t joblet_index_within_leaf = uint32_t(std::countr_zero(remaining_mask));

				leaf_joblets[joblet_index_within_leaf] = *joblets++;
				remaining_mask &= remaining_mask - 1;
				--count;
			} while (remaining_mask != 0 && count != 0);

			const uint64_t taken_mask = cached_entry_mask ^ remaining_mask;
			context.m_cached_entry_mask = remaining_mask;

			leaf_t* cached_leaf;
			if constexpr (settings_t::k_free_entry_cache_by_pointer)
				cached_leaf = context.m_cached_leaf_node;
			else
				cached_leaf = &m_leaf_nodes[context.m_cached_leaf_node_index];

			JOBLET_ASSERT(cached_leaf == &m_leaf_nodes[context.m_cached_leaf_node_index], "cached_leaf pointer mismatch");

			const uint64_t old_leaf_pending_work_mask = joblet_impl::fetch_set_owned_bits(cached_leaf->pending_work_mask[priority], taken_mask, std::memory_order_release);

			if (old_leaf_pending_work_mask == 0) [[unlikely]]
				publish_work_masks_above_leaf_in_place(context.m_cached_leaf_node_index, priority);

			if (count == 0) [[likely]]
				return finish_add();
		}

		using bias_t = joblet_impl::bias_layout_t<k_num_leaf_nodes_per_subtree, k_num_joblets_per_leaf_node, k_max_subtrees>;

		// Probe the hint leaf directly so a single-leaf batch costs two RMWs (reserve + publish)
		const uint32_t leaf_lane = bias_t::leaf_lane(context.m_allocation_hint);
		const uint64_t joblet_lane_mask = joblet_impl::lane_and_above_mask(bias_t::joblet_lane(context.m_allocation_hint));

		const uint32_t leaf_node_index = (subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree) + leaf_lane;

		JOBLET_ASSERT(leaf_lane < joblet_tree_t::k_num_leaf_nodes_per_subtree, "leaf_lane out of range");
		JOBLET_ASSERT(leaf_node_index < m_num_leaf_nodes, "leaf_node_index out of range");

		const uint64_t reserved_mask = try_reserve_free_entries(m_leaf_nodes[leaf_node_index], joblet_lane_mask, count);

		if (reserved_mask != 0) [[likely]]
		{
			publish_entries(leaf_node_index, reserved_mask, joblets, priority);

			const uint32_t num_added = uint32_t(std::popcount(reserved_mask));

			if (num_added == count) [[likely]]
				return finish_add();

			joblets += num_added;
			count -= num_added;
		}

		// Tail jump on AArch64 (call on Win64 due to 8 arguments); see docs/details/descent_and_tail_calls.md
		return add_batch_to_full_leaf(context, joblets, count, priority, subtree_index, leaf_lane, joblet_lane_mask);
	}

#if !defined(JOBLET_EXTERN_TEMPLATE) || defined(JOBLET_EXTERN_TEMPLATE_IMPL)
	// Cold path for batch add when the hint leaf cannot hold the whole run.
	// Out of line so the fast single-leaf path stays free of multi-leaf loops.
	template<uint32_t num_priorities, class settings_t>
	JOBLET_IMPL_INLINE JOBLET_FORCE_NOINLINE joblet_impl::add_result_for_t<settings_t> joblet_tree_t<num_priorities, settings_t>::add_batch_to_full_leaf(const thread_context_t& context, const joblet_handle_t* joblets, uint32_t count, uint32_t priority, uint32_t subtree_index, uint32_t leaf_lane, uint64_t joblet_lane_mask)
	{
		// Hint leaf is full; clear its bit and skip it in the scan below
		const uint64_t hint_leaf_node_bit_within_subtree = 1ULL << leaf_lane;
		const uint32_t leaf_node_index_start = subtree_index * joblet_tree_t::k_num_leaf_nodes_per_subtree;

		clear_free_leaf_mask(get_subtree(subtree_index), m_leaf_nodes[leaf_node_index_start + leaf_lane],
			hint_leaf_node_bit_within_subtree);

		uint64_t tried_leaf_node_mask = hint_leaf_node_bit_within_subtree;

		// Publish the rest of the batch one leaf at a time while our subtree has free entries
		while (count != 0)
		{
			uint32_t leaf_node_index;
			const uint64_t reserved_mask = try_reserve_free_entries_by_scan(subtree_index, leaf_lane,
				joblet_lane_mask, count, tried_leaf_node_mask, leaf_node_index);

			if (reserved_mask == 0)
				break;

			publish_entries(leaf_node_index, reserved_mask, joblets, priority);

			const uint32_t num_added = uint32_t(std::popcount(reserved_mask));
			joblets += num_added;
			count -= num_added;
		}

		// Subtree is full; fall back to single-joblet borrow, eviction, or spill for any remainder
		if constexpr (settings_t::k_idle_wake)
		{
			if (count == 0) [[likely]]
				return finish_add();

			for (uint32_t index = 0; index + 1 < count; ++index)
				(void)add_to_full_tree(context, arg_of(joblets[index]), priority, subtree_index);

			return add_to_full_tree(context, arg_of(joblets[count - 1]), priority, subtree_index);
		}
		else
		{
			for (uint32_t index = 0; index < count; ++index)
				add_to_full_tree(context, arg_of(joblets[index]), priority, subtree_index);
		}
	}
#endif
}
