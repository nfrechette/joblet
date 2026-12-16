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

// Tests for bulk steal, where a contended thief claims a run from one leaf and migrates the rest
// into its own subtree.
//
// Every test uses multiple concurrent thieves because only a lost reservation triggers bulk steal.
// Each test checks slot accounting beside joblet counts to catch lost or duplicate slots.

namespace
{
	// Seed 64 leaves to stay well above the internal bulk-steal leaf threshold.
	static constexpr uint32_t k_num_bulk_steal_leaves = 64;
	static constexpr uint32_t k_num_bulk_steal_joblets = k_num_bulk_steal_leaves * tree_t::k_num_joblets_per_leaf_node;

	// Bulk steal guarantees set membership, not removal order, so collect counts only.
	struct drain_result_t
	{
		uint32_t num_removed = 0;
		uint32_t num_removed_twice = 0;
		uint32_t num_unknown = 0;
	};

	// Drain the tree with concurrent thieves until every expected joblet returns.
	// Synchronize all thieves at a barrier before the first removal so one thread cannot drain the tree
	// alone before others start.
	static drain_result_t drain_with_thieves(tree_t& tree, std::vector<thread_context_t*>& contexts,
		std::vector<joblet_t>& joblets, uint32_t num_expected)
	{
		std::vector<std::atomic<uint32_t>> num_times_removed(joblets.size());

		for (std::atomic<uint32_t>& count : num_times_removed)
			count.store(0, std::memory_order_relaxed);

		std::atomic<uint32_t> num_removed{0};
		std::atomic<uint32_t> num_unknown{0};
		std::atomic<uint32_t> num_ready{0};

		const uint32_t num_thieves = uint32_t(contexts.size());

		std::vector<std::thread> thieves;

		for (thread_context_t* context : contexts)
		{
			thieves.emplace_back([&, context]()
				{
					num_ready.fetch_add(1, std::memory_order_release);

					while (num_ready.load(std::memory_order_acquire) != num_thieves)
						std::this_thread::yield();

					while (num_removed.load(std::memory_order_acquire) != num_expected)
					{
						joblet_t* joblet = tree.try_remove(*context);

						if (joblet == nullptr)
							continue;	// try_remove is best-effort, so retry on nullptr

						const std::ptrdiff_t index = joblet - joblets.data();

						if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
							num_unknown.fetch_add(1, std::memory_order_relaxed);
						else
							num_times_removed[index].fetch_add(1, std::memory_order_relaxed);

						num_removed.fetch_add(1, std::memory_order_release);
					}
				});
		}

		for (std::thread& thief : thieves)
			thief.join();

		drain_result_t result;

		result.num_removed = num_removed.load(std::memory_order_relaxed);
		result.num_unknown = num_unknown.load(std::memory_order_relaxed);

		for (const std::atomic<uint32_t>& count : num_times_removed)
		{
			if (count.load(std::memory_order_relaxed) > 1)
				++result.num_removed_twice;
		}

		return result;
	}
}

