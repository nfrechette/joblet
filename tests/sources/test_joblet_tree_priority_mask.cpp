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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <random>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// Verifies masked try_remove across local subtrees, remote subtrees, and spill lists.
// Checks priority filtering, steal-mask filtering, priority-order preservation, and concurrent liveness.
// See [Priority Mask] in joblet_tree.impl.h.

namespace
{
	constexpr uint32_t k_realtime = (uint32_t)joblet_priority_t::realtime;
	constexpr uint32_t k_high = (uint32_t)joblet_priority_t::high;
	constexpr uint32_t k_normal = (uint32_t)joblet_priority_t::normal;
	constexpr uint32_t k_low = (uint32_t)joblet_priority_t::low;

	static_assert(tree_t::k_all_priorities_mask == 0xF);
	static_assert(tree_t::k_all_subtrees_mask == ~0ULL);

	// Stores the joblet's assigned priority and tracks how many rounds it completes.
	struct tagged_joblet_t : joblet_t
	{
		std::atomic<uint32_t> priority{ 0 };
		std::atomic<uint32_t> num_runs{ 0 };
	};

	void add_tagged(tree_t& tree, thread_context_t& context, std::vector<tagged_joblet_t>& joblets, uint32_t priority)
	{
		for (tagged_joblet_t& joblet : joblets)
		{
			joblet.priority.store(priority, std::memory_order_relaxed);
			tree.add(context, joblet, priority);
		}
	}

	// Drains masked joblets until try_remove returns nullptr and verifies each matches priority_mask.
	uint32_t drain_masked(tree_t& tree, thread_context_t& context, uint32_t priority_mask, std::vector<uint32_t>* out_priorities = nullptr,
		uint64_t steal_mask = tree_t::k_all_subtrees_mask)
	{
		uint32_t num_removed = 0;

		while (joblet_t* joblet = tree.try_remove(context, priority_mask, steal_mask))
		{
			const uint32_t priority = static_cast<tagged_joblet_t*>(joblet)->priority.load(std::memory_order_relaxed);

			CHECK(((priority_mask >> priority) & 1) != 0);

			if (out_priorities != nullptr)
				out_priorities->push_back(priority);

			++num_removed;
		}

		return num_removed;
	}

	void check_tree_is_empty(tree_t& tree, std::initializer_list<thread_context_t*> contexts)
	{
		const tree_stats_t stats = flushed_stats(tree, contexts);

		CHECK(stats.num_total_joblets == 0);
		CHECK(stats.num_spilled_joblets == 0);
		CHECK(stats.num_free_entries == tree_capacity(stats));
	}
}

TEST_CASE("priority mask takes only the priorities it holds, in order", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_per_priority = 100;

	tree_t tree(1);
	thread_context_t context(tree);

	std::vector<tagged_joblet_t> joblets[4] = {
		std::vector<tagged_joblet_t>(k_num_per_priority), std::vector<tagged_joblet_t>(k_num_per_priority),
		std::vector<tagged_joblet_t>(k_num_per_priority), std::vector<tagged_joblet_t>(k_num_per_priority) };

	// Add lowest priority first so insertion order cannot satisfy priority order by accident.
	for (uint32_t priority = 4; priority-- > 0;)
		add_tagged(tree, context, joblets[priority], priority);

	// An empty mask and bits above k_num_priorities must return nullptr even when work exists.
	CHECK(tree.try_remove(context, 0) == nullptr);
	CHECK(tree.try_remove(context, 1U << tree_t::k_num_priorities) == nullptr);

	CHECK(drain_masked(tree, context, 1U << k_low) == k_num_per_priority);

	std::vector<uint32_t> priorities;
	CHECK(drain_masked(tree, context, (1U << k_high) | (1U << k_normal), &priorities) == 2 * k_num_per_priority);

	for (uint32_t index = 0; index < priorities.size(); ++index)
		CHECK(priorities[index] == (index < k_num_per_priority ? k_high : k_normal));

	// ~0U matches all priorities, leaving only realtime joblets in the tree.
	CHECK(drain_masked(tree, context, ~0U) == k_num_per_priority);
	CHECK(tree.try_remove(context) == nullptr);

	check_tree_is_empty(tree, { &context });
}

