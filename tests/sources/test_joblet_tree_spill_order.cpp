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

// Verify the internal FIFO drain order of a spill list within one priority. The public API makes no
// ordering guarantee among spilled joblets, but FIFO drain prevents a steady backlog from burying
// older spilled joblets.
//
// Spill list order is not directly observable through the public API because each removal hands its
// freed slot back to a spilled joblet. Both tests observe the order through the tree, and the first
// test relies on the descent bias scan order.

namespace
{
	// Number of joblets added past single-subtree capacity that must spill.
	constexpr uint32_t k_num_spilled_joblets = 512;
	constexpr uint32_t k_num_test_joblets_total = k_num_joblets_per_subtree + k_num_spilled_joblets;
}

TEST_CASE("tree drains a spill list in order single threaded", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	// The first k_num_joblets_per_subtree joblets fill the tree; the rest spill.
	std::vector<joblet_t> joblets(k_num_test_joblets_total);

	// One subtree with a fresh context starts at lane zero, so entry i holds joblet i.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// No priority sits below normal, so every overflow add spills onto the spill list in loop order.
	for (uint32_t i = k_num_joblets_per_subtree; i < k_num_test_joblets_total; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_spilled_joblets == k_num_spilled_joblets);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Each removal advances the descent bias past the entry it takes before it hands that entry to a
	// spilled joblet. The first 512 removals therefore seat the spilled joblets into entries 0..511 in
	// pop order behind the scan. The remaining removals drain entries 512..4095, wrap the bias back to
	// entry 0, and return the 512 re-seated joblets in pop order.
	std::vector<uint32_t> removal_order;
	removal_order.reserve(k_num_test_joblets_total);

	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();

		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)k_num_test_joblets_total);

		removal_order.push_back(uint32_t(index));
	}

	REQUIRE(removal_order.size() == k_num_test_joblets_total);

	// Resident joblets return in entry order.
	uint32_t num_residents_out_of_order = 0;

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
	{
		if (removal_order[i] != i)
			++num_residents_out_of_order;
	}

	CHECK(num_residents_out_of_order == 0);

	// Spilled joblets return oldest first. A LIFO stack would reverse this sequence.
	CHECK(removal_order[k_num_joblets_per_subtree] == k_num_joblets_per_subtree);

	uint32_t num_spilled_out_of_order = 0;

	for (uint32_t i = k_num_joblets_per_subtree; i < k_num_test_joblets_total; ++i)
	{
		if (removal_order[i] != i)
			++num_spilled_out_of_order;
	}

	CHECK(num_spilled_out_of_order == 0);

	// Flush main_context so it returns the entries released after the spill list emptied. See
	// joblet_thread_context_t::flush.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}

TEST_CASE("tree returns every spilled joblet under a steady backlog", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_test_joblets_total);

	for (uint32_t i = 0; i < k_num_test_joblets_total; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// Maintain a constant spill depth of k_num_spilled_joblets. Each pass removes one joblet, seats a
	// spilled joblet in its slot, and adds the removed joblet back onto the spill list. Four full
	// passes let a FIFO drain reach every joblet, whereas a LIFO stack buries older spilled joblets.
	static constexpr uint32_t k_num_passes = 4 * k_num_test_joblets_total;

	std::vector<bool> joblet_seen(joblets.size());
	uint32_t num_passes_run = 0;

	for (uint32_t pass = 0; pass < k_num_passes; ++pass)
	{
		// Single-threaded execution with pending work must never return nullptr. Break and let the
		// pass count check report any unexpected null.
		joblet_t* joblet = tree.try_remove(main_context);
		if (joblet == nullptr)
			break;

		const std::ptrdiff_t index = joblet - joblets.data();

		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)k_num_test_joblets_total);

		joblet_seen[size_t(index)] = true;
		++num_passes_run;

		tree.add(main_context, *joblet, (uint32_t)joblet_priority_t::normal);
	}

	CHECK(num_passes_run == k_num_passes);

	uint32_t num_seen = 0;
	for (size_t i = 0; i < joblet_seen.size(); ++i)
	{
		if (joblet_seen[i])
			++num_seen;
	}

	// Every joblet must run at least once. A LIFO stack only reaches the 4096 residents plus one
	// spilled joblet.
	CHECK(num_seen == k_num_test_joblets_total);

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_spilled_joblets == k_num_spilled_joblets);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Drain the tree so its destructor sees an empty tree.
	uint32_t num_removed = 0;
	while (tree.try_remove(main_context) != nullptr)
		++num_removed;

	CHECK(num_removed == k_num_test_joblets_total);

	main_context.flush();
}
