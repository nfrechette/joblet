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

// Verify that a steady multi-threaded backlog does not strand spilled joblets. Every worker removes
// a joblet and adds it back at the same priority, so the tree stays over capacity for the entire
// run. The test checks that removals visit every distinct joblet before the run ends.
//
// With more workers than subtrees and every subtree over capacity, consumers also scan neighbor
// claims while producers hold them. A LIFO spill stack buries older joblets under steady pushes;
// FIFO drain lists reach all 20480 joblets at these parameters.
TEST_CASE("tree drain list reaches every joblet under a multi threaded backlog", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_num_worker_threads = 8;
	static constexpr uint32_t k_num_permanently_spilled = 4096;
	static constexpr uint32_t k_num_test_joblets_total = (k_num_subtrees * k_num_joblets_per_subtree) + k_num_permanently_spilled;
	static constexpr uint32_t k_num_removals_per_thread = 100000;
	static constexpr uint32_t k_num_empty_removals_before_giving_up = 1024;

	tree_t tree(k_num_subtrees);

	std::vector<joblet_t> joblets(k_num_test_joblets_total);

	// Fill the tree in parallel past capacity so workers spill concurrently during setup.
	{
		std::vector<std::thread> workers;
		workers.reserve(k_num_worker_threads);

		static constexpr uint32_t k_num_adds_per_thread = k_num_test_joblets_total / k_num_worker_threads;
		static_assert(k_num_adds_per_thread * k_num_worker_threads == k_num_test_joblets_total,
			"the fill below has to account for every joblet");

		for (uint32_t thread_index = 0; thread_index < k_num_worker_threads; ++thread_index)
		{
			const uint32_t joblet_offset = thread_index * k_num_adds_per_thread;

			workers.emplace_back([&tree, &joblets, joblet_offset]()
			{
				thread_context_t context(tree);

				for (uint32_t i = 0; i < k_num_adds_per_thread; ++i)
					tree.add(context, joblets[joblet_offset + i], (uint32_t)joblet_priority_t::normal);
			});
		}

		for (std::thread& worker : workers)
			worker.join();
	}

	tree_stats_t stats = tree.get_stats();

	// Worker contexts flush their cached free entries on exit. Those entries stay free here, and an
	// equal number of joblets wait on the spill lists instead. See joblet_thread_context_t::flush.
	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_free_entries <= k_num_worker_threads * tree_t::k_num_cached_free_entries);
	CHECK(stats.num_spilled_joblets == k_num_permanently_spilled + stats.num_free_entries);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	std::vector<std::atomic<bool>> joblet_seen(joblets.size());
	std::atomic<uint32_t> num_removed(0);

	std::atomic<uint32_t> num_gave_up(0);
	std::atomic<uint32_t> num_unknown(0);

	// Each pass removes one joblet and adds it back at the same priority. This keeps the spill backlog
	// constant at k_num_permanently_spilled so the test exercises steady-state liveness.
	{
		std::vector<std::thread> workers;
		workers.reserve(k_num_worker_threads);

		for (uint32_t thread_index = 0; thread_index < k_num_worker_threads; ++thread_index)
		{
			workers.emplace_back([&]()
			{
				thread_context_t context(tree);

				uint32_t num_empty_removals = 0;
				uint32_t num_removed_by_this_thread = 0;

				while (num_removed_by_this_thread < k_num_removals_per_thread)
				{
					joblet_t* joblet = tree.try_remove(context);
					if (joblet == nullptr)
					{
						// try_remove is best effort, and the tree is never empty here, so retry on nullptr.
						if (++num_empty_removals >= k_num_empty_removals_before_giving_up)
						{
							num_gave_up.fetch_add(1, std::memory_order_relaxed);
							break;
						}
						continue;
					}

					num_empty_removals = 0;
					++num_removed_by_this_thread;
					num_removed.fetch_add(1, std::memory_order_relaxed);

					const std::ptrdiff_t index = joblet - joblets.data();
					if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
					{
						num_unknown.fetch_add(1, std::memory_order_relaxed);
						continue;
					}

					joblet_seen[size_t(index)].store(true, std::memory_order_relaxed);

					tree.add(context, *joblet, (uint32_t)joblet_priority_t::normal);
				}
			});
		}

		for (std::thread& worker : workers)
			worker.join();
	}

	CHECK(num_gave_up.load(std::memory_order_relaxed) == 0);
	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed.load(std::memory_order_relaxed) == k_num_worker_threads * k_num_removals_per_thread);

	// Confirm that every distinct joblet ran at least once. A LIFO stack buries the oldest spilled
	// joblets and stalls below k_num_test_joblets_total.
	uint32_t num_never_seen = 0;

	for (const std::atomic<bool>& seen : joblet_seen)
	{
		if (!seen.load(std::memory_order_relaxed))
			++num_never_seen;
	}

	CHECK(num_never_seen == 0);

	stats = tree.get_stats();

	// Each churning context can fill up to one leaf in its add cache and one leaf in its release cache,
	// which bounds the free entries returned when the workers exit.
	CHECK(stats.num_total_joblets == k_num_test_joblets_total);
	CHECK(stats.num_free_entries <= k_num_worker_threads * 2 * tree_t::k_num_joblets_per_leaf_node);
	CHECK(stats.num_spilled_joblets == k_num_permanently_spilled + stats.num_free_entries);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// All workers have joined, so one context drains the tree before destruction.
	thread_context_t main_context(tree);

	uint32_t num_final_removed = 0;
	while (tree.try_remove(main_context) != nullptr)
		++num_final_removed;

	CHECK(num_final_removed == k_num_test_joblets_total);

	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_subtrees * k_num_joblets_per_subtree);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}

