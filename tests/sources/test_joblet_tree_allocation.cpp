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

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// These tests cover subtree capacity exhaustion, entry borrow paths, and free-mask reachability.
// They observe the tree only through add, try_remove, and get_stats.
// They verify that the tree assigns each slot to one joblet at a time and loses no slots.

TEST_CASE("tree allocation exhaustion single threaded", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree + 1);

	// Fill the subtree to exact capacity so the allocator scans across every leaf and marks all leaves full.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 1);
	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_joblets_per_subtree);

	// A full subtree must report zero free entries with every slot accounted for.
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// An add past capacity must place the joblet on the spill list instead of a failure or bad slot.
	// Spilled joblets count in total joblets and in num_spilled_joblets.
	tree.add(main_context, joblets[k_num_joblets_per_subtree], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree + 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_joblets_per_subtree + 1);
	CHECK(stats.num_spilled_joblets == 1);

	// Drain the tree and verify that every joblet returns exactly once.
	// A total count alone cannot detect a duplicate slot assignment that overwrote a prior joblet.
	std::vector<bool> joblet_removed(joblets.size());
	uint32_t num_removed = 0;
	uint32_t num_removed_twice = 0;

	while (joblet_t* joblet = tree.try_remove(main_context))
	{
		auto It = std::find_if(joblets.begin(), joblets.end(), [&](joblet_t& j) { return &j == joblet; });
		CHECK(It != joblets.end());

		std::ptrdiff_t index = std::distance(joblets.begin(), It);
		if (joblet_removed[index])
			num_removed_twice++;

		joblet_removed[index] = true;
		num_removed++;
	}

	// The first removal seats the spilled joblet into the freed slot, so the drain returns all joblets.
	CHECK(num_removed_twice == 0);
	CHECK(num_removed == k_num_joblets_per_subtree + 1);
	CHECK(joblet_removed[k_num_joblets_per_subtree] == true);

	// Flush cached free entries from main_context so the accounting check below sees every slot.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_spilled_joblets == 0);

	CHECK(stats.num_free_entries == k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Refill to capacity to verify reachability through the free masks, not just the stat counters.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);

	num_removed = 0;
	while (tree.try_remove(main_context) != nullptr)
		num_removed++;

	CHECK(num_removed == k_num_joblets_per_subtree);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	main_context.flush();
}

TEST_CASE("tree allocation integrity multi threaded", "[joblet_tree][unit]")
{
	// Repeat the test to increase schedule coverage under contention.
	int iteration = GENERATE(range(0, 20)); (void)iteration;

	tree_t tree(1);

	thread_context_t main_context(tree);

	// Size the workload to one subtree so the tree cannot spill even if every concurrent removal misses.
	static constexpr uint32_t k_num_churn_threads = 4;
	static constexpr uint32_t k_num_adds_per_thread = k_num_joblets_per_subtree / k_num_churn_threads;

	// Use a distinct joblet for each add so the double-add guard cannot drop an add silently.
	std::vector<joblet_t> joblets(k_num_churn_threads * k_num_adds_per_thread);
	std::atomic<uint32_t> num_removed(0);

	// Pass the context as an argument because each thread must use its own context.
	auto worker_body = [&](thread_context_t& context, uint32_t joblet_offset)
	{
		for (uint32_t i = 0; i < k_num_adds_per_thread; ++i)
		{
			tree.add(context, joblets[joblet_offset + i], (uint32_t)joblet_priority_t::normal);

			// Concurrent removals may miss; the final drain collects the rest.
			if (tree.try_remove(context) != nullptr)
				num_removed.fetch_add(1, std::memory_order_relaxed);
		}
	};

	// All threads contend on one subtree's free masks to catch duplicate or lost slot allocations.
	// Keep Catch2 assertions on the main thread because Catch2 macros are not thread-safe.
	{
		std::vector<std::thread> workers;
		for (uint32_t worker_index = 0; worker_index < k_num_churn_threads - 1; ++worker_index)
		{
			const uint32_t joblet_offset = worker_index * k_num_adds_per_thread;

			workers.emplace_back([&tree, &worker_body, joblet_offset]()
			{
				thread_context_t worker_context(tree);

				worker_body(worker_context, joblet_offset);
			});
		}

		worker_body(main_context, (k_num_churn_threads - 1) * k_num_adds_per_thread);

		for (std::thread& worker : workers)
			worker.join();
	}

	while (tree.try_remove(main_context) != nullptr)
		num_removed.fetch_add(1, std::memory_order_relaxed);

	CHECK(num_removed == k_num_churn_threads * k_num_adds_per_thread);

	// Worker contexts flushed on exit, so flush main_context and verify full slot recovery.
	// The refill below confirms that no slot is lost or duplicated in the free masks.
	tree_stats_t drained_stats = flushed_stats(tree, { &main_context });

	CHECK(drained_stats.num_free_entries == k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(drained_stats) == tree_capacity(drained_stats));

	std::vector<joblet_t> refill(k_num_joblets_per_subtree);
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, refill[i], (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);

	while (tree.try_remove(main_context) != nullptr);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	main_context.flush();
}