TEST_CASE("priority mask takes work from another subtree in the strict order", "[joblet_tree][unit]")
{
	// Subtree 0 holds low work; subtree 1 holds high and normal work.
	// A high+low mask must drain subtree 1's high work before local low work and skip normal work.
	static constexpr uint32_t k_num = 50;

	tree_t tree(2);
	thread_context_t context(tree, 0);
	thread_context_t other_context(tree, 1);

	std::vector<tagged_joblet_t> low_joblets(k_num);
	std::vector<tagged_joblet_t> high_joblets(k_num);
	std::vector<tagged_joblet_t> normal_joblets(k_num);

	add_tagged(tree, context, low_joblets, k_low);
	add_tagged(tree, other_context, high_joblets, k_high);
	add_tagged(tree, other_context, normal_joblets, k_normal);

	CHECK(tree.try_remove(context, 1U << k_realtime) == nullptr);

	std::vector<uint32_t> priorities;
	CHECK(drain_masked(tree, context, (1U << k_high) | (1U << k_low), &priorities) == 2 * k_num);

	for (uint32_t index = 0; index < priorities.size(); ++index)
		CHECK(priorities[index] == (index < k_num ? k_high : k_low));

	CHECK(drain_masked(tree, context, 1U << k_normal) == k_num);

	check_tree_is_empty(tree, { &context, &other_context });
}

TEST_CASE("priority mask reaches another subtree after its own subtree empties", "[joblet_tree][unit]")
{
	// Subtree 0 holds high work; subtree 1 holds low work.
	// After subtree 0 empties, a deferred leaf clear can leave a stale bit that causes one miss.
	// That miss clears the bit, so the next call must steal low work from subtree 1.
	static constexpr uint32_t k_num = 50;

	tree_t tree(2);
	thread_context_t context(tree, 0);
	thread_context_t other_context(tree, 1);

	std::vector<tagged_joblet_t> high_joblets(k_num);
	std::vector<tagged_joblet_t> low_joblets(k_num);

	add_tagged(tree, context, high_joblets, k_high);
	add_tagged(tree, other_context, low_joblets, k_low);

	for (uint32_t index = 0; index < k_num; ++index)
	{
		joblet_t* joblet = tree.try_remove(context, tree_t::k_all_priorities_mask);
		REQUIRE(joblet != nullptr);
		CHECK(static_cast<tagged_joblet_t*>(joblet)->priority.load(std::memory_order_relaxed) == k_high);
	}

	// At most one consecutive miss is allowed while work remains.
	uint32_t num_removed = 0;
	uint32_t num_misses = 0;
	uint32_t num_misses_in_a_row = 0;

	while (num_removed < k_num)
	{
		if (joblet_t* joblet = tree.try_remove(context, tree_t::k_all_priorities_mask))
		{
			CHECK(static_cast<tagged_joblet_t*>(joblet)->priority.load(std::memory_order_relaxed) == k_low);
			num_misses_in_a_row = 0;
			++num_removed;
		}
		else
		{
			++num_misses;
			++num_misses_in_a_row;
			REQUIRE(num_misses_in_a_row < 2);
		}
	}

	// With deferred leaf clear enabled, expect exactly one miss on the stale high bit; otherwise zero.
	if constexpr (test_settings_t::k_defer_cached_leaf_clear)
		CHECK(num_misses == 1);
	else
		CHECK(num_misses == 0);

	CHECK(tree.try_remove(context, tree_t::k_all_priorities_mask) == nullptr);

	check_tree_is_empty(tree, { &context, &other_context });
}

