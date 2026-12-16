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

// The descent bias starts each scan where the context last stopped rather than at bit 0.
// The tree seeds the initial lane from a zero-based counter, so the first context on a fresh
// tree starts at lane 0. These tests check both the initial lane and the sequence that follows
// so a seed change reports a distinct failure.
//
// An add does not advance the allocation hint, so a fresh context takes the lowest free slot
// each time. The i-th add into an empty subtree lands in slot i, which lets these tests map
// joblet indices directly to leaves and lanes.

TEST_CASE("tree descent bias drains in one pass", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	// Two full leaves force the scan to cross a leaf boundary and wrap back to skipped slots.
	static constexpr uint32_t k_num_joblets = 128;

	std::vector<joblet_t> joblets(k_num_joblets);
	for (uint32_t i = 0; i < k_num_joblets; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// Count removals in one pass. A scan that fails to wrap strands bits below its start and
	// returns nullptr early while work remains in the tree.
	uint32_t num_removed = 0;
	std::vector<uint32_t> num_times_removed(k_num_joblets, 0);

	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();

		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)k_num_joblets);

		++num_times_removed[uint32_t(index)];
		++num_removed;
	}

	CHECK(num_removed == k_num_joblets);

	uint32_t num_missed = 0;
	uint32_t num_duplicated = 0;
	for (uint32_t i = 0; i < k_num_joblets; ++i)
	{
		if (num_times_removed[i] == 0)
			++num_missed;
		else if (num_times_removed[i] != 1)
			++num_duplicated;
	}

	CHECK(num_missed == 0);
	CHECK(num_duplicated == 0);

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	// Flush cached free entries so the tree destructor finds every entry free.
	// See joblet_thread_context_t::flush.
	main_context.flush();
}

TEST_CASE("tree descent bias rotates within a leaf", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	// One full leaf isolates the joblet lane bias from leaf selection.
	static constexpr uint32_t k_num_joblets = 64;

	std::vector<joblet_t> joblets(k_num_joblets);
	for (uint32_t i = 0; i < k_num_joblets; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	std::vector<uint32_t> removal_order;
	removal_order.reserve(k_num_joblets);

	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();

		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)k_num_joblets);

		removal_order.push_back(uint32_t(index));
	}

	REQUIRE(removal_order.size() == k_num_joblets);

	// The bias advances one slot past each removal, so a leaf drains in slot order with one wrap.
	// The first context on a fresh tree starts at lane 0. Check both the start lane and the
	// cyclic sequence separately so a seed change stands out from a wrap bug.
	const uint32_t first = removal_order[0];
	uint32_t num_out_of_order = 0;

	CHECK(first == 0);

	for (uint32_t i = 0; i < k_num_joblets; ++i)
	{
		if (removal_order[i] != (first + i) % k_num_joblets)
			++num_out_of_order;
	}

	CHECK(num_out_of_order == 0);

	main_context.flush();
}

TEST_CASE("tree descent bias does not starve a high leaf", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	// One full leaf plus one joblet in the second leaf. Each cycle removes one joblet and adds
	// it back, so the free entry cache and allocation hint reuse slots in the same leaf.
	// The descent bias advances past each removed slot so leaf 0 cannot starve leaf 1.
	static constexpr uint32_t k_num_joblets = 65;

	std::vector<joblet_t> joblets(k_num_joblets);
	for (uint32_t i = 0; i < k_num_joblets; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// Without descent bias, a lowest-set-bit scan always picks the re-added joblet in leaf 0 and
	// never reaches joblets[64]. Two full passes over the population must visit every joblet.
	static constexpr uint32_t k_num_removals = k_num_joblets * 2;

	std::vector<uint32_t> num_times_removed(k_num_joblets, 0);

	for (uint32_t i = 0; i < k_num_removals; ++i)
	{
		joblet_t* joblet = tree.try_remove(main_context);

		REQUIRE(joblet != nullptr);

		const std::ptrdiff_t index = joblet - joblets.data();

		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)k_num_joblets);

		++num_times_removed[uint32_t(index)];

		tree.add(main_context, *joblet, (uint32_t)joblet_priority_t::normal);
	}

	uint32_t num_never_removed = 0;
	for (uint32_t i = 0; i < k_num_joblets; ++i)
	{
		if (num_times_removed[i] == 0)
			++num_never_removed;
	}

	CHECK(num_never_removed == 0);

	// Check the lone joblet in leaf 1 explicitly because a lowest-set-bit scan never reaches it.
	CHECK(num_times_removed[k_num_joblets - 1] != 0);

	while (tree.try_remove(main_context) != nullptr)
		;

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	main_context.flush();
}