TEST_CASE("tree borrows free entries from another subtree", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 2;
	static constexpr uint32_t k_num_tree_joblets = k_num_subtrees * k_num_joblets_per_subtree;

	tree_t tree(k_num_subtrees);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_tree_joblets);

	// Add two subtrees of joblets through one context so the second half must borrow from the neighbor subtree.
	auto fill_tree_from_one_thread = [&]()
	{
		std::thread worker([&tree, &joblets]()
		{
			thread_context_t context(tree);

			for (uint32_t i = 0; i < k_num_tree_joblets; ++i)
				tree.add(context, joblets[i], (uint32_t)joblet_priority_t::normal);
		});
		worker.join();
	};

	fill_tree_from_one_thread();

	tree_stats_t stats = tree.get_stats();

	// A count below k_num_tree_joblets means adds past the home subtree failed to borrow.
	CHECK(stats.num_subtrees == k_num_subtrees);
	CHECK(stats.num_total_joblets == k_num_tree_joblets);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_tree_joblets);

	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// A borrowed slot must publish into the lender subtree's work masks, not the borrower's masks.
	// Drain every joblet individually to verify that no joblet is unreachable or returned twice.
	// Compute each index by pointer subtraction to avoid a quadratic search.
	auto drain_tree = [&](uint32_t& out_num_removed, uint32_t& out_num_removed_twice, uint32_t& out_num_unknown)
	{
		std::vector<bool> joblet_removed(joblets.size());

		out_num_removed = 0;
		out_num_removed_twice = 0;
		out_num_unknown = 0;

		while (joblet_t* joblet = tree.try_remove(main_context))
		{
			const std::ptrdiff_t index = joblet - joblets.data();
			if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
			{
				++out_num_unknown;
				++out_num_removed;
				continue;
			}

			if (joblet_removed[index])
				++out_num_removed_twice;

			joblet_removed[index] = true;
			++out_num_removed;
		}
	};

	uint32_t num_removed = 0;
	uint32_t num_removed_twice = 0;
	uint32_t num_unknown = 0;

	drain_tree(num_removed, num_removed_twice, num_unknown);

	CHECK(num_unknown == 0);
	CHECK(num_removed_twice == 0);
	CHECK(num_removed == k_num_tree_joblets);

	// Flush main_context so both the stat check and the refill below see every freed slot.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == k_num_tree_joblets);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Refill to capacity to verify that each borrowed slot returned to its owner subtree's free mask.
	// The aggregate free count above cannot catch a slot released into the wrong subtree.
	fill_tree_from_one_thread();

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_tree_joblets);

	drain_tree(num_removed, num_removed_twice, num_unknown);

	CHECK(num_unknown == 0);
	CHECK(num_removed_twice == 0);
	CHECK(num_removed == k_num_tree_joblets);

	main_context.flush();
}

