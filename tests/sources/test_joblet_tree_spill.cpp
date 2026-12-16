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

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// Allocation tests stop at the last free entry. These tests add work past capacity, where an add
// must either evict lower-priority work or park a joblet on a spill list instead of dropping it.

TEST_CASE("tree spills and recovers single threaded", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_spilled_joblets = 512;
	static constexpr uint32_t k_num_test_joblets_total = k_num_joblets_per_subtree + k_num_spilled_joblets;

	tree_t tree(1);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_test_joblets_total);

	// The tree has one subtree, so no neighbor exists to borrow from. Every joblet past capacity spills.
	for (uint32_t i = 0; i < k_num_test_joblets_total; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 1);
	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_test_joblets_total);
	CHECK(stats.num_spilled_joblets == k_num_spilled_joblets);

	// Every joblet uses the same priority, so no lower priority exists to evict. Every overflow spills the new joblet.
#if defined(JOBLET_EVICTION_STATS)
	CHECK(stats.num_evictions == 0);
#endif

	// Every entry holds a joblet while the tree overflows. Spilled joblets hold no entry, so the
	// accounted entry count still equals the tree capacity.
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Each joblet must return once, whether it spilled or not. This test checks the returned set and
	// ignores order, because spilled joblets carry no ordering guarantee. See
	// test_joblet_tree_spill_order.cpp for the internal drain order within one priority.
	std::vector<bool> joblet_removed(joblets.size());
	uint32_t num_removed = 0;
	uint32_t num_removed_twice = 0;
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

		if (joblet_removed[index])
			++num_removed_twice;

		joblet_removed[index] = true;
		++num_removed;
	}

	CHECK(num_unknown == 0);
	CHECK(num_removed_twice == 0);
	CHECK(num_removed == k_num_test_joblets_total);

	// Flush main_context so it returns the entries it released during the drain. Cached entries appear
	// in neither free nor occupied counts, and the refill below needs every entry. See
	// joblet_thread_context_t::flush.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);

	// A removal hands its slot directly to a spilled joblet instead of releasing it. A bug in that
	// handoff leaks the slot while joblet counts still match, so this check catches it.
	CHECK(stats.num_free_entries == k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Refill the tree to capacity to confirm that the handoff path neither leaked nor duplicated a
	// slot. A leaked slot causes an early spill, and a duplicate slot overwrites a resident joblet.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);
	CHECK(stats.num_spilled_joblets == 0);

	num_removed = 0;
	while (tree.try_remove(main_context) != nullptr)
		num_removed++;

	CHECK(num_removed == k_num_joblets_per_subtree);

	main_context.flush();
}

TEST_CASE("tree evicts lower priority work when full", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree + 1);
	joblet_t& late_joblet = joblets[k_num_joblets_per_subtree];

	// Fill the tree with low-priority work so the realtime add below must evict a resident joblet.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::low);

	tree.add(main_context, late_joblet, (uint32_t)joblet_priority_t::realtime);

	tree_stats_t stats = tree.get_stats();

	// The realtime joblet must take a slot in the tree and displace one low-priority joblet to the
	// spill list.
	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree + 1);
	CHECK(stats.num_spilled_joblets == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_joblets_per_subtree);

	// The four counts above match even if the realtime joblet spilled itself. This check confirms that
	// an eviction occurred.
#if defined(JOBLET_EVICTION_STATS)
	CHECK(stats.num_evictions == 1);
#endif

	// An eviction reuses the slot it reserves instead of releasing it, so the tree stays full with
	// every entry accounted for.
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Confirm that the realtime joblet returns first.
	joblet_t* first_removed = tree.try_remove(main_context);

	CHECK(first_removed == &late_joblet);

	uint32_t num_removed = 1;
	while (tree.try_remove(main_context) != nullptr)
		num_removed++;

	CHECK(num_removed == k_num_joblets_per_subtree + 1);

	// Flush main_context so it returns all released entries before the next fill.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Test the reverse case. The tree holds only realtime work, so a low-priority add cannot evict
	// anything and must spill.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::realtime);

	tree.add(main_context, late_joblet, (uint32_t)joblet_priority_t::low);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree + 1);
	CHECK(stats.num_spilled_joblets == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == k_num_joblets_per_subtree);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 1);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// The low-priority joblet spills without an eviction, so the cumulative eviction count stays at 1.
