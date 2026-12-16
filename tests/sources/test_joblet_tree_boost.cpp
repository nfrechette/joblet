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
#include <random>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// Tests for priority boost and contains_below.
// They cover priority elevation rules, entry preservation, round-robin cursor progress,
// spill-list boost behavior, and safety under concurrent removals.

namespace
{
	uint32_t num_joblets_at(const tree_stats_t& stats, joblet_priority_t priority)
	{
		return stats.num_joblets[(uint32_t)priority];
	}

	uint32_t drain_and_count(tree_t& tree, thread_context_t& context)
	{
		uint32_t num_removed = 0;

		while (tree.try_remove(context) != nullptr)
			++num_removed;

		return num_removed;
	}
}

TEST_CASE("tree reports what it contains below a priority", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t context(tree);

	for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
		CHECK(tree.contains_below(priority) == false);

	joblet_t normal_joblet;
	tree.add(context, normal_joblet, (uint32_t)joblet_priority_t::normal);

	// contains_below is strict, so a priority never matches its own joblets.
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::realtime) == false);
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::high) == false);
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::normal) == false);
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::low) == true);

	joblet_t realtime_joblet;
	tree.add(context, realtime_joblet, (uint32_t)joblet_priority_t::realtime);

	// No priority sits above realtime, so contains_below(realtime) always returns false.
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::realtime) == false);
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::high) == true);
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::normal) == true);
	CHECK(tree.contains_below((uint32_t)joblet_priority_t::low) == true);

	CHECK(tree.try_remove(context) == &realtime_joblet);
	CHECK(tree.try_remove(context) == &normal_joblet);
	CHECK(tree.try_remove(context) == nullptr);

	// Do not check contains_below on the drained tree.
	// With k_defer_cached_leaf_clear, parent bits stay set until the next add, so false positives are valid.

	context.flush();
}

TEST_CASE("boost does nothing when nothing more important waits", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t context(tree);
	boost_context_t boost_context(tree);

	REQUIRE(boost_context.is_valid());

	// Boost does nothing on an empty tree or when no higher-priority work exists.
	CHECK(tree.boost_n(boost_context, 64) == 0);

	std::vector<joblet_t> joblets(100);

	for (joblet_t& joblet : joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::low);

	CHECK(tree.boost_n(boost_context, 64) == 0);

	const tree_stats_t stats = tree.get_stats();

	CHECK(num_joblets_at(stats, joblet_priority_t::low) == 100);
	CHECK(stats.num_total_joblets == 100);

	CHECK(drain_and_count(tree, context) == 100);

	context.flush();
}

TEST_CASE("boost raises a waiting priority by one", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t context(tree);
	boost_context_t boost_context(tree);

	std::vector<joblet_t> normal_joblets(5);
	std::vector<joblet_t> low_joblets(10);

	for (joblet_t& joblet : normal_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);

	for (joblet_t& joblet : low_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::low);

	// No work sits above normal, so boost_n raises only low joblets up to the requested count.
	CHECK(tree.boost_n(boost_context, 4) == 4);

	tree_stats_t stats = tree.get_stats();

	CHECK(num_joblets_at(stats, joblet_priority_t::realtime) == 0);
	CHECK(num_joblets_at(stats, joblet_priority_t::high) == 0);
	CHECK(num_joblets_at(stats, joblet_priority_t::normal) == 9);
	CHECK(num_joblets_at(stats, joblet_priority_t::low) == 6);
	CHECK(stats.num_total_joblets == 15);

	// A boost moves work bits in place without slot reallocation, so entry accounting stays balanced.
	stats = flushed_stats(tree, { &context });

	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(drain_and_count(tree, context) == 15);

	context.flush();
}

