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

#include "catch2.impl.h"
#include "test_utils.h"

#include <joblet/joblet_tree.h>

#include <cstdint>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

TEST_CASE("tree priority ordering across subtrees", "[joblet_priority][unit]")
{
	// Test both consumer placements on two subtrees. When main_context owns the low subtree, it must
	// skip local work and steal realtime work through the root. When it owns the realtime subtree, it
	// drains local work first and then steals.
	// Round-robin registration starts at 0 per tree, so three registrations land on subtrees 0, 1, 0.
	// Placement of main_context before or after the workers selects which subtree it owns.
	const bool owns_realtime_subtree = GENERATE(false, true);

	tree_t tree(2);

	// Store one leaf of joblets per priority in one array so pointer subtraction yields the index.
	static constexpr uint32_t k_num_joblets_per_test_priority = 64;

	std::vector<joblet_t> joblets(k_num_joblets_per_test_priority * 2);

	thread_context_t main_context;

	if (owns_realtime_subtree)
		main_context.initialize(tree);

	// Register the two workers consecutively so they receive different subtrees.
	{
		std::thread low_worker([&]()
		{
			thread_context_t context(tree);

			for (uint32_t i = 0; i < k_num_joblets_per_test_priority; ++i)
				tree.add(context, joblets[i], (uint32_t)joblet_priority_t::low);
		});
		low_worker.join();

		std::thread realtime_worker([&]()
		{
			thread_context_t context(tree);

			for (uint32_t i = 0; i < k_num_joblets_per_test_priority; ++i)
				tree.add(context, joblets[k_num_joblets_per_test_priority + i], (uint32_t)joblet_priority_t::realtime);
		});
		realtime_worker.join();
	}

	if (!owns_realtime_subtree)
		main_context.initialize(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_test_priority * 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == k_num_joblets_per_test_priority);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_joblets_per_test_priority);

	// Priority order applies to the whole tree, so every realtime joblet must leave before any low one
	// regardless of which subtree main_context owns.
	uint32_t num_removed = 0;
	uint32_t num_out_of_order = 0;
	uint32_t num_unknown = 0;

	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
		{
			++num_unknown;
			++num_removed;
			continue;
		}

		const bool is_realtime = uint32_t(index) >= k_num_joblets_per_test_priority;
		const bool expects_realtime = num_removed < k_num_joblets_per_test_priority;

		if (is_realtime != expects_realtime)
			++num_out_of_order;

		++num_removed;
	}

	CHECK(num_unknown == 0);
	CHECK(num_out_of_order == 0);
	CHECK(num_removed == k_num_joblets_per_test_priority * 2);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	// Return cached free entries to the tree before destruction.
	main_context.flush();
}

TEST_CASE("tree priority ordering with work spread over many subtrees", "[joblet_priority][unit]")
{
	// Spread realtime work across four subtrees so the root scan must visit multiple subtrees at the
	// same priority before it drops to low priority.
	// Subtree 0 belongs to the consumer and holds only low-priority work, so every realtime joblet
	// comes from another subtree through the root.
	static constexpr uint32_t k_num_subtrees = 5;
	static constexpr uint32_t k_num_realtime_subtrees = 4;
	static constexpr uint32_t k_num_joblets_per_subtree_under_test = 128;
	static constexpr uint32_t k_num_realtime_joblets = k_num_realtime_subtrees * k_num_joblets_per_subtree_under_test;
	static constexpr uint32_t k_num_low_joblets = k_num_joblets_per_subtree_under_test;

	tree_t tree(k_num_subtrees);

	thread_context_t contexts[k_num_subtrees];

	for (uint32_t subtree_index = 0; subtree_index < k_num_subtrees; ++subtree_index)
		CHECK(contexts[subtree_index].initialize(tree));

	// Add low-priority work to the consumer subtree first so a local-first bug fails the order check.
	std::vector<joblet_t> joblets(k_num_low_joblets + k_num_realtime_joblets);

	for (uint32_t i = 0; i < k_num_low_joblets; ++i)
		tree.add(contexts[0], joblets[i], (uint32_t)joblet_priority_t::low);

	for (uint32_t i = 0; i < k_num_realtime_joblets; ++i)
	{
		// Distribute realtime joblets across subtrees 1 through 4.
		const uint32_t subtree_index = 1 + (i % k_num_realtime_subtrees);
		tree.add(contexts[subtree_index], joblets[k_num_low_joblets + i], (uint32_t)joblet_priority_t::realtime);
	}

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == k_num_realtime_joblets);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_low_joblets);
	CHECK(stats.num_spilled_joblets == 0);

	uint32_t num_removed = 0;
	uint32_t num_out_of_order = 0;
	uint32_t num_unknown = 0;

	while (joblet_t* joblet = tree.try_remove(contexts[0]))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
		{
			++num_unknown;
			++num_removed;
			continue;
		}

		const bool is_realtime = uint32_t(index) >= k_num_low_joblets;
		const bool expects_realtime = num_removed < k_num_realtime_joblets;

		if (is_realtime != expects_realtime)
			++num_out_of_order;

		++num_removed;
	}

	// Every realtime joblet across all four subtrees must drain before the first low-priority joblet.
	CHECK(num_unknown == 0);
	CHECK(num_out_of_order == 0);
	CHECK(num_removed == k_num_low_joblets + k_num_realtime_joblets);

	// Return all cached free entries so the final free-entry count equals full tree capacity.
	for (thread_context_t& context : contexts)
		context.flush();

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == k_num_subtrees * tree_t::k_num_joblets_per_subtree);
}