#if defined(JOBLET_EVICTION_STATS)
	CHECK(stats.num_evictions == 1);
#endif

	// The first removal hands its slot to the spilled low-priority joblet at its own priority, so it
	// returns last.
	joblet_t* last_removed = nullptr;
	num_removed = 0;

	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		last_removed = joblet;
		num_removed++;
	}

	CHECK(num_removed == k_num_joblets_per_subtree + 1);
	CHECK(last_removed == &late_joblet);

	main_context.flush();

#if defined(JOBLET_EVICTION_STATS)
	// The eviction count tracks the lifetime of one tree, so a new tree starts at zero.
	tree_t new_tree(1);
	CHECK(new_tree.get_stats().num_evictions == 0);
#endif
}

TEST_CASE("tree spill list integrity multi threaded", "[joblet_tree][unit]")
{
	// Repeat this test to expose races across runs.
	int iteration = GENERATE(range(0, 20)); (void)iteration;

	tree_t tree(1);

	thread_context_t main_context(tree);

	// Add twice the capacity of one subtree so roughly half of the joblets spill. Use one subtree so
	// all four threads contend on the same spill lists and claim. Mixed priorities force adds to evict
	// when the tree fills, which races reservations against removals for the same slots.
	static constexpr uint32_t k_num_churn_threads = 4;
	static constexpr uint32_t k_num_adds_per_thread = (k_num_joblets_per_subtree * 2) / k_num_churn_threads;
	static constexpr uint32_t k_num_test_joblets_total = k_num_churn_threads * k_num_adds_per_thread;
	static constexpr uint32_t k_num_empty_removals_before_giving_up = 1024;

	std::vector<joblet_t> joblets(k_num_test_joblets_total);
	std::vector<std::atomic<bool>> joblet_removed(joblets.size());
	std::atomic<uint32_t> num_removed(0);
	std::atomic<uint32_t> num_removed_twice(0);
	std::atomic<uint32_t> num_unknown(0);

	// Catch2 macros are not thread-safe, so workers record anomalies here for the main thread to check
	// after join.
	auto consume_joblet = [&](joblet_t* joblet)
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
			num_unknown.fetch_add(1, std::memory_order_relaxed);
		else if (joblet_removed[index].exchange(true, std::memory_order_acq_rel))
			num_removed_twice.fetch_add(1, std::memory_order_relaxed);

		num_removed.fetch_add(1, std::memory_order_relaxed);
	};

	// Fill the tree before draining it. Interleaved removals prevent the tree from filling, which would
	// skip concurrent spills and claim contention.
	{
		std::vector<std::thread> workers;
		workers.reserve(k_num_churn_threads);

		for (uint32_t thread_index = 0; thread_index < k_num_churn_threads; ++thread_index)
		{
			const uint32_t joblet_offset = thread_index * k_num_adds_per_thread;

			workers.emplace_back([&tree, &joblets, joblet_offset]()
			{
				thread_context_t context(tree);

				for (uint32_t i = 0; i < k_num_adds_per_thread; ++i)
					tree.add(context, joblets[joblet_offset + i], (i % k_num_priorities));
			});
		}

		for (std::thread& worker : workers)
			worker.join();
	}

	tree_stats_t stats = tree.get_stats();

	// No joblet may drop when the tree overflows, and evictions keep the tree full. Each worker context
	// returns its cached free entries on exit, so those entries remain free while an equal number of
	// joblets wait on the spill list. See joblet_thread_context_t::flush.
	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_free_entries <= k_num_churn_threads * tree_t::k_num_cached_free_entries);
	CHECK(stats.num_spilled_joblets == k_num_test_joblets_total - (k_num_joblets_per_subtree - stats.num_free_entries));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	{
		std::vector<std::thread> workers;
		workers.reserve(k_num_churn_threads);

		for (uint32_t thread_index = 0; thread_index < k_num_churn_threads; ++thread_index)
		{
			workers.emplace_back([&]()
			{
				thread_context_t context(tree);

				uint32_t num_empty_removals = 0;

				while (num_empty_removals < k_num_empty_removals_before_giving_up)
				{
					joblet_t* joblet = tree.try_remove(context);
					if (joblet == nullptr)
					{
						++num_empty_removals;
						continue;
					}

					num_empty_removals = 0;
					consume_joblet(joblet);
				}
			});
		}

		for (std::thread& worker : workers)
			worker.join();
	}

	// All worker threads have joined, so this single-threaded sweep removes any remaining joblets.
	while (joblet_t* joblet = tree.try_remove(main_context))
		consume_joblet(joblet);

	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed_twice.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed.load(std::memory_order_relaxed) == k_num_test_joblets_total);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);

	// Flush main_context so it returns its cached entries, then refill to capacity. A slot lost during
	// spill handoff does not affect the joblet counts above, but it causes this refill to spill early.
	main_context.flush();

	std::vector<joblet_t> refill(k_num_joblets_per_subtree);
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, refill[i], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);
	CHECK(stats.num_spilled_joblets == 0);

	while (tree.try_remove(main_context) != nullptr)
		;

	main_context.flush();
}

