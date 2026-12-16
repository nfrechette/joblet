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
#include <vector>

using namespace joblet;
using namespace joblet_test;

// Double-add of a joblet is a caller bug that only asserts in debug builds.
// This test verifies the other role of the joblet state word: it packs the spill list next pointer
// above bit 0, and a spilled joblet must return once and remain reusable afterward.
TEST_CASE("spilled joblet comes back once and is reusable", "[joblet][unit]")
{
	tree_t tree(1);

	thread_context_t main_context;
	REQUIRE(main_context.initialize(tree) == true);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree);

	// Fill the single subtree at one priority so the next add cannot displace any joblet and must spill.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	joblet_t spilled_joblet;

	tree.add(main_context, spilled_joblet, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree + 1);
	CHECK(stats.num_spilled_joblets == 1);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Count every removed joblet to verify that the spill list walk visits each node once with no
	// truncation or cycle.
	uint32_t num_removed = 0;
	uint32_t num_spilled_joblet_removed = 0;

	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		if (joblet == &spilled_joblet)
			++num_spilled_joblet_removed;

		++num_removed;
	}

	CHECK(num_spilled_joblet_removed == 1);
	CHECK(num_removed == k_num_joblets_per_subtree + 1);

	// Flush cached free entries back to the tree before slot accounting checks.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Verify that removal resets the state word so the caller can add the joblet again.
	// In debug builds, a stale state bit would trigger the double-add assert here.
	tree.add(main_context, spilled_joblet, (uint32_t)joblet_priority_t::high);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);

	CHECK(tree.try_remove(main_context) == &spilled_joblet);

	main_context.flush();
}