TEST_CASE("boost raises a joblet one priority per call and never to realtime", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t context(tree);
	boost_context_t boost_context(tree);

	// Add one realtime joblet so every lower priority sits behind higher-priority work.
	joblet_t realtime_joblet;
	std::vector<joblet_t> high_joblets(3);
	std::vector<joblet_t> normal_joblets(7);
	std::vector<joblet_t> low_joblets(11);

	tree.add(context, realtime_joblet, (uint32_t)joblet_priority_t::realtime);

	for (joblet_t& joblet : high_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::high);

	for (joblet_t& joblet : normal_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);

	for (joblet_t& joblet : low_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::low);

	// High never promotes to realtime.
	// boost_n raises normal before low so a low joblet moves up at most one level per call.
	CHECK(tree.boost_n(boost_context, 100) == 7 + 11);

	tree_stats_t stats = tree.get_stats();

	CHECK(num_joblets_at(stats, joblet_priority_t::realtime) == 1);
	CHECK(num_joblets_at(stats, joblet_priority_t::high) == 3 + 7);
	CHECK(num_joblets_at(stats, joblet_priority_t::normal) == 11);
	CHECK(num_joblets_at(stats, joblet_priority_t::low) == 0);

	// A second call raises the promoted normal joblets to high and still stops below realtime.
	CHECK(tree.boost_n(boost_context, 100) == 11);

	stats = tree.get_stats();

	CHECK(num_joblets_at(stats, joblet_priority_t::realtime) == 1);
	CHECK(num_joblets_at(stats, joblet_priority_t::high) == 3 + 7 + 11);
	CHECK(num_joblets_at(stats, joblet_priority_t::normal) == 0);

	CHECK(tree.boost_n(boost_context, 100) == 0);

	CHECK(tree.try_remove(context) == &realtime_joblet);
	CHECK(drain_and_count(tree, context) == 3 + 7 + 11);

	context.flush();
}

TEST_CASE("boosted joblets keep their entries and come out at their new priority", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t context(tree);
	boost_context_t boost_context(tree);

	joblet_t normal_joblet;
	std::vector<joblet_t> low_joblets(8);

	tree.add(context, normal_joblet, (uint32_t)joblet_priority_t::normal);

	for (joblet_t& joblet : low_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::low);

	CHECK(tree.boost_n(boost_context, 3) == 3);

	// The first four removals must return the original normal joblet and three boosted low joblets.
	// Boost leaves entry pointers untouched, so removals return the exact joblet pointers that add stored.
	uint32_t num_normal = 0;
	bool saw_normal_joblet = false;

	for (uint32_t index = 0; index < 4; ++index)
	{
		joblet_t* joblet = tree.try_remove(context);

		REQUIRE(joblet != nullptr);

		if (joblet == &normal_joblet)
			saw_normal_joblet = true;
		else if (joblet >= low_joblets.data() && joblet < low_joblets.data() + low_joblets.size())
			++num_normal;
	}

	CHECK(saw_normal_joblet);
	CHECK(num_normal == 3);

	const tree_stats_t stats = tree.get_stats();

	CHECK(num_joblets_at(stats, joblet_priority_t::normal) == 0);
	CHECK(num_joblets_at(stats, joblet_priority_t::low) == 5);

	CHECK(drain_and_count(tree, context) == 5);

	context.flush();
}

TEST_CASE("boost visits every waiting joblet before it visits one twice", "[joblet_tree][unit]")
{
	// Place two leaves of low joblets behind one normal joblet and boost one joblet per turn.
	// Flush before each re-add so the joblet returns to its freed slot instead of a cached slot.
	// Without the boost cursor, boost_n would repeatedly pick the same first slot.
	static constexpr uint32_t k_num_low_joblets = 2 * tree_t::k_num_joblets_per_leaf_node;

	tree_t tree(1);

	thread_context_t context(tree);
	boost_context_t boost_context(tree);

	joblet_t normal_joblet;
	std::vector<joblet_t> low_joblets(k_num_low_joblets);

	tree.add(context, normal_joblet, (uint32_t)joblet_priority_t::normal);

	for (joblet_t& joblet : low_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::low);

	std::vector<uint32_t> num_boosts(k_num_low_joblets);
	uint32_t num_unknown = 0;

	for (uint32_t turn = 0; turn < k_num_low_joblets; ++turn)
	{
		REQUIRE(tree.boost_n(boost_context, 1) == 1);

		// Re-add normal_joblet immediately if try_remove picks it so low joblets stay behind normal work.
		joblet_t* boosted_joblet = nullptr;

		while (boosted_joblet == nullptr)
		{
			joblet_t* joblet = tree.try_remove(context);

			REQUIRE(joblet != nullptr);

			if (joblet == &normal_joblet)
			{
				context.flush();
				tree.add(context, normal_joblet, (uint32_t)joblet_priority_t::normal);
			}
			else
				boosted_joblet = joblet;
		}

		const std::ptrdiff_t index = boosted_joblet - low_joblets.data();

		if (index < 0 || index >= (std::ptrdiff_t)k_num_low_joblets)
		{
			++num_unknown;
			continue;
		}

		++num_boosts[index];

		context.flush();
		tree.add(context, *boosted_joblet, (uint32_t)joblet_priority_t::low);
	}

	CHECK(num_unknown == 0);

	uint32_t num_boosted_once = 0;

	for (uint32_t count : num_boosts)
		num_boosted_once += count == 1 ? 1 : 0;

	CHECK(num_boosted_once == k_num_low_joblets);

	CHECK(drain_and_count(tree, context) == k_num_low_joblets + 1);

	context.flush();
}