TEST_CASE("tree fills every subtree", "[joblet_tree][unit]")
{
	tree_t tree(k_max_subtrees);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_max_subtrees * k_num_joblets_per_subtree);

	// Run one worker per subtree sequentially so round-robin assignment gives each worker a distinct subtree.
	// This tests high root-bit shifts, subtree base offsets, and exhaustion across all 64 subtrees.
	auto fill_every_subtree = [&]()
	{
		for (uint32_t subtree_index = 0; subtree_index < k_max_subtrees; ++subtree_index)
		{
			const uint32_t joblet_offset = subtree_index * k_num_joblets_per_subtree;

			std::thread worker([&tree, &joblets, joblet_offset]()
			{
				thread_context_t context(tree);

				for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
					tree.add(context, joblets[joblet_offset + i], (uint32_t)joblet_priority_t::normal);
			});
			worker.join();
		}
	};

	// Accumulate counts instead of per-joblet assertions to keep test output small.
	// Compute each index by pointer subtraction to avoid a quadratic search.
	auto drain_tree = [&](uint32_t& out_num_removed, uint32_t& out_num_removed_twice, uint32_t& out_num_unknown)
	{
		std::vector<bool> joblet_removed(joblets.size());

		out_num_removed = 0;
		out_num_removed_twice = 0;
		out_num_unknown = 0;

		while (joblet_t* joblet = tree.try_remove(main_context))
		{
			const std::ptrdiff_t index = joblet - joblets.data();
			if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
			{
				++out_num_unknown;
				++out_num_removed;
				continue;
			}

			if (joblet_removed[index])
				++out_num_removed_twice;

			joblet_removed[index] = true;
			++out_num_removed;
		}
	};

	fill_every_subtree();

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == k_max_subtrees);
	CHECK(stats.num_total_joblets == k_max_subtrees * k_num_joblets_per_subtree);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_max_subtrees * k_num_joblets_per_subtree);

	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Drain from main_context so one context steals entries from every other subtree.
	uint32_t num_removed = 0;
	uint32_t num_removed_twice = 0;
	uint32_t num_unknown = 0;

	drain_tree(num_removed, num_removed_twice, num_unknown);

	CHECK(num_unknown == 0);
	CHECK(num_removed_twice == 0);
	CHECK(num_removed == k_max_subtrees * k_num_joblets_per_subtree);

	// Flush main_context so every stolen slot returns to its owner subtree before the refill.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == k_max_subtrees * k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Refill every subtree to verify that thieves returned stolen entries to their owner subtrees.
	// If any entry moved to the wrong subtree, the refill cannot reach full capacity without a spill.
	fill_every_subtree();

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_max_subtrees * k_num_joblets_per_subtree);

	drain_tree(num_removed, num_removed_twice, num_unknown);

	CHECK(num_unknown == 0);
	CHECK(num_removed_twice == 0);
	CHECK(num_removed == k_max_subtrees * k_num_joblets_per_subtree);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	main_context.flush();
}