TEST_CASE("priority mask takes spilled joblets of its priorities only", "[joblet_tree][unit]")
{
	// Fill the single subtree with high work so all subsequent low joblets spill.
	static constexpr uint32_t k_num_spilled = 16;

	tree_t tree(1);
	thread_context_t context(tree);

	std::vector<tagged_joblet_t> high_joblets(k_num_joblets_per_subtree);
	std::vector<tagged_joblet_t> low_joblets(k_num_spilled);

	add_tagged(tree, context, high_joblets, k_high);
	add_tagged(tree, context, low_joblets, k_low);

	REQUIRE(tree.get_stats().num_spilled_joblets == k_num_spilled);

	// Neither resident slots nor spill lists hold normal work.
	CHECK(tree.try_remove(context, 1U << k_normal) == nullptr);

	// Spill lists return joblets in FIFO order when drained by mask.
	for (uint32_t index = 0; index < k_num_spilled; ++index)
		CHECK(tree.try_remove(context, 1U << k_low) == &low_joblets[index]);

	CHECK(tree.try_remove(context, 1U << k_low) == nullptr);
	CHECK(tree.get_stats().num_spilled_joblets == 0);
	CHECK(drain_masked(tree, context, 1U << k_high) == k_num_joblets_per_subtree);

	check_tree_is_empty(tree, { &context });
}

TEST_CASE("steal mask takes work only from the subtrees it holds", "[joblet_tree][unit]")
{
	// Subtree 0 starts empty; subtrees 1, 2, and 3 hold high, normal, and realtime work.
	// The steal mask limits remote candidates while strict priority order holds among allowed subtrees.
	static constexpr uint32_t k_num = 50;

	tree_t tree(4);
	thread_context_t context(tree, 0);
	thread_context_t high_context(tree, 1);
	thread_context_t normal_context(tree, 2);
	thread_context_t realtime_context(tree, 3);

	std::vector<tagged_joblet_t> low_joblets(k_num);
	std::vector<tagged_joblet_t> high_joblets(k_num);
	std::vector<tagged_joblet_t> normal_joblets(k_num);
	std::vector<tagged_joblet_t> realtime_joblets(k_num);

	add_tagged(tree, high_context, high_joblets, k_high);
	add_tagged(tree, normal_context, normal_joblets, k_normal);
	add_tagged(tree, realtime_context, realtime_joblets, k_realtime);

	// With subtree 0 empty, a steal mask of 0 or self-only returns nullptr despite remote work.
	CHECK(tree.try_remove(context, tree_t::k_all_priorities_mask, 0) == nullptr);
	CHECK(tree.try_remove(context, tree_t::k_all_priorities_mask, 1ULL << 0) == nullptr);

	// Subtree 3 holds realtime work, which the high-only priority mask excludes.
	CHECK(tree.try_remove(context, 1U << k_high, 1ULL << 3) == nullptr);

	// Out-of-range subtree bits in steal_mask have no effect.
	CHECK(tree.try_remove(context, 1U << k_high, ~0ULL << 4) == nullptr);

	// Normal+low mask with subtree 2 takes normal before local low and ignores excluded priorities.
	add_tagged(tree, context, low_joblets, k_low);

	std::vector<uint32_t> priorities;
	CHECK(drain_masked(tree, context, (1U << k_normal) | (1U << k_low), &priorities, 1ULL << 2) == 2 * k_num);

	for (uint32_t index = 0; index < priorities.size(); ++index)
		CHECK(priorities[index] == (index < k_num ? k_normal : k_low));

	// A steal mask may withhold work, but it must not invert priority against unmasked work.
	// Because lower-priority work is eligible in subtrees 0 and 1, realtime in subtree 3 runs first.
	add_tagged(tree, context, low_joblets, k_low);

	priorities.clear();
	CHECK(drain_masked(tree, context, tree_t::k_all_priorities_mask, &priorities, 1ULL << 1) == 3 * k_num);

	for (uint32_t index = 0; index < priorities.size(); ++index)
		CHECK(priorities[index] == (index < k_num ? k_realtime : index < 2 * k_num ? k_high : k_low));

	check_tree_is_empty(tree, { &context, &high_context, &normal_context, &realtime_context });
}