TEST_CASE("tree spills and evicts across subtrees", "[joblet_tree][unit]")
{
	// Single-subtree tests never reach cross-subtree spill scans or cross-subtree slot handoffs. This
	// test uses three subtrees with one priority each so a removal from the realtime subtree must walk
	// to another subtree to find spilled work.
	//
	// Eviction stays local to the subtree that adds, so high-priority adds through normal_context
	// displace normal work rather than the low-priority work in subtree 2. This test verifies that the
	// cross-subtree spill scan and slot handoff work when the spill list and freed slot belong to
	// different subtrees.
	static constexpr uint32_t k_num_subtrees = 3;
	static constexpr uint32_t k_num_evicting_adds = 64;

	// Group joblets by priority in the array so a pointer offset identifies the priority of each
	// removed joblet.
	static constexpr uint32_t k_realtime_start = 0;
	static constexpr uint32_t k_normal_start = k_realtime_start + k_num_joblets_per_subtree;
	static constexpr uint32_t k_low_start = k_normal_start + k_num_joblets_per_subtree;
	static constexpr uint32_t k_high_start = k_low_start + k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_test_joblets_total = k_high_start + k_num_evicting_adds;

	tree_t tree(k_num_subtrees);

	// Initialize contexts in order so they bind to subtrees 0, 1, and 2 in sequence.
	thread_context_t realtime_context;
	thread_context_t normal_context;
	thread_context_t low_context;

	REQUIRE(realtime_context.initialize(tree) == true);
	REQUIRE(normal_context.initialize(tree) == true);
	REQUIRE(low_context.initialize(tree) == true);

	std::vector<joblet_t> joblets(k_num_test_joblets_total);

	// Each context fills its own subtree exactly, so no add borrows a slot and each subtree holds one
	// priority.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(realtime_context, joblets[k_realtime_start + i], (uint32_t)joblet_priority_t::realtime);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(normal_context, joblets[k_normal_start + i], (uint32_t)joblet_priority_t::normal);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(low_context, joblets[k_low_start + i], (uint32_t)joblet_priority_t::low);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == k_num_subtrees);
	CHECK(stats.num_total_joblets == k_num_subtrees * k_num_joblets_per_subtree);
	CHECK(stats.num_free_entries == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Add high-priority joblets through normal_context. The tree is full, so each add fails to borrow,
	// evicts a normal joblet from subtree 1, and parks that victim on subtree 1's spill list.
	for (uint32_t i = 0; i < k_num_evicting_adds; ++i)
		tree.add(normal_context, joblets[k_high_start + i], (uint32_t)joblet_priority_t::high);

	stats = tree.get_stats();

	// The tree stays full and counts spilled joblets at their own priority, so all priority totals
	// include both resident and spilled work.
	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_spilled_joblets == k_num_evicting_adds);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == k_num_joblets_per_subtree);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == k_num_evicting_adds);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_joblets_per_subtree);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_joblets_per_subtree);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Confirm that each high-priority add evicted a resident joblet instead of spilling itself.