TEST_CASE("boost moves on to the next subtree before it visits one twice", "[joblet_tree][unit]")
{
	// Spread low joblets across two subtrees with normal_joblet in a third.
	// The boost cursor must advance across subtrees instead of a loop inside subtree 0.
	static constexpr uint32_t k_num_low_joblets_per_subtree = tree_t::k_num_joblets_per_leaf_node;
	static constexpr uint32_t k_num_low_joblets = 2 * k_num_low_joblets_per_subtree;

	tree_t tree(3);

	thread_context_t contexts[3];

	for (uint32_t subtree_index = 0; subtree_index < 3; ++subtree_index)
		REQUIRE(contexts[subtree_index].initialize(tree, subtree_index));

	boost_context_t boost_context(tree);

	joblet_t normal_joblet;
	std::vector<joblet_t> low_joblets(k_num_low_joblets);

	tree.add(contexts[2], normal_joblet, (uint32_t)joblet_priority_t::normal);

	for (uint32_t index = 0; index < k_num_low_joblets; ++index)
		tree.add(contexts[index / k_num_low_joblets_per_subtree], low_joblets[index], (uint32_t)joblet_priority_t::low);

	std::vector<uint32_t> num_boosts(k_num_low_joblets);
	uint32_t num_unknown = 0;

	for (uint32_t turn = 0; turn < k_num_low_joblets; ++turn)
	{
		REQUIRE(tree.boost_n(boost_context, 1) == 1);

		// Subtree 0 takes a local boosted joblet first, or steals normal_joblet if subtree 1 holds the boost.
		joblet_t* boosted_joblet = tree.try_remove(contexts[0]);

		if (boosted_joblet == &normal_joblet)
		{
			contexts[2].flush();
			tree.add(contexts[2], normal_joblet, (uint32_t)joblet_priority_t::normal);

			boosted_joblet = tree.try_remove(contexts[1]);
		}

		REQUIRE(boosted_joblet != nullptr);

		const std::ptrdiff_t index = boosted_joblet - low_joblets.data();

		if (index < 0 || index >= (std::ptrdiff_t)k_num_low_joblets)
		{
			++num_unknown;
			continue;
		}

		++num_boosts[index];

		// Flush the owner context so the joblet re-enters its freed slot.
		thread_context_t& owner_context = contexts[index / k_num_low_joblets_per_subtree];

		owner_context.flush();
		tree.add(owner_context, *boosted_joblet, (uint32_t)joblet_priority_t::low);
	}

	CHECK(num_unknown == 0);

	uint32_t num_boosted_once = 0;

	for (uint32_t count : num_boosts)
		num_boosted_once += count == 1 ? 1 : 0;

	CHECK(num_boosted_once == k_num_low_joblets);

	CHECK(drain_and_count(tree, contexts[0]) == k_num_low_joblets + 1);

	for (thread_context_t& context : contexts)
		context.flush();
}