TEST_CASE("steal mask holds a call back while the work outside it is all there is", "[joblet_tree][unit]")
{
	// With only out-of-mask realtime work present, steal_mask 0 returns nullptr.
	// Once subtree 0 holds low work, the call takes realtime first rather than inverting priority.
	tree_t tree(2);
	thread_context_t context(tree, 0);
	thread_context_t other_context(tree, 1);

	std::vector<tagged_joblet_t> realtime_joblets(1);
	std::vector<tagged_joblet_t> low_joblets(1);

	add_tagged(tree, other_context, realtime_joblets, k_realtime);

	for (uint32_t call = 0; call < 4; ++call)
		CHECK(tree.try_remove(context, tree_t::k_all_priorities_mask, 0) == nullptr);

	add_tagged(tree, context, low_joblets, k_low);

	CHECK(tree.try_remove(context, tree_t::k_all_priorities_mask, 0) == &realtime_joblets[0]);
	CHECK(tree.try_remove(context, tree_t::k_all_priorities_mask, 0) == &low_joblets[0]);

	check_tree_is_empty(tree, { &context, &other_context });
}

TEST_CASE("steal mask takes spilled joblets only from the subtrees it holds", "[joblet_tree][unit]")
{
	// Fill both subtrees from subtree 1 so all subsequent low joblets spill onto subtree 1's spill list.
	static constexpr uint32_t k_num_spilled = 16;

	tree_t tree(2);
	thread_context_t context(tree, 0);
	thread_context_t other_context(tree, 1);

	std::vector<tagged_joblet_t> high_joblets(2 * k_num_joblets_per_subtree);
	std::vector<tagged_joblet_t> low_joblets(k_num_spilled);

	add_tagged(tree, other_context, high_joblets, k_high);
	add_tagged(tree, other_context, low_joblets, k_low);

	REQUIRE(tree.get_stats().num_spilled_joblets == k_num_spilled);

	CHECK(tree.try_remove(context, 1U << k_low, 0) == nullptr);
	CHECK(tree.try_remove(context, 1U << k_low, 1ULL << 0) == nullptr);

	// Spill lists return joblets in FIFO order when drained by mask.
	for (uint32_t index = 0; index < k_num_spilled; ++index)
		CHECK(tree.try_remove(context, 1U << k_low, 1ULL << 1) == &low_joblets[index]);

	CHECK(tree.get_stats().num_spilled_joblets == 0);
	CHECK(drain_masked(tree, context, 1U << k_high) == 2 * k_num_joblets_per_subtree);

	check_tree_is_empty(tree, { &context, &other_context });
}

TEST_CASE("contains and contains_below report resident and spilled work", "[joblet_tree][unit]")
{
	tree_t tree(2);

	thread_context_t context0(tree, 0);
	thread_context_t context1(tree, 1);

	CHECK(tree.empty());
	CHECK(!tree.contains());
	CHECK(!tree.contains(0));
	CHECK(!tree.contains_below(k_num_priorities));

	joblet_t low_job;
	tree.add(context0, low_job, k_low);

	CHECK(!tree.empty());
	CHECK(tree.contains());
	CHECK(tree.contains(1U << k_low));
	CHECK(tree.contains((1U << k_high) | (1U << k_low)));
	CHECK(!tree.contains((1U << k_realtime) | (1U << k_high) | (1U << k_normal)));
	CHECK(!tree.contains(0));
	CHECK(!tree.contains_below(k_low));
	CHECK(tree.contains_below(k_num_priorities));

	CHECK(tree.try_remove(context0) == &low_job);

	// Drain any deferred clear bit before checking empty.
	CHECK(tree.try_remove(context0) == nullptr);
	CHECK(tree.empty());
	CHECK(!tree.contains());
	CHECK(!tree.contains_below(k_num_priorities));

	// Spill into priority k_low and verify both queries see spilled-only work.
	std::vector<joblet_t> jobs(2 * k_num_joblets_per_subtree + 8);
	for (joblet_t& job : jobs)
		tree.add(context0, job, k_low);

	CHECK(!tree.empty());
	CHECK(tree.contains(1U << k_low));
	CHECK(tree.contains_below(k_num_priorities));
	CHECK(!tree.contains_below(k_low));

	while (tree.try_remove(context1) != nullptr)
		;

	check_tree_is_empty(tree, { &context0, &context1 });
	CHECK(tree.empty());
}