// Models bm_fairness_one_subtree after thieves capture their windows. One context fills a
// subtree, a thief removes and holds a fixed count of joblets, and owner contexts alternate
// add-and-remove steps. Because the population stays constant and each add reuses the slot
// that its own removal released, the walk repeats on every lap.
//
// A residency step that fires on a global removal count locks in phase with the leaf boundary
// when a capture leaves one leaf short. For about half of capture sizes, that phase causes the
// step to skip part of a full leaf on every lap. This helper runs single-threaded because the
// phase lock is deterministic.
//
// Returns the count of uncaptured joblets that no removal visits in the second half of the run.
// Two owners need the first half to settle into their steady cycle.
static uint32_t count_static_population_never_removed(uint32_t num_joblets, uint32_t num_owners, uint32_t num_captured, uint32_t num_inflight)
{
	static constexpr uint32_t k_max_num_owners = 2;

	// An index past the last subtree aliases subtree 0 on a distinct lane, so the second owner
	// starts partway into another leaf. This matches the aliased layout of bm_fairness_one_subtree.
	static constexpr uint32_t k_owner_lane_stride = 7;

	// Eight laps per owner. The walk repeats after it settles, so more laps add no new states.
	const uint32_t num_removals_per_owner = 8 * num_joblets;

	REQUIRE(num_owners <= k_max_num_owners);

	std::vector<joblet_t> joblets(num_joblets);

	tree_t tree(1);

	thread_context_t owner_contexts[k_max_num_owners];
	for (uint32_t owner_index = 0; owner_index < num_owners; ++owner_index)
		REQUIRE(owner_contexts[owner_index].initialize(tree, owner_index * k_owner_lane_stride));

	// Bind the thief to subtree 0 so it starts on the first owner's lane and captures the lowest slots.
	thread_context_t thief_context(tree, 0);

	for (uint32_t i = 0; i < num_joblets; ++i)
		tree.add(owner_contexts[0], joblets[i], (uint32_t)joblet_priority_t::normal);

	std::vector<joblet_t*> captured;
	std::vector<bool> is_captured(num_joblets, false);

	for (uint32_t i = 0; i < num_captured; ++i)
	{
		joblet_t* joblet = tree.try_remove(thief_context);

		REQUIRE(joblet != nullptr);

		captured.push_back(joblet);
		is_captured[uint32_t(joblet - joblets.data())] = true;
	}

	// Flush the thief so its captured slots return to the free masks before owners add.
	thief_context.flush();

	std::vector<std::vector<joblet_t*>> inflight(num_owners, std::vector<joblet_t*>(num_inflight, nullptr));

	for (uint32_t owner_index = 0; owner_index < num_owners; ++owner_index)
	{
		for (uint32_t i = 0; i < num_inflight; ++i)
		{
			inflight[owner_index][i] = tree.try_remove(owner_contexts[owner_index]);

			REQUIRE(inflight[owner_index][i] != nullptr);
		}
	}

	std::vector<uint32_t> num_times_removed(num_joblets, 0);

	uint32_t cursor = 0;
	for (uint32_t i = 0; i < num_removals_per_owner; ++i)
	{
		for (uint32_t owner_index = 0; owner_index < num_owners; ++owner_index)
		{
			thread_context_t& owner_context = owner_contexts[owner_index];

			tree.add(owner_context, *inflight[owner_index][cursor], (uint32_t)joblet_priority_t::normal);

			joblet_t* joblet = tree.try_remove(owner_context);

			REQUIRE(joblet != nullptr);

			if (i >= num_removals_per_owner / 2)
				++num_times_removed[uint32_t(joblet - joblets.data())];

			inflight[owner_index][cursor] = joblet;
		}

		cursor = (cursor + 1 < num_inflight) ? (cursor + 1) : 0;
	}

	uint32_t num_never_removed = 0;
	for (uint32_t i = 0; i < num_joblets; ++i)
	{
		if (!is_captured[i] && num_times_removed[i] == 0)
			++num_never_removed;
	}

	for (joblet_t* joblet : captured)
		tree.add(thief_context, *joblet, (uint32_t)joblet_priority_t::normal);

	for (uint32_t owner_index = 0; owner_index < num_owners; ++owner_index)
	{
		for (joblet_t* joblet : inflight[owner_index])
			tree.add(owner_contexts[owner_index], *joblet, (uint32_t)joblet_priority_t::normal);
	}

	while (tree.try_remove(owner_contexts[0]) != nullptr)
		;

	REQUIRE(tree.get_stats().num_total_joblets == 0);

	for (uint32_t owner_index = 0; owner_index < num_owners; ++owner_index)
		owner_contexts[owner_index].flush();

	thief_context.flush();

	return num_never_removed;
}

	// Report one summary check with the first failure instead of 256 per-configuration checks.
static void check_static_population_sweep(uint32_t num_joblets, uint32_t num_owners)
{
	static constexpr uint32_t k_max_num_captured = 128;

	uint32_t num_failures = 0;
	uint32_t first_failure_num_captured = 0;
	uint32_t first_failure_num_inflight = 0;
	uint32_t first_failure_num_never_removed = 0;

	for (uint32_t num_inflight : { 1U, 4U })
	{
		for (uint32_t num_captured = 0; num_captured < k_max_num_captured; ++num_captured)
		{
			const uint32_t num_never_removed = count_static_population_never_removed(num_joblets, num_owners, num_captured, num_inflight);

			if (num_never_removed != 0)
			{
				if (num_failures == 0)
				{
					first_failure_num_captured = num_captured;
					first_failure_num_inflight = num_inflight;
					first_failure_num_never_removed = num_never_removed;
				}

				++num_failures;
			}
		}
	}

	INFO("first failure: " << first_failure_num_captured << " captured, " << first_failure_num_inflight
		<< " in flight, " << first_failure_num_never_removed << " joblets never removed");
	CHECK(num_failures == 0);
}

// These populations and the owner lane stride come from measurements against a global-count
// residency step: 126 of 256 configurations starved at 512 joblets (1 owner) and at 1024 joblets
// (2 owners). Re-measure against that baseline before you change these parameters.
TEST_CASE("tree descent bias reaches every leaf of a static population", "[joblet_tree][unit]")
{
	check_static_population_sweep(8 * tree_t::k_num_joblets_per_leaf_node, 1);
}

TEST_CASE("tree descent bias reaches every leaf of a static population with two contexts", "[joblet_tree][unit]")
{
	check_static_population_sweep(16 * tree_t::k_num_joblets_per_leaf_node, 2);
}