// Regression test for the free-leaf mask invariant: a set bit may lie, a cleared bit may not.
// A cleared parent bit over a non-full leaf strands every free slot in that leaf.
// Release must set the parent free-leaf bit unconditionally so it cannot lose a race with a scan
// that clears that bit.
//
// The check below tests reachability by refill, not stat accounting.
// get_stats still counts free slots in a stranded leaf, so num_free_entries stays accurate.
// A full refill exposes a stranded leaf because the tree runs out of reachable slots and spills.
TEST_CASE("tree strands no free entries under oversubscription", "[joblet_tree][unit]")
{
	// Oversubscribe two subtrees so threads contend on the same leaves and cross into borrow paths.
	static constexpr uint32_t k_num_subtrees = 2;
	static constexpr uint32_t k_num_churn_per_thread = 8192;
	static constexpr uint32_t k_num_iterations = 24;
	static constexpr uint32_t k_capacity = k_num_subtrees * k_num_joblets_per_subtree;

	uint32_t num_threads = std::thread::hardware_concurrency() * 2;
	if (num_threads == 0)
		num_threads = 8;

	uint32_t num_spilled = 0;
	uint32_t num_refilled = k_capacity;
	uint32_t first_failed_iteration = 0;
	bool stranded = false;

	for (uint32_t iteration = 0; iteration < k_num_iterations && !stranded; ++iteration)
	{
		tree_t tree(k_num_subtrees);

		std::vector<joblet_t> churn(size_t(num_threads) * k_num_churn_per_thread);

		// Churn adds and removals across the full-leaf boundary so releases race against scan clears.
		{
			std::vector<std::thread> workers;
			workers.reserve(num_threads);

			for (uint32_t thread_index = 0; thread_index < num_threads; ++thread_index)
			{
				workers.emplace_back([&tree, &churn, thread_index]()
				{
					thread_context_t context(tree);

					const uint32_t joblet_offset = thread_index * k_num_churn_per_thread;

					for (uint32_t i = 0; i < k_num_churn_per_thread; ++i)
					{
						tree.add(context, churn[joblet_offset + i], (i % k_num_priorities));
						tree.try_remove(context);
					}
				});
			}

			for (std::thread& worker : workers)
				worker.join();
		}

		// Drain every subtree so the refill below starts from an empty tree.
		for (uint32_t index = 0; index < k_num_subtrees && tree.get_stats().num_total_joblets != 0; ++index)
		{
			thread_context_t local_context(tree);

			while (tree.try_remove(local_context) != nullptr)
				;
		}

		REQUIRE(tree.get_stats().num_total_joblets == 0);

		// Refill to capacity with one thread per subtree to verify that every slot is reachable.
		std::vector<joblet_t> fill(k_capacity);

		{
			std::vector<std::thread> workers;
			workers.reserve(k_num_subtrees);

			for (uint32_t subtree_index = 0; subtree_index < k_num_subtrees; ++subtree_index)
			{
				const uint32_t joblet_offset = subtree_index * k_num_joblets_per_subtree;

				workers.emplace_back([&tree, &fill, joblet_offset]()
				{
					thread_context_t context(tree);

					for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
						tree.add(context, fill[joblet_offset + i], (uint32_t)joblet_priority_t::normal);
				});
			}

			for (std::thread& worker : workers)
				worker.join();
		}

		const tree_stats_t stats = tree.get_stats();

		// A stranded leaf forces a spill or leaves the total below full capacity.
		num_spilled = stats.num_spilled_joblets;
		num_refilled = stats.num_total_joblets;
		stranded = num_spilled != 0 || num_refilled != k_capacity;
		first_failed_iteration = iteration;

		for (uint32_t index = 0; index < k_num_subtrees && tree.get_stats().num_total_joblets != 0; ++index)
		{
			thread_context_t local_context(tree);

			while (tree.try_remove(local_context) != nullptr)
				;
		}

		CHECK(tree.get_stats().num_total_joblets == 0);
	}

	INFO("iteration " << first_failed_iteration);
	CHECK(num_spilled == 0);
	CHECK(num_refilled == k_capacity);
}