TEST_CASE("try_remove_final clears local stale bits and reaches remote work", "[joblet_tree][unit]")
{
	tree_t tree(2);

	thread_context_t local_context(tree, 0);
	thread_context_t remote_context(tree, 1);

	// Seed a deferred local work bit on subtree 0 at k_realtime and k_high.
	joblet_t seed_rt;
	joblet_t seed_high;
	tree.add(local_context, seed_rt, k_realtime);
	tree.add(local_context, seed_high, k_high);
	REQUIRE(tree.try_remove(local_context) == &seed_rt);
	REQUIRE(tree.try_remove(local_context) == &seed_high);

	// Add real work on subtree 1 at k_high.
	joblet_t remote_job;
	tree.add(remote_context, remote_job, k_high);

	const uint32_t foreground_mask = (1U << k_realtime) | (1U << k_high);

	// A single try_remove_final clears the stale local bits and steals remote_job.
	CHECK(tree.try_remove_final(local_context, foreground_mask) == &remote_job);
	CHECK(tree.try_remove_final(local_context, foreground_mask) == nullptr);
	CHECK(tree.try_remove_final(local_context, 0) == nullptr);

	check_tree_is_empty(tree, { &local_context, &remote_context });
}

#if JOBLET_TEST_TRAPS_INVALID_CONTEXT && JOBLET_TEST_CAN_FORK
TEST_CASE("priority mask traps a context registered with another tree", "[joblet_tree][unit]")
{
	tree_t first_tree(1);
	tree_t second_tree(1);

	thread_context_t context(first_tree);

	joblet_t joblet;
	first_tree.add(context, joblet, k_normal);

	CHECK(terminates_with_trap([&]() { (void)second_tree.try_remove(context, tree_t::k_all_priorities_mask); }));
	CHECK(first_tree.try_remove(context, tree_t::k_all_priorities_mask) == &joblet);

	check_tree_is_empty(first_tree, { &context });
}
#endif

namespace
{
	constexpr uint32_t k_num_stress_workers = 4;

	// Runs 4 workers that remove with per-worker masks and re-add joblets at random priorities for 8 rounds.
	// Total joblets exceed tree capacity so spill lists participate.
	// The union of worker masks must cover every priority and subtree so no joblet strands.
	void run_masked_workers(const uint32_t (&priority_masks)[k_num_stress_workers], const uint64_t (&steal_masks)[k_num_stress_workers])
	{
		static constexpr uint32_t k_num_workers = k_num_stress_workers;
		static constexpr uint32_t k_num_joblets = k_num_workers * k_num_joblets_per_subtree + 2000;
		static constexpr uint32_t k_num_rounds = 8;

		tree_t tree(k_num_workers);

		std::vector<thread_context_t> contexts(k_num_workers);

		for (uint32_t worker_index = 0; worker_index < k_num_workers; ++worker_index)
			REQUIRE(contexts[worker_index].initialize(tree, worker_index));

		std::vector<tagged_joblet_t> joblets(k_num_joblets);

		{
			std::mt19937 generator(1234);

			for (uint32_t joblet_index = 0; joblet_index < k_num_joblets; ++joblet_index)
			{
				const uint32_t priority = generator() % k_num_priorities;
				joblets[joblet_index].priority.store(priority, std::memory_order_relaxed);
				tree.add(contexts[joblet_index % k_num_workers], joblets[joblet_index], priority);
			}
		}

		REQUIRE(tree.get_stats().num_spilled_joblets > 0);

		std::atomic<uint32_t> num_completed{ 0 };
		std::atomic<uint32_t> num_outside_mask{ 0 };
		std::atomic<uint32_t> num_unknown{ 0 };
		std::atomic<uint32_t> num_ready{ 0 };

		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);

		std::vector<std::thread> workers;