TEST_CASE("boost raises spilled joblets once the entries are raised", "[joblet_tree][unit]")
{
	// Fill one subtree and spill extra low joblets; the normal add then evicts one more low joblet.
	static constexpr uint32_t k_num_spilled_low_joblets = 200;
	static constexpr uint32_t k_num_low_joblets = k_num_joblets_per_subtree + k_num_spilled_low_joblets;

	tree_t tree(1);

	thread_context_t context(tree);
	boost_context_t boost_context(tree);

	std::vector<joblet_t> low_joblets(k_num_low_joblets);
	joblet_t normal_joblet;

	for (joblet_t& joblet : low_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::low);

	tree.add(context, normal_joblet, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	REQUIRE(stats.num_spilled_joblets == k_num_spilled_low_joblets + 1);
	REQUIRE(num_joblets_at(stats, joblet_priority_t::low) == k_num_low_joblets);

	// Request more boosts than resident low joblets so the remainder boosts spilled low joblets.
	static constexpr uint32_t k_num_resident_low_joblets = k_num_joblets_per_subtree - 1;
	static constexpr uint32_t k_num_spilled_to_boost = 50;

	CHECK(tree.boost_n(boost_context, k_num_resident_low_joblets + k_num_spilled_to_boost) == k_num_resident_low_joblets + k_num_spilled_to_boost);

	stats = tree.get_stats();

	// Boost moves spilled joblets between spill lists, so num_spilled_joblets stays unchanged.
	CHECK(stats.num_spilled_joblets == k_num_spilled_low_joblets + 1);
	CHECK(num_joblets_at(stats, joblet_priority_t::normal) == 1 + k_num_resident_low_joblets + k_num_spilled_to_boost);
	CHECK(num_joblets_at(stats, joblet_priority_t::low) == k_num_low_joblets - k_num_resident_low_joblets - k_num_spilled_to_boost);
	CHECK(stats.num_total_joblets == k_num_low_joblets + 1);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Verify that every resident and spilled joblet returns exactly once.
	std::vector<bool> removed(low_joblets.size());
	uint32_t num_removed = 0;
	uint32_t num_removed_twice = 0;
	bool saw_normal_joblet = false;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		++num_removed;

		if (joblet == &normal_joblet)
		{
			saw_normal_joblet = true;
			continue;
		}

		const std::ptrdiff_t index = joblet - low_joblets.data();

		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)low_joblets.size());

		if (removed[index])
			++num_removed_twice;

		removed[index] = true;
	}

	CHECK(saw_normal_joblet);
	CHECK(num_removed == k_num_low_joblets + 1);
	CHECK(num_removed_twice == 0);

	stats = flushed_stats(tree, { &context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_joblets_per_subtree);
}