// Regression test for the free-subtree mask that the borrow scan reads.
// A cleared bit over a non-full subtree hides its slots from other subtrees and causes early spills.
//
// The leaf test above never fills a whole subtree, so it never writes the free-subtree mask.
// Here releasers drain and flush subtree 0 while borrowers on full subtree 3 borrow those slots back.
// Subtrees 1 and 2 act as a backstop when subtree 0 is temporarily full.
//
// Borrowers may lead releasers by at most one subtree.
// That lead forces borrowers to find subtree 0 full and clear its free-subtree bit.
// The bound keeps the backstop within capacity so the churn itself never spills.
// Afterward, one thread on subtree 3 refills the whole tree and can reach subtree 0 only via the mask.
TEST_CASE("tree strands no free subtrees under oversubscription", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_lender_subtree_index = 0;
	static constexpr uint32_t k_borrower_subtree_index = 3;
	static constexpr uint32_t k_num_removals = k_num_joblets_per_subtree * 2;
	static constexpr uint32_t k_max_borrow_lead = k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_iterations = 64;
	static constexpr uint32_t k_capacity = k_num_subtrees * k_num_joblets_per_subtree;

	uint32_t num_threads_per_side = std::thread::hardware_concurrency();
	if (num_threads_per_side == 0)
		num_threads_per_side = 4;

	uint32_t num_spilled = 0;
	uint32_t num_refilled = k_capacity;
	uint32_t first_failed_iteration = 0;
	bool stranded = false;

	std::vector<joblet_t> prefill(size_t(2) * k_num_joblets_per_subtree);
	std::vector<joblet_t> borrowed(k_num_removals);
	std::vector<joblet_t> fill(k_capacity);

	for (uint32_t iteration = 0; iteration < k_num_iterations && !stranded; ++iteration)
	{
		tree_t tree(k_num_subtrees);

		// Start with the lender and borrower subtrees full and the backstop subtrees empty.
		{
			thread_context_t lender_context(tree, k_lender_subtree_index);
			thread_context_t borrower_context(tree, k_borrower_subtree_index);

			for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
			{
				tree.add(lender_context, prefill[i], (uint32_t)joblet_priority_t::normal);
				tree.add(borrower_context, prefill[k_num_joblets_per_subtree + i], (uint32_t)joblet_priority_t::normal);
			}
		}

		{
			std::atomic<bool> start{ false };
			std::atomic<int32_t> num_removals_left{ int32_t(k_num_removals) };
			std::atomic<uint32_t> num_removals_done{ 0 };
			std::atomic<uint32_t> next_borrow{ 0 };

			std::vector<std::thread> workers;
			workers.reserve(size_t(2) * num_threads_per_side);

			for (uint32_t thread_index = 0; thread_index < num_threads_per_side; ++thread_index)
			{
				workers.emplace_back([&tree, &start, &num_removals_left, &num_removals_done]()
				{
					thread_context_t context(tree, k_lender_subtree_index);

					while (!start.load(std::memory_order_acquire))
						std::this_thread::yield();

					// Flush after each removal so every return to full subtree 0 writes the free-subtree mask.
					while (num_removals_left.fetch_sub(1, std::memory_order_relaxed) > 0)
					{
						while (tree.try_remove(context) == nullptr)
							;

						context.flush();

						num_removals_done.fetch_add(1, std::memory_order_release);
					}
				});

				workers.emplace_back([&tree, &start, &num_removals_done, &next_borrow, &borrowed]()
				{
					thread_context_t context(tree, k_borrower_subtree_index);

					while (!start.load(std::memory_order_acquire))
						std::this_thread::yield();

					for (uint32_t index = next_borrow.fetch_add(1, std::memory_order_relaxed); index < k_num_removals; index = next_borrow.fetch_add(1, std::memory_order_relaxed))
					{
						while (num_removals_done.load(std::memory_order_acquire) + k_max_borrow_lead <= index)
							std::this_thread::yield();

						tree.add(context, borrowed[index], (uint32_t)joblet_priority_t::normal);
					}
				});
			}

			start.store(true, std::memory_order_release);

			for (std::thread& worker : workers)
				worker.join();
		}

		// The bounded lead keeps total occupancy within capacity, so the churn must not spill.
		REQUIRE(tree.get_stats().num_spilled_joblets == 0);

		for (uint32_t index = 0; index < k_num_subtrees && tree.get_stats().num_total_joblets != 0; ++index)
		{
			thread_context_t local_context(tree, index);

			while (tree.try_remove(local_context) != nullptr)
				;
		}

		REQUIRE(tree.get_stats().num_total_joblets == 0);

		{
			thread_context_t context(tree, k_borrower_subtree_index);

			for (uint32_t i = 0; i < k_capacity; ++i)
				tree.add(context, fill[i], (uint32_t)joblet_priority_t::normal);
		}

		const tree_stats_t stats = tree.get_stats();

		num_spilled = stats.num_spilled_joblets;
		num_refilled = stats.num_total_joblets;
		stranded = num_spilled != 0 || num_refilled != k_capacity;
		first_failed_iteration = iteration;

		for (uint32_t index = 0; index < k_num_subtrees && tree.get_stats().num_total_joblets != 0; ++index)
		{
			thread_context_t local_context(tree, index);

			while (tree.try_remove(local_context) != nullptr)
				;
		}

		CHECK(tree.get_stats().num_total_joblets == 0);
	}

	INFO("iteration " << first_failed_iteration);
	CHECK(num_spilled == 0);
	CHECK(num_refilled == k_capacity);
}