// Verify that spilled subtree masks preserve the "a cleared bit may not lie" invariant. When a
// drain finds a subtree's spill lists empty, it clears the subtree's bits, re-checks the spill
// counts, and restores any bit if a push raced in between. Without that restore, a racing push
// leaves the bit clear while its count stays non-zero, which strands that subtree's spill lists.
// See [Spill Counts] in joblet_tree.impl.h.
//
// Unlike the test above, this test keeps a backlog of one joblet per thread so spill counts cross
// zero frequently. The final drain detects any stranded spill list.
TEST_CASE("tree strands no spilled joblet when a spill count crosses zero", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_subtrees = 4;
	static constexpr uint32_t k_num_worker_threads = 8;
	static constexpr uint32_t k_num_spilled_per_thread = 1;
	static constexpr uint32_t k_num_adds_per_thread = (k_num_subtrees * k_num_joblets_per_subtree) / k_num_worker_threads + k_num_spilled_per_thread;
	static constexpr uint32_t k_num_test_joblets_total = k_num_adds_per_thread * k_num_worker_threads;
	static constexpr uint32_t k_num_removals_per_thread = 100000;
	static constexpr uint32_t k_num_empty_removals_before_giving_up = 1024;

	tree_t tree(k_num_subtrees);

	std::vector<joblet_t> joblets(k_num_test_joblets_total);

	// Assign two threads per subtree so every subtree starts with a small spill backlog.
	std::vector<thread_context_t> contexts(k_num_worker_threads);

	for (thread_context_t& context : contexts)
		REQUIRE(context.initialize(tree));

	{
		std::vector<std::thread> workers;
		workers.reserve(k_num_worker_threads);

		for (uint32_t thread_index = 0; thread_index < k_num_worker_threads; ++thread_index)
		{
			workers.emplace_back([&tree, &joblets, &contexts, thread_index]()
			{
				const uint32_t joblet_offset = thread_index * k_num_adds_per_thread;

				for (uint32_t i = 0; i < k_num_adds_per_thread; ++i)
					tree.add(contexts[thread_index], joblets[joblet_offset + i], (uint32_t)joblet_priority_t::normal);
			});
		}

		for (std::thread& worker : workers)
			worker.join();
	}

	{
		std::vector<std::thread> workers;
		workers.reserve(k_num_worker_threads);

		for (uint32_t thread_index = 0; thread_index < k_num_worker_threads; ++thread_index)
		{
			workers.emplace_back([&tree, &contexts, thread_index]()
			{
				thread_context_t& context = contexts[thread_index];

				uint32_t num_empty_removals = 0;
				uint32_t num_removed_by_this_thread = 0;

				while (num_removed_by_this_thread < k_num_removals_per_thread)
				{
					joblet_t* joblet = tree.try_remove(context);
					if (joblet == nullptr)
					{
						// try_remove is best effort, and the tree is never empty here, so retry on nullptr.
						REQUIRE(++num_empty_removals < k_num_empty_removals_before_giving_up);
						continue;
					}

					num_empty_removals = 0;
					++num_removed_by_this_thread;

					tree.add(context, *joblet, (uint32_t)joblet_priority_t::normal);
				}
			});
		}

		for (std::thread& worker : workers)
			worker.join();
	}

	for (thread_context_t& context : contexts)
		context.flush();

	// All workers have joined, so one context sweeps the tree to detect any stranded joblet.
	thread_context_t main_context(tree);

	uint32_t num_final_removed = 0;
	while (tree.try_remove(main_context) != nullptr)
		++num_final_removed;

	CHECK(num_final_removed == k_num_test_joblets_total);

	const tree_stats_t stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}