TEST_CASE("boost reaches the spill lists while the entries still hold the whole budget", "[joblet_tree][unit]")
{
	// Resident low joblets exceed one full period of boost calls.
	// Without the periodic spill-first turn, resident entries would consume every budget and starve spilled joblets.
	static constexpr uint32_t k_period = test_settings_t::k_boost_spilled_first_period;
	static constexpr uint32_t k_num_spilled_low_joblets = 64;
	static constexpr uint32_t k_num_low_joblets = k_num_joblets_per_subtree + k_num_spilled_low_joblets;
	static constexpr uint32_t k_budget = 16;

	static_assert(k_period * k_budget < k_num_joblets_per_subtree, "The entries must hold more than one period can raise");

	tree_t tree(1);

	thread_context_t context(tree);
	boost_context_t boost_context(tree);

	std::vector<joblet_t> low_joblets(k_num_low_joblets);
	joblet_t high_joblet;

	for (joblet_t& joblet : low_joblets)
		tree.add(context, joblet, (uint32_t)joblet_priority_t::low);

	tree.add(context, high_joblet, (uint32_t)joblet_priority_t::high);

	REQUIRE(tree.get_stats().num_spilled_joblets == k_num_spilled_low_joblets + 1);

	// Call 0 raises low to normal; each later call raises normal to high and low to normal.
	// The last call of the period boosts the spill list first.
	CHECK(tree.boost_n(boost_context, k_budget) == k_budget);

	for (uint32_t call_index = 1; call_index < k_period; ++call_index)
		CHECK(tree.boost_n(boost_context, k_budget) == 2 * k_budget);

	tree_stats_t stats = tree.get_stats();

	REQUIRE(num_joblets_at(stats, joblet_priority_t::high) == 1 + (k_period - 1) * k_budget);
	REQUIRE(num_joblets_at(stats, joblet_priority_t::normal) == k_budget);
	CHECK(stats.num_spilled_joblets == k_num_spilled_low_joblets + 1);

	// High joblets drain first, and each removal seats the highest-priority spilled joblet.
	// Spilled joblets boosted to normal enter at normal and drain before unboosted low joblets.
	uint32_t num_spilled_raised = 0;

	for (uint32_t index = 0; index < 1 + k_period * k_budget; ++index)
	{
		joblet_t* joblet = tree.try_remove(context);

		REQUIRE(joblet != nullptr);

		if (joblet != &high_joblet && joblet - low_joblets.data() >= (std::ptrdiff_t)k_num_joblets_per_subtree)
			++num_spilled_raised;
	}

	// The single spill-first turn must have boosted exactly k_budget spilled joblets.
	CHECK(num_spilled_raised == k_budget);

	CHECK(drain_and_count(tree, context) == k_num_low_joblets - k_period * k_budget);

	stats = flushed_stats(tree, { &context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_joblets_per_subtree);
}

TEST_CASE("boost loses no joblet against concurrent removals", "[joblet_tree][unit]")
{
	// Two workers remove and re-add joblets at random priorities while a heartbeat thread calls boost_n.
	// Exceed tree capacity so boost_n races against both work masks and spill-list drains.
	static constexpr uint32_t k_num_workers = 2;
	static constexpr uint32_t k_num_joblets = k_num_workers * k_num_joblets_per_subtree + 2000;
	static constexpr uint32_t k_num_rounds = 16;

	struct counted_joblet_t : joblet_t
	{
		std::atomic<uint32_t> num_runs{ 0 };
	};

	tree_t tree(k_num_workers);

	std::vector<thread_context_t> contexts(k_num_workers);

	for (uint32_t worker_index = 0; worker_index < k_num_workers; ++worker_index)
		REQUIRE(contexts[worker_index].initialize(tree, worker_index));

	boost_context_t boost_context(tree);

	REQUIRE(boost_context.is_valid());

	std::vector<counted_joblet_t> joblets(k_num_joblets);

	// Populate all priorities before thread start so boost_n sees mixed priorities on its first call.
	{
		std::mt19937 generator(1234);

		for (uint32_t joblet_index = 0; joblet_index < k_num_joblets; ++joblet_index)
		{
			const uint32_t priority = generator() % k_num_priorities;
			tree.add(contexts[joblet_index % k_num_workers], joblets[joblet_index], priority);
		}
	}

	std::atomic<uint32_t> num_completed{ 0 };
	std::atomic<uint32_t> num_unknown{ 0 };
	std::atomic<bool> is_running{ true };
	std::atomic<bool> has_boosted{ false };
	std::atomic<uint64_t> num_boosted{ 0 };

	// Wait for the first boost_n call before workers start so workers cannot finish before the heartbeat runs.
	std::thread heartbeat([&]
		{
			uint64_t num_boosted_local = 0;

			while (is_running.load(std::memory_order_relaxed))
			{
				num_boosted_local += tree.boost_n(boost_context, 16);
				has_boosted.store(true, std::memory_order_release);
			}

			num_boosted.store(num_boosted_local, std::memory_order_relaxed);
		});

	std::vector<std::thread> workers;

	for (uint32_t worker_index = 0; worker_index < k_num_workers; ++worker_index)
	{
		workers.emplace_back([&, worker_index]
			{
				thread_context_t& context = contexts[worker_index];
				std::mt19937 generator(worker_index + 1);

				while (!has_boosted.load(std::memory_order_acquire))
					std::this_thread::yield();

				while (num_completed.load(std::memory_order_relaxed) < k_num_joblets)
				{
					joblet_t* joblet = tree.try_remove(context);

					if (joblet == nullptr)
						continue;

					const std::ptrdiff_t index = static_cast<counted_joblet_t*>(joblet) - joblets.data();

					if (index < 0 || index >= (std::ptrdiff_t)k_num_joblets)
					{
						num_unknown.fetch_add(1, std::memory_order_relaxed);
						continue;
					}

					counted_joblet_t& counted = joblets[index];
					const uint32_t num_runs = counted.num_runs.fetch_add(1, std::memory_order_relaxed) + 1;

					if (num_runs < k_num_rounds)
					{
						const uint32_t priority = generator() % k_num_priorities;
						tree.add(context, counted, priority);
					}
					else
					{
						num_completed.fetch_add(1, std::memory_order_relaxed);
					}
				}

				// Flush cached free entries before the final stat check.
				context.flush();
			});
	}

	for (std::thread& worker : workers)
		worker.join();

	is_running.store(false, std::memory_order_relaxed);
	heartbeat.join();

	CHECK(num_unknown.load() == 0);
	CHECK(num_completed.load() == k_num_joblets);

	uint32_t num_wrong_counts = 0;

	for (const counted_joblet_t& joblet : joblets)
		num_wrong_counts += joblet.num_runs.load(std::memory_order_relaxed) == k_num_rounds ? 0 : 1;

	CHECK(num_wrong_counts == 0);

	// Verify that the heartbeat actually boosted work during the run.
	CHECK(num_boosted.load() != 0);

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}
