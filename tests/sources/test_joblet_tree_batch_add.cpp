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

// Tests for batch add, which amortizes atomic operations across a run of joblets.
// Batch add preserves all single-add guarantees: every joblet enters, priority orders removal,
// and slot accounting balances.
// Batch add gives no order guarantee within one priority, so tests verify membership as a set.

namespace
{
	std::vector<joblet_t*> pointers_to(std::vector<joblet_t>& joblets, uint32_t first, uint32_t count)
	{
		std::vector<joblet_t*> pointers(count);

		for (uint32_t index = 0; index < count; ++index)
			pointers[index] = &joblets[first + index];

		return pointers;
	}

	// Drain expected_count joblets and verify that each comes from joblets once.
	// try_remove is best-effort, so retry on nullptr until the count reaches expected_count.
	uint32_t drain_and_count(tree_t& tree, thread_context_t& context, std::vector<joblet_t>& joblets,
		uint32_t expected_count)
	{
		std::vector<bool> seen(joblets.size(), false);

		uint32_t num_removed = 0;

		while (num_removed < expected_count)
		{
			joblet_t* removed = tree.try_remove(context);
			if (removed == nullptr)
				continue;

			const size_t index = size_t(removed - joblets.data());

			REQUIRE(index < joblets.size());
			REQUIRE(seen[index] == false);

			seen[index] = true;
			++num_removed;
		}

		return num_removed;
	}
}

TEST_CASE("tree batch add and remove", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	static constexpr uint32_t k_num_joblets = 37;

	std::vector<joblet_t> joblets(k_num_joblets);
	std::vector<joblet_t*> pointers = pointers_to(joblets, 0, k_num_joblets);

	tree.add(main_context, pointers.data(), k_num_joblets, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_joblets);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(drain_and_count(tree, main_context, joblets, k_num_joblets) == k_num_joblets);

	// Flush main_context so all freed slots return to the tree before the stat check.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(tree.try_remove(main_context) == nullptr);
}

TEST_CASE("tree batch add of one is a single add", "[joblet_tree][unit]")
{
	// A batch of size 1 must behave like a single add without skipped work.
	tree_t tree(1);

	thread_context_t main_context(tree);

	joblet_t joblet;
	joblet_t* pointer = &joblet;

	tree.add(main_context, &pointer, 1, (uint32_t)joblet_priority_t::high);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(tree.try_remove(main_context) == &joblet);
	CHECK(tree.try_remove(main_context) == nullptr);

	main_context.flush();
}

TEST_CASE("tree batch add of none does nothing", "[joblet_tree][unit]")
{
	// A zero-count batch is valid for callers with dynamic fan-out and must leave the tree unchanged.
	tree_t tree(1);

	thread_context_t main_context(tree);

	joblet_t* pointers[1] = { nullptr };

	tree.add(main_context, pointers, 0, (uint32_t)joblet_priority_t::normal);

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(tree.try_remove(main_context) == nullptr);
}

// Batch add with an unregistered context is undefined without k_validate_context.
// Build this trap test only when context validation and fork are available.
#if JOBLET_TEST_TRAPS_INVALID_CONTEXT && JOBLET_TEST_CAN_FORK
TEST_CASE("tree batch add traps an unregistered context", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t unregistered;

	static constexpr uint32_t k_num_joblets = 8;

	std::vector<joblet_t> joblets(k_num_joblets);
	std::vector<joblet_t*> pointers = pointers_to(joblets, 0, k_num_joblets);

	CHECK(terminates_with_trap([&]() { tree.add(unregistered, pointers.data(), k_num_joblets, (uint32_t)joblet_priority_t::normal); }));

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));

	thread_context_t main_context(tree);

	tree.add(main_context, pointers.data(), k_num_joblets, (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets);
	CHECK(drain_and_count(tree, main_context, joblets, k_num_joblets) == k_num_joblets);

	main_context.flush();
}
#endif

