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

#include "joblet/impl/joblet_error.h"

#include <bit>
#include <cstdint>

// Internal descent bias layout and bit-scan helpers.
// This header is separate because both the tree and the thread context write the bias.
// A single definition keeps the lane shifts in sync across both files.
//
// Include this header only from impl headers after joblet_tree_t is complete.
// Do not include joblet_tree.h here because joblet_tree.h includes the impl headers.
// All symbols stay inside joblet_impl so they do not leak into the joblet namespace.

namespace joblet
{
	namespace joblet_impl
	{
		// Flat-index bit-lane layout for the descent bias (joblet, leaf, and subtree lanes).
		// Adding 1 advances the bias and carries across lanes automatically. See docs/details/descent_bias.md.
		template<uint32_t num_leaf_nodes_per_subtree, uint32_t num_joblets_per_leaf_node = 64, uint32_t max_subtrees = 64>
		struct bias_layout_t
		{
			static constexpr uint32_t k_joblet_bits = uint32_t(std::countr_zero(num_joblets_per_leaf_node));
			static constexpr uint32_t k_joblet_mask = num_joblets_per_leaf_node - 1;
			static constexpr uint32_t k_joblet_shift = 0;

			static constexpr uint32_t k_leaf_bits = uint32_t(std::countr_zero(num_leaf_nodes_per_subtree));
			static constexpr uint32_t k_leaf_mask = num_leaf_nodes_per_subtree - 1;
			static constexpr uint32_t k_leaf_shift = k_joblet_shift + k_joblet_bits;

			static constexpr uint32_t k_subtree_bits = uint32_t(std::countr_zero(max_subtrees));
			static constexpr uint32_t k_subtree_mask = (1U << k_subtree_bits) - 1;
			static constexpr uint32_t k_subtree_shift = k_leaf_shift + k_leaf_bits;

			// Each level must be a power of 2 so the lanes align with a flat entry index and fit in
			// one 64-bit mask (or two 64-bit masks for multi_domain subtrees).
			static_assert(std::has_single_bit(num_leaf_nodes_per_subtree) && num_leaf_nodes_per_subtree <= 64,
				"k_num_leaf_nodes_per_subtree must be a power of 2 from 1 to 64");
			static_assert(std::has_single_bit(num_joblets_per_leaf_node) && num_joblets_per_leaf_node <= 64,
				"k_num_joblets_per_leaf_node must be a power of 2 from 1 to 64");
			static_assert(num_joblets_per_leaf_node == (1U << k_joblet_bits),
				"Joblet lane must cover a whole leaf node");
			static_assert(num_leaf_nodes_per_subtree == (1U << k_leaf_bits),
				"Leaf lane must cover a whole subtree");
			static_assert((num_leaf_nodes_per_subtree * num_joblets_per_leaf_node) == (1U << k_subtree_shift),
				"Subtree lane must start where a subtree's entries end");
			static_assert(std::has_single_bit(max_subtrees) && max_subtrees <= 4096,
				"the subtree count must be a power of 2 from 1 to 4096");
			static_assert(max_subtrees == (1U << k_subtree_bits),
				"Subtree lane must cover every subtree");

			static constexpr uint32_t joblet_lane(uint32_t bias)
			{
				return (bias >> k_joblet_shift) & k_joblet_mask;
			}

			static constexpr uint32_t leaf_lane(uint32_t bias)
			{
				return (bias >> k_leaf_shift) & k_leaf_mask;
			}

			static constexpr uint32_t subtree_lane(uint32_t bias)
			{
				return (bias >> k_subtree_shift) & k_subtree_mask;
			}

			static constexpr uint32_t make_bias(uint32_t subtree_index, uint32_t alias_index)
			{
				return (subtree_index << k_subtree_shift)
					| ((alias_index & k_leaf_mask) << k_leaf_shift)
					| ((alias_index & k_joblet_mask) << k_joblet_shift);
			}
		};

		// Returns a mask with every bit at or above lane set.
		// Callers compute this mask once per descent so they do not repeat the shift at each level.
		inline uint64_t lane_and_above_mask(uint32_t lane)
		{
			JOBLET_ASSERT(lane < 64, "lane out of range");

			return ~0ULL << lane;
		}

		// Returns the lowest set bit in mask at or above the lane, or wraps to the lowest set bit.
		// Callers pass a precomputed at_or_above_lane_mask to avoid a shift on each scan.
		//
		// Returns an isolated bit instead of an index because the reservation CAS and clear_work_masks
		// need the bit first. Callers compute the index after the CAS to keep it off the CAS dependency chain.
		//
		// Do not replace this function with a rotate. A rotate is about 0.3ns slower because it keeps
		// both the lane and its negation live at each level.
		inline uint64_t scan_bit_from(uint64_t mask, uint64_t at_or_above_lane_mask)
		{
			// Callers check for an empty mask before they call this function
			JOBLET_ASSERT(mask != 0, "mask must not be zero");

			const uint64_t at_or_above = mask & at_or_above_lane_mask;

			// Wrap to the lowest set bit when no bit is set at or above the lane
			const uint64_t candidate = at_or_above != 0 ? at_or_above : mask;

			return candidate & -candidate;
		}

		// Returns up to num_wanted set bits from mask, from the lane upward and then from bit 0.
		// Batch adds use this mask to reserve several free entries in one read-modify-write.
		// The per-thread lane spreads concurrent adds across different bits of the same leaf.
		//
		// No single instruction extracts the lowest k set bits, so this loop builds the mask in
		// registers before the atomic operation.
		inline uint64_t scan_bits_from(uint64_t mask, uint64_t at_or_above_lane_mask, uint32_t num_wanted)
		{
			// Callers check for an empty mask before they call this function
			JOBLET_ASSERT(mask != 0, "mask must not be zero");

			// Scan bits at or above the lane first, then bits below it (same order as scan_bit_from)
			uint64_t candidates = mask & at_or_above_lane_mask;
			uint64_t wrapped = mask & ~at_or_above_lane_mask;

			uint64_t selected = 0;

			while (num_wanted != 0)
			{
				if (candidates == 0)
				{
					// Wrap to the bits below the lane, then clear wrapped so the loop stops when both are empty
					candidates = wrapped;
					wrapped = 0;

					if (candidates == 0)
						break;	// Fewer than num_wanted bits are set in mask
				}

				const uint64_t bit = candidates & -candidates;

				selected |= bit;
				candidates ^= bit;
				--num_wanted;
			}

			return selected;
		}
	}
}