#if defined(JOBLET_EVICTION_STATS)
	CHECK(stats.num_evictions == k_num_evicting_adds);
#endif

	// Map each array range to its expected removal order: realtime, high, normal, then low.
	auto removal_rank = [](uint32_t index) -> uint32_t
	{
		if (index < k_normal_start)
			return 0;	// realtime
		if (index < k_low_start)
			return 2;	// normal
		if (index < k_high_start)
			return 3;	// low
		return 1;	// high
	};

	// Drain through realtime_context, whose subtree has an empty spill list. Its removals must scan
	// other subtrees to find the displaced normal joblets on subtree 1, or those joblets strand.
	std::vector<uint32_t> num_times_removed(joblets.size(), 0);
	uint32_t num_removed = 0;
	uint32_t num_unknown = 0;
	uint32_t num_out_of_order = 0;
	uint32_t previous_rank = 0;

	while (joblet_t* joblet = tree.try_remove(realtime_context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
		{
			++num_unknown;
			++num_removed;
			continue;
		}

		// A spilled joblet re-enters the tree at its own priority when a removal hands it a slot. The
		// evicted normal joblets must therefore return in the normal band, not out of order.
		const uint32_t rank = removal_rank(uint32_t(index));
		if (rank < previous_rank)
			++num_out_of_order;

		previous_rank = rank;

		++num_times_removed[uint32_t(index)];
		++num_removed;
	}

	CHECK(num_unknown == 0);
	CHECK(num_out_of_order == 0);
	CHECK(num_removed == k_num_test_joblets_total);

	uint32_t num_missed = 0;
	uint32_t num_duplicated = 0;
	for (uint32_t i = 0; i < k_num_test_joblets_total; ++i)
	{
		if (num_times_removed[i] == 0)
			++num_missed;
		else if (num_times_removed[i] != 1)
			++num_duplicated;
	}

	CHECK(num_missed == 0);
	CHECK(num_duplicated == 0);

	// Flush all contexts so every released entry returns to its subtree before the refill below.
	stats = flushed_stats(tree, { &realtime_context, &normal_context, &low_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_subtrees * k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// A removal that hands a slot to another subtree's spilled joblet publishes into the slot's own
	// subtree masks. Refill each subtree through its own context to confirm that no subtree lost an
	// entry to another subtree.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(realtime_context, joblets[k_realtime_start + i], (uint32_t)joblet_priority_t::normal);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(normal_context, joblets[k_normal_start + i], (uint32_t)joblet_priority_t::normal);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(low_context, joblets[k_low_start + i], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_subtrees * k_num_joblets_per_subtree);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	while (tree.try_remove(realtime_context) != nullptr)
		;

	realtime_context.flush();
	normal_context.flush();
	low_context.flush();
}

TEST_CASE("tree spills rather than evicting across subtrees", "[joblet_tree][unit]")
{
	// Eviction only displaces work in the subtree of the context that adds. Here the tree is full,
	// subtree 0 holds only high-priority work, and subtree 1 holds low-priority work. Normal-priority
	// adds through high_context must spill instead of evicting from subtree 1.
	//
	// Only the eviction count in the eviction_stats build variant distinguishes spilling from
	// cross-subtree eviction, because all other counts and removal order match either way. See
	// docs/details/spill_list.md for the rationale.
	static constexpr uint32_t k_num_subtrees = 2;
	static constexpr uint32_t k_num_spilling_adds = 64;

	static constexpr uint32_t k_high_start = 0;
	static constexpr uint32_t k_low_start = k_high_start + k_num_joblets_per_subtree;
	static constexpr uint32_t k_normal_start = k_low_start + k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_test_joblets_total = k_normal_start + k_num_spilling_adds;

	tree_t tree(k_num_subtrees);

	// Initialize contexts in order so high_context owns subtree 0 and low_context owns subtree 1.
	thread_context_t high_context;
	thread_context_t low_context;

	REQUIRE(high_context.initialize(tree) == true);
	REQUIRE(low_context.initialize(tree) == true);

	std::vector<joblet_t> joblets(k_num_test_joblets_total);

	// Each context fills its own subtree exactly, so subtree 0 holds only high work and subtree 1 holds
	// only low work.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(high_context, joblets[k_high_start + i], (uint32_t)joblet_priority_t::high);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(low_context, joblets[k_low_start + i], (uint32_t)joblet_priority_t::low);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_subtrees * k_num_joblets_per_subtree);
	CHECK(stats.num_free_entries == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Add normal-priority work through high_context. Subtree 0 has no free slots and no lower-priority
	// work, so each add must spill.
	for (uint32_t i = 0; i < k_num_spilling_adds; ++i)
		tree.add(high_context, joblets[k_normal_start + i], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	// The tree stays full and holds the original joblets, while the normal-priority joblets wait on the
	// spill list.
	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_spilled_joblets == k_num_spilling_adds);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == k_num_joblets_per_subtree);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_spilling_adds);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == k_num_joblets_per_subtree);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Confirm that zero evictions occurred. A cross-subtree eviction rule would displace low-priority
	// work from subtree 1.
#if defined(JOBLET_EVICTION_STATS)
	CHECK(stats.num_evictions == 0);
#endif

	// Map each array range to its expected removal order: high, normal, then low.
	auto removal_rank = [](uint32_t index) -> uint32_t
	{
		if (index < k_low_start)
			return 0;	// high
		if (index < k_normal_start)
			return 2;	// low
		return 1;		// normal
	};

	// Each removal hands its freed slot to a spilled normal joblet at its own priority, so normal
	// joblets return before low joblets.
	std::vector<uint32_t> num_times_removed(joblets.size(), 0);
	uint32_t num_removed = 0;
	uint32_t num_unknown = 0;
	uint32_t num_out_of_order = 0;
	uint32_t previous_rank = 0;

	while (joblet_t* joblet = tree.try_remove(high_context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
		{
			++num_unknown;
			++num_removed;
			continue;
		}

		const uint32_t rank = removal_rank(uint32_t(index));
		if (rank < previous_rank)
			++num_out_of_order;

		previous_rank = rank;

		++num_times_removed[uint32_t(index)];
		++num_removed;
	}

	CHECK(num_unknown == 0);
	CHECK(num_out_of_order == 0);
	CHECK(num_removed == k_num_test_joblets_total);

	uint32_t num_missed = 0;
	uint32_t num_duplicated = 0;
	for (uint32_t i = 0; i < k_num_test_joblets_total; ++i)
	{
		if (num_times_removed[i] == 0)
			++num_missed;
		else if (num_times_removed[i] != 1)
			++num_duplicated;
	}

	CHECK(num_missed == 0);
	CHECK(num_duplicated == 0);

	// Flush both contexts so every released entry returns to its subtree before the refill below.
	stats = flushed_stats(tree, { &high_context, &low_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_subtrees * k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Refill each subtree through its own context to confirm that every slot returned to the subtree
	// that owns it.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(high_context, joblets[k_high_start + i], (uint32_t)joblet_priority_t::normal);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(low_context, joblets[k_low_start + i], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_subtrees * k_num_joblets_per_subtree);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	while (tree.try_remove(high_context) != nullptr)
		;

	high_context.flush();
	low_context.flush();
}