TEST_CASE("tree batch add spans several leaf nodes", "[joblet_tree][unit]")
{
	// A batch larger than one leaf must split across multiple leaves instead of a silent truncation.
	tree_t tree(1);

	thread_context_t main_context(tree);

	const uint32_t num_joblets = (tree_t::k_num_joblets_per_leaf_node * 5) + 7;

	std::vector<joblet_t> joblets(num_joblets);
	std::vector<joblet_t*> pointers = pointers_to(joblets, 0, num_joblets);

	tree.add(main_context, pointers.data(), num_joblets, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == num_joblets);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats) - num_joblets);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(drain_and_count(tree, main_context, joblets, num_joblets) == num_joblets);

	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_free_entries == tree_capacity(stats));
}

TEST_CASE("tree batch add fills a subtree exactly", "[joblet_tree][unit]")
{
	// Fill an entire subtree in one batch call to test exact capacity exhaustion.
	tree_t tree(1);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree);
	std::vector<joblet_t*> pointers = pointers_to(joblets, 0, k_num_joblets_per_subtree);

	tree.add(main_context, pointers.data(), k_num_joblets_per_subtree, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(drain_and_count(tree, main_context, joblets, k_num_joblets_per_subtree) == k_num_joblets_per_subtree);

	main_context.flush();
}

TEST_CASE("tree batch add borrows from a neighbour subtree", "[joblet_tree][unit]")
{
	// A batch past one subtree's capacity must borrow from a neighbor subtree before it spills.
	tree_t tree(2);

	thread_context_t main_context(tree);

	const uint32_t num_joblets = k_num_joblets_per_subtree + 100;

	std::vector<joblet_t> joblets(num_joblets);
	std::vector<joblet_t*> pointers = pointers_to(joblets, 0, num_joblets);

	tree.add(main_context, pointers.data(), num_joblets, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == num_joblets);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(drain_and_count(tree, main_context, joblets, num_joblets) == num_joblets);

	main_context.flush();
}

TEST_CASE("tree batch add past the tree spills", "[joblet_tree][unit]")
{
	// A batch past total tree capacity must spill the excess joblets and return all of them on drain.
	tree_t tree(1);

	thread_context_t main_context(tree);

	const uint32_t num_joblets = k_num_joblets_per_subtree + 250;

	std::vector<joblet_t> joblets(num_joblets);
	std::vector<joblet_t*> pointers = pointers_to(joblets, 0, num_joblets);

	tree.add(main_context, pointers.data(), num_joblets, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == num_joblets);
	CHECK(stats.num_spilled_joblets == 250);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(drain_and_count(tree, main_context, joblets, num_joblets) == num_joblets);

	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
}

TEST_CASE("tree batch add keeps priority order", "[joblet_tree][unit]")
{
	// Add batches from lowest to highest priority so removal order cannot match insertion order by chance.
	tree_t tree(1);

	thread_context_t main_context(tree);

	static constexpr uint32_t k_num_joblets_per_batch = 20;

	std::vector<joblet_t> joblets(k_num_joblets_per_batch * k_num_priorities);

	for (uint32_t priority = k_num_priorities; priority-- > 0; )
	{
		std::vector<joblet_t*> pointers = pointers_to(joblets, priority * k_num_joblets_per_batch, k_num_joblets_per_batch);

		tree.add(main_context, pointers.data(), k_num_joblets_per_batch, priority);
	}

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_batch * k_num_priorities);

	for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
	{
		CHECK(stats.num_joblets[priority] == k_num_joblets_per_batch);
	}

	// Each priority band occupies a contiguous index range, so out-of-order removals fail the range check.
	for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
	{
		const size_t first = size_t(priority) * k_num_joblets_per_batch;

		for (uint32_t index = 0; index < k_num_joblets_per_batch; ++index)
		{
			joblet_t* removed = tree.try_remove(main_context);

			REQUIRE(removed != nullptr);

			const size_t removed_index = size_t(removed - joblets.data());

			CHECK(removed_index >= first);
			CHECK(removed_index < first + k_num_joblets_per_batch);
		}
	}

	CHECK(tree.try_remove(main_context) == nullptr);

	main_context.flush();
}