TEST_CASE("tree bulk steal moves work into the thieves' subtrees", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_thieves = 3;

	tree_t tree(k_num_thieves + 1);

	thread_context_t producer_context(tree, 0);

	REQUIRE(producer_context.is_valid());

	std::vector<joblet_t> joblets(k_num_bulk_steal_joblets);

	// Seed all joblets into subtree 0 so every thief contends on the same victim subtree.
	for (uint32_t i = 0; i < k_num_bulk_steal_joblets; ++i)
		tree.add(producer_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	std::vector<thread_context_t> thief_contexts(k_num_thieves);
	std::vector<thread_context_t*> contexts;

	for (uint32_t thief_index = 0; thief_index < k_num_thieves; ++thief_index)
	{
		REQUIRE(thief_contexts[thief_index].initialize(tree, thief_index + 1));
		contexts.push_back(&thief_contexts[thief_index]);
	}

	const drain_result_t result = drain_with_thieves(tree, contexts, joblets, k_num_bulk_steal_joblets);

	CHECK(result.num_unknown == 0);
	CHECK(result.num_removed_twice == 0);
	CHECK(result.num_removed == k_num_bulk_steal_joblets);

	tree_stats_t stats = tree.get_stats();

	for (thread_context_t& context : thief_contexts)
		context.flush();

	producer_context.flush();

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}

TEST_CASE("tree bulk steal returns what it cannot seat", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_thieves = 2;

	tree_t tree(k_num_thieves + 1);

	thread_context_t producer_context(tree, 0);

	REQUIRE(producer_context.is_valid());

	std::vector<joblet_t> low_priority_joblets(k_num_thieves * k_num_joblets_per_subtree);
	std::vector<joblet_t> high_priority_joblets(k_num_bulk_steal_joblets);

	std::vector<thread_context_t> thief_contexts(k_num_thieves);
	std::vector<thread_context_t*> contexts;

	// Fill each thief's subtree to capacity with normal joblets so it has zero free entries.
	// Any stolen high-priority tail cannot migrate and must return to the victim leaf.
	for (uint32_t thief_index = 0; thief_index < k_num_thieves; ++thief_index)
	{
		thread_context_t& context = thief_contexts[thief_index];

		REQUIRE(context.initialize(tree, thief_index + 1));

		joblet_t* joblets = low_priority_joblets.data() + (thief_index * k_num_joblets_per_subtree);

		for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
			tree.add(context, joblets[i], (uint32_t)joblet_priority_t::normal);

		contexts.push_back(&context);
	}

	tree_stats_t stats = tree.get_stats();

	REQUIRE(stats.num_total_joblets == k_num_thieves * k_num_joblets_per_subtree);
	REQUIRE(stats.num_spilled_joblets == 0);

	// Seed subtree 0 with high-priority joblets so thieves steal from it before their local normal work.
	for (uint32_t i = 0; i < k_num_bulk_steal_joblets; ++i)
		tree.add(producer_context, high_priority_joblets[i], (uint32_t)joblet_priority_t::high);

	// Run all thieves concurrently so they contend on subtree 0 and trigger bulk-steal rollback.
	const uint32_t num_expected = uint32_t(low_priority_joblets.size() + high_priority_joblets.size());

	std::vector<std::atomic<uint32_t>> num_times_removed(num_expected);

	for (std::atomic<uint32_t>& count : num_times_removed)
		count.store(0, std::memory_order_relaxed);

	std::atomic<uint32_t> num_removed{0};
	std::atomic<uint32_t> num_unknown{0};

	std::vector<std::thread> thieves;

	for (thread_context_t* context : contexts)
	{
		thieves.emplace_back([&, context]()
			{
				while (num_removed.load(std::memory_order_acquire) != num_expected)
				{
					joblet_t* joblet = tree.try_remove(*context);

					if (joblet == nullptr)
						continue;

					const std::ptrdiff_t low_index = joblet - low_priority_joblets.data();
					const std::ptrdiff_t high_index = joblet - high_priority_joblets.data();

					if (low_index >= 0 && low_index < (std::ptrdiff_t)low_priority_joblets.size())
						num_times_removed[low_index].fetch_add(1, std::memory_order_relaxed);
					else if (high_index >= 0 && high_index < (std::ptrdiff_t)high_priority_joblets.size())
						num_times_removed[low_priority_joblets.size() + high_index].fetch_add(1, std::memory_order_relaxed);
					else
						num_unknown.fetch_add(1, std::memory_order_relaxed);

					num_removed.fetch_add(1, std::memory_order_release);
				}
			});
	}

	for (std::thread& thief : thieves)
		thief.join();

	uint32_t num_wrong = 0;

	for (const std::atomic<uint32_t>& count : num_times_removed)
	{
		if (count.load(std::memory_order_relaxed) != 1)
			++num_wrong;
	}

	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
	CHECK(num_wrong == 0);
	CHECK(num_removed.load(std::memory_order_relaxed) == num_expected);

	for (thread_context_t& context : thief_contexts)
		context.flush();

	producer_context.flush();

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}

TEST_CASE("tree bulk steal strands no work with many thieves", "[joblet_tree][unit]")
{
	// Repeatedly feed subtree 0 while seven thieves drain concurrently and migrate runs into their subtrees.
	static constexpr uint32_t k_num_thieves = 7;
	static constexpr uint32_t k_num_iterations = 64;
	static constexpr uint32_t k_num_joblets_per_iteration = 1024;

	tree_t tree(k_num_thieves + 1);

	thread_context_t producer_context(tree, 0);

	std::vector<joblet_t> joblets(k_num_joblets_per_iteration);
	std::vector<std::atomic<uint32_t>> num_times_removed(k_num_joblets_per_iteration);

	std::atomic<uint32_t> num_removed{0};
	std::atomic<uint32_t> num_unknown{0};
	std::atomic<bool> is_done{false};

	std::vector<std::thread> thieves;

	for (uint32_t thief_index = 0; thief_index < k_num_thieves; ++thief_index)
	{
		thieves.emplace_back([&, thief_index]()
			{
				thread_context_t context(tree, thief_index + 1);

				while (!is_done.load(std::memory_order_relaxed))
				{
					joblet_t* joblet = tree.try_remove(context);

					if (joblet == nullptr)
						continue;	// try_remove is best-effort, so retry on nullptr

					const std::ptrdiff_t index = joblet - joblets.data();

					if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
						num_unknown.fetch_add(1, std::memory_order_relaxed);
					else
						num_times_removed[index].fetch_add(1, std::memory_order_relaxed);

					num_removed.fetch_add(1, std::memory_order_release);
				}
			});
	}

	for (uint32_t iteration = 0; iteration < k_num_iterations; ++iteration)
	{
		for (std::atomic<uint32_t>& count : num_times_removed)
			count.store(0, std::memory_order_relaxed);

		num_removed.store(0, std::memory_order_release);

		// Add all joblets to subtree 0 so enough leaves hold work to trigger bulk steal.
		for (uint32_t i = 0; i < k_num_joblets_per_iteration; ++i)
			tree.add(producer_context, joblets[i], (uint32_t)joblet_priority_t::normal);

		// Wait until every joblet returns; a stranded bulk-steal run hangs this loop.
		while (num_removed.load(std::memory_order_acquire) != k_num_joblets_per_iteration)
			std::this_thread::yield();

		// Count mismatches into one assertion per iteration to keep test output concise.
		uint32_t num_wrong = 0;

		for (uint32_t i = 0; i < k_num_joblets_per_iteration; ++i)
		{
			if (num_times_removed[i].load(std::memory_order_relaxed) != 1)
				++num_wrong;
		}

		CHECK(num_wrong == 0);
	}

	is_done.store(true, std::memory_order_relaxed);

	for (std::thread& thief : thieves)
		thief.join();

	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);

	// Flush producer_context and verify that all migrated slots returned to the tree.
	const tree_stats_t stats = flushed_stats(tree, { &producer_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}
