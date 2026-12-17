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

#include <cstdint>

namespace joblet
{
	/// Snapshot of the current work and free-slot state in a joblet_tree_t.
	/// Tests, benchmarks, and diagnostics use this struct.
	template<uint32_t num_priorities>
	struct joblet_tree_stats_t
	{
		/// Number of subtrees in the tree.
		uint32_t num_subtrees = 0;

		/// Total joblets currently in the tree, across all priorities (resident plus spilled).
		uint32_t num_total_joblets = 0;

		/// Joblets currently in the tree at each priority (resident plus spilled).
		uint32_t num_joblets[num_priorities] = {};

		/// Subset of num_total_joblets currently parked on spill lists because no entry is free.
		uint32_t num_spilled_joblets = 0;

		/// Free entries available in the tree's free masks.
		/// Every entry is either free or occupied by one resident joblet, so:
		///
		/// ```cpp
		/// num_free_entries + num_total_joblets - num_spilled_joblets == tree capacity
		/// ```
		///
		/// A mismatch detects a leaked or double-allocated entry, which joblet counts alone miss.
		/// This identity holds only after every thread context calls flush(), because cached free
		/// entries have clear free bits and hold no joblet.
		uint32_t num_free_entries = 0;

#if defined(JOBLET_EVICTION_STATS)
		/// Cumulative count of full-tree adds that evict a lower-priority joblet since tree creation.
		/// Unlike the snapshot fields above, read this value as a delta between two get_stats calls.
		/// Present only when JOBLET_EVICTION_STATS is defined, so normal builds avoid an extra
		/// atomic update on the eviction path.
		///
		/// This field distinguishes evictions from direct spills, which produce the same counts
		/// in the fields above.
		uint64_t num_evictions = 0;
#endif
	};

#if defined(JOBLET_CASCADE_STATS)
	/// Cumulative counts of work-mask writes that propagate above the leaf level across all subtrees.
	/// Present only when JOBLET_CASCADE_STATS is defined (diagnostic builds only).
	///
	/// These counts separate per-operation cost from how often a workload writes higher mask levels.
	/// Read these counts per unit of work. Root-level publishes and clears both issue atomic
	/// updates on the shared root line, so they show root contention.
	struct joblet_cascade_stats_t
	{
		/// Publishes into an empty leaf that write the subtree mask.
		uint64_t num_publish_to_subtree = 0;

		/// Subset of num_publish_to_subtree where the subtree is also empty and the publish
		/// writes the root mask.
		uint64_t num_publish_to_root = 0;

		/// Clears of an empty leaf whose subtree bit is still set, so the clear writes the subtree mask.
		/// Clears that find the bit already clear write nothing and do not increment this count.
		uint64_t num_clear_to_subtree = 0;

		/// Subset of num_clear_to_subtree that also empty the subtree mask and write the root mask.
		uint64_t num_clear_to_root = 0;
	};
#endif
}