TEST_CASE("tree batch add interleaves with single adds", "[joblet_tree][unit]")
{
	// Batch add and single add share the allocation hint and free masks.
	// Interleave both on one context to verify that neither leaves invalid hint or mask state.
	tree_t tree(1);

	thread_context_t main_context(tree);

	static constexpr uint32_t k_num_rounds = 64;
	static constexpr uint32_t k_num_joblets_per_batch = 5;
	static constexpr uint32_t k_num_joblets_per_round = k_num_joblets_per_batch + 1;

	std::vector<joblet_t> joblets(k_num_rounds * k_num_joblets_per_round);

	for (uint32_t round = 0; round < k_num_rounds; ++round)
	{
		const uint32_t first = round * k_num_joblets_per_round;

		std::vector<joblet_t*> pointers = pointers_to(joblets, first, k_num_joblets_per_batch);

		tree.add(main_context, pointers.data(), k_num_joblets_per_batch, (uint32_t)joblet_priority_t::normal);
		tree.add(main_context, joblets[first + k_num_joblets_per_batch], (uint32_t)joblet_priority_t::normal);

		// Drain after each round so removals update the allocation hint between rounds.
		CHECK(drain_and_count(tree, main_context, joblets, k_num_joblets_per_round) == k_num_joblets_per_round);
	}

	const tree_stats_t stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}

TEST_CASE("tree strands no work under a concurrent batch add", "[joblet_tree][unit]")
{
	// Concurrent stress test for the work-mask invariant: a set bit may lie, a cleared bit may not.
	// A batch publishes multiple joblets in one write, so a missed parent bit strands the whole batch.
	// All workers share one subtree to maximize contention on the same leaves.
	int iteration = GENERATE(range(0, 20)); (void)iteration;

	tree_t tree(1);

	static constexpr uint32_t k_num_workers = 4;
	static constexpr uint32_t k_num_batches_per_worker = 64;
	static constexpr uint32_t k_num_joblets_per_batch = 12;
	static constexpr uint32_t k_num_joblets_per_worker = k_num_batches_per_worker * k_num_joblets_per_batch;

	std::vector<joblet_t> joblets(k_num_workers * k_num_joblets_per_worker);
	std::vector<std::atomic<uint32_t>> num_removals(joblets.size());

	for (std::atomic<uint32_t>& count : num_removals)
		count.store(0, std::memory_order_relaxed);

	std::atomic<uint32_t> num_removed{ 0 };

	const uint32_t num_expected = uint32_t(joblets.size());

	auto worker_body = [&](uint32_t worker_index)
	{
		thread_context_t context(tree);

		const uint32_t first = worker_index * k_num_joblets_per_worker;

		for (uint32_t batch = 0; batch < k_num_batches_per_worker; ++batch)
		{
			std::vector<joblet_t*> pointers = pointers_to(joblets, first + (batch * k_num_joblets_per_batch),
				k_num_joblets_per_batch);

			tree.add(context, pointers.data(), k_num_joblets_per_batch, (batch % k_num_priorities));

			// Interleave removals with batch adds so removals race against concurrent batch publishes.
			joblet_t* removed = tree.try_remove(context);
			if (removed != nullptr)
			{
				num_removals[size_t(removed - joblets.data())].fetch_add(1, std::memory_order_relaxed);
				num_removed.fetch_add(1, std::memory_order_relaxed);
			}
		}

		// Drain until every joblet returns; a stranded batch hangs the test.
		while (num_removed.load(std::memory_order_relaxed) < num_expected)
		{
			joblet_t* removed = tree.try_remove(context);
			if (removed == nullptr)
				continue;

			num_removals[size_t(removed - joblets.data())].fetch_add(1, std::memory_order_relaxed);
			num_removed.fetch_add(1, std::memory_order_relaxed);
		}
	};

	{
		std::vector<std::thread> workers;

		for (uint32_t worker_index = 1; worker_index < k_num_workers; ++worker_index)
			workers.emplace_back([&, worker_index]() { worker_body(worker_index); });

		worker_body(0);

		for (std::thread& worker : workers)
			worker.join();
	}

	CHECK(num_removed.load(std::memory_order_relaxed) == num_expected);

	for (size_t index = 0; index < num_removals.size(); ++index)
	{
		REQUIRE(num_removals[index].load(std::memory_order_relaxed) == 1);
	}

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}