		for (uint32_t worker_index = 0; worker_index < k_num_workers; ++worker_index)
		{
			workers.emplace_back([&, worker_index]
				{
					thread_context_t& context = contexts[worker_index];
					const uint32_t priority_mask = priority_masks[worker_index];
					const uint64_t steal_mask = steal_masks[worker_index];
					std::mt19937 generator(worker_index + 1);

					// Synchronize worker start so all threads contend immediately.
					num_ready.fetch_add(1, std::memory_order_acq_rel);
					while (num_ready.load(std::memory_order_acquire) != k_num_workers)
						std::this_thread::yield();

					uint32_t num_misses = 0;

					while (num_completed.load(std::memory_order_relaxed) < k_num_joblets)
					{
						joblet_t* joblet = tree.try_remove(context, priority_mask, steal_mask);

						if (joblet == nullptr)
						{
							// Exit on a 60-second deadline if a stranded joblet prevents completion.
							if ((++num_misses & 0xFFFF) == 0 && std::chrono::steady_clock::now() > deadline)
								break;
							continue;
						}

						const std::ptrdiff_t index = static_cast<tagged_joblet_t*>(joblet) - joblets.data();

						if (index < 0 || index >= (std::ptrdiff_t)k_num_joblets)
						{
							num_unknown.fetch_add(1, std::memory_order_relaxed);
							continue;
						}

						tagged_joblet_t& tagged = joblets[index];

						if (((priority_mask >> tagged.priority.load(std::memory_order_relaxed)) & 1) == 0)
							num_outside_mask.fetch_add(1, std::memory_order_relaxed);

						const uint32_t num_runs = tagged.num_runs.fetch_add(1, std::memory_order_relaxed) + 1;

						if (num_runs < k_num_rounds)
						{
							const uint32_t priority = generator() % k_num_priorities;
							tagged.priority.store(priority, std::memory_order_relaxed);
							tree.add(context, tagged, priority);
						}
						else
						{
							num_completed.fetch_add(1, std::memory_order_relaxed);
						}
					}

					context.flush();
				});
		}

		for (std::thread& worker : workers)
			worker.join();

		CHECK(num_completed.load() == k_num_joblets);
		CHECK(num_outside_mask.load() == 0);
		CHECK(num_unknown.load() == 0);

		for (const tagged_joblet_t& joblet : joblets)
			CHECK(joblet.num_runs.load() == k_num_rounds);

		check_tree_is_empty(tree, {});
	}
}

TEST_CASE("priority masks lose no joblet against concurrent removals", "[joblet_tree][unit]")
{
	// Split workers into foreground (realtime, high) and background (normal, low) pairs across all subtrees.
	static constexpr uint32_t k_foreground_mask = (1U << k_realtime) | (1U << k_high);
	static constexpr uint32_t k_background_mask = (1U << k_normal) | (1U << k_low);

	run_masked_workers({ k_foreground_mask, k_foreground_mask, k_background_mask, k_background_mask },
		{ tree_t::k_all_subtrees_mask, tree_t::k_all_subtrees_mask, tree_t::k_all_subtrees_mask, tree_t::k_all_subtrees_mask });
}

TEST_CASE("steal masks lose no joblet against concurrent removals", "[joblet_tree][unit]")
{
	// Arrange steal masks in a ring so each worker steals only from the next subtree.
	static constexpr uint32_t k_all = tree_t::k_all_priorities_mask;

	run_masked_workers({ k_all, k_all, k_all, k_all }, { 1ULL << 1, 1ULL << 2, 1ULL << 3, 1ULL << 0 });
}

TEST_CASE("priority and steal masks lose no joblet against concurrent removals", "[joblet_tree][unit]")
{
	// Pair foreground and background priority masks with partial steal masks that still cover every subtree.
	static constexpr uint32_t k_foreground_mask = (1U << k_realtime) | (1U << k_high);
	static constexpr uint32_t k_background_mask = (1U << k_normal) | (1U << k_low);

	run_masked_workers({ k_foreground_mask, k_foreground_mask, k_background_mask, k_background_mask },
		{ (1ULL << 1) | (1ULL << 2), (1ULL << 0) | (1ULL << 3), (1ULL << 3) | (1ULL << 0), (1ULL << 2) | (1ULL << 1) });
}
