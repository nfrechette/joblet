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

// This file instantiates single-subtree trees, so it requires the full tree implementation.
#define JOBLET_EXTERN_TEMPLATE_IMPL
#include "test_utils.h"

#include <joblet/joblet_tree.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

using namespace joblet;

// These tests verify k_topology set to single_subtree, which removes the root level.
// The cases cover subtree count clamping, aliased contexts, batch adds, spills, masks, boost,
// starved removal, tags, idle wake, the no-miss guarantee, and concurrent stress.
//
// Each settings struct derives from test_settings_t, so every build variant tests its own flags.

namespace
{
	struct single_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::single_subtree;
	};

	// Use a two-leaf subtree so full-tree tests fill capacity with few joblets.
	struct small_single_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::single_subtree;
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = 2;
	};

	struct starved_single_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::single_subtree;
		static constexpr uint32_t k_starved_removal_period = 4;
	};

	struct tagged_single_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::single_subtree;
		static constexpr bool k_joblet_tags = true;
	};

	struct idle_single_settings_t : joblet_test::test_settings_t
	{
		static constexpr joblet_tree_topology_t k_topology = joblet_tree_topology_t::single_subtree;
		static constexpr bool k_idle_wake = true;
	};

	using single_tree_t = joblet_tree_t<4, single_settings_t>;
	using single_context_t = single_tree_t::thread_context_t;
	using single_boost_context_t = single_tree_t::boost_context_t;
	using single_stats_t = single_tree_t::tree_stats_t;

	using small_single_tree_t = joblet_tree_t<4, small_single_settings_t>;
	using small_single_context_t = small_single_tree_t::thread_context_t;

	// Stores the priority that the test assigns to the joblet on add.
	struct priority_job_t : joblet_t
	{
		uint32_t priority = 0;
	};

	template<class tree_type>
	static uint32_t num_accounted_entries(const typename tree_type::tree_stats_t& stats)
	{
		return stats.num_free_entries + stats.num_total_joblets - stats.num_spilled_joblets;
	}

	// Allocates an aligned buffer for placement construction with make().
	class single_buffer_t
	{
	public:
		explicit single_buffer_t(size_t size)
			: m_data(::operator new(size, std::align_val_t(single_tree_t::k_buffer_alignment)))
			, m_size(size)
		{
		}

		~single_buffer_t() { ::operator delete(m_data, std::align_val_t(single_tree_t::k_buffer_alignment)); }

		single_buffer_t(const single_buffer_t&) = delete;
		single_buffer_t& operator=(const single_buffer_t&) = delete;

		void* data() const { return m_data; }
		size_t size() const { return m_size; }

	private:
		void* m_data;
		size_t m_size;
	};
}

// The topology setting changes the tree type, clamps k_max_subtrees to 1, and omits root storage.
static_assert(single_tree_t::k_max_subtrees == 1);
static_assert(!std::is_same_v<single_tree_t, joblet_test::tree_t>);
static_assert(!std::is_same_v<single_context_t, joblet_test::thread_context_t>);
static_assert(sizeof(single_tree_t) % single_tree_t::k_buffer_alignment == 0);
static_assert(single_tree_t::calculate_size(1) < joblet_test::tree_t::calculate_size(1));
static_assert(single_tree_t::calculate_size(1) == single_tree_t::calculate_size(64));
static_assert(single_tree_t::calculate_size(0) < single_tree_t::calculate_size(1));

TEST_CASE("tree of one subtree builds one subtree whatever the count", "[joblet_tree][unit]")
{
	{
		single_tree_t tree(1);
		REQUIRE(tree.is_valid());
		CHECK(tree.get_stats().num_subtrees == 1);
		CHECK(tree.get_stats().num_free_entries == single_tree_t::k_num_joblets_per_subtree);
	}

	{
		single_tree_t tree(8);
		REQUIRE(tree.is_valid());
		CHECK(tree.get_stats().num_subtrees == 1);
		CHECK(tree.get_stats().num_free_entries == single_tree_t::k_num_joblets_per_subtree);
	}

	{
		single_tree_t tree(0);
		CHECK(!tree.is_valid());

		single_context_t context;
		CHECK(!context.initialize(tree));
		CHECK(!context.is_valid());
	}

	// Reuse the same placement buffer across two lifecycles to verify destroy and make leave clean state.
	single_buffer_t buffer(single_tree_t::calculate_size(4));

	for (uint32_t round = 0; round < 2; ++round)
	{
		single_tree_t* tree = single_tree_t::make(buffer.data(), buffer.size(), 4);
		REQUIRE(tree != nullptr);
		REQUIRE(tree->is_valid());
		CHECK(tree->get_stats().num_subtrees == 1);
		CHECK(tree->get_stats().num_total_joblets == 0);

		single_context_t context(*tree);
		REQUIRE(context.is_valid());

		std::vector<priority_job_t> joblets(100);
		for (priority_job_t& joblet : joblets)
			tree->add(context, joblet, 2);

		uint32_t num_removed = 0;
		while (tree->try_remove(context) != nullptr)
			++num_removed;

		CHECK(num_removed == joblets.size());

		context.flush();
		single_tree_t::destroy(tree);
	}
}

TEST_CASE("tree of one subtree removes in priority order with aliased contexts", "[joblet_tree][unit]")
{
	single_tree_t tree(1);

	// All five contexts alias subtree 0, each with its own scan bias lane.
	std::vector<single_context_t> contexts(5);
	for (single_context_t& context : contexts)
		REQUIRE(context.initialize(tree));

	std::vector<priority_job_t> joblets(joblet_test::k_num_test_joblets);
	std::mt19937 random(7);

	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
	{
		priority_job_t& joblet = joblets[joblet_index];
		joblet.priority = random() % single_tree_t::k_num_priorities;
		tree.add(contexts[joblet_index % contexts.size()], joblet, joblet.priority);
	}

	uint32_t last_priority = 0;
	uint32_t num_removed = 0;
	bool is_in_order = true;

	for (uint32_t step = 0; num_removed < joblets.size(); ++step)
	{
		joblet_t* joblet = tree.try_remove(contexts[step % contexts.size()]);
		REQUIRE(joblet != nullptr);

		const uint32_t priority = static_cast<priority_job_t*>(joblet)->priority;
		is_in_order &= priority >= last_priority;
		last_priority = priority;
		++num_removed;
	}

	CHECK(is_in_order);

	for (single_context_t& context : contexts)
		CHECK(tree.try_remove(context) == nullptr);

	for (single_context_t& context : contexts)
		context.flush();

	const single_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == single_tree_t::k_num_joblets_per_subtree);
}

TEST_CASE("tree of one subtree takes a batch and hands every joblet back", "[joblet_tree][unit]")
{
	single_tree_t tree(1);
	single_context_t context(tree);
	REQUIRE(context.is_valid());

	// Cover batch sizes that fit in one leaf, span leaves, and exceed subtree capacity.
	const uint32_t run_lengths[] = { 1, 7, 64, 200, single_tree_t::k_num_joblets_per_subtree + 300 };

	for (uint32_t run_length : run_lengths)
	{
		std::vector<priority_job_t> joblets(run_length);
		std::vector<joblet_t*> handles;

		for (priority_job_t& joblet : joblets)
			handles.push_back(&joblet);

		tree.add(context, handles.data(), run_length, 1);

		std::vector<joblet_t*> removed;
		while (joblet_t* joblet = tree.try_remove(context))
			removed.push_back(joblet);

		std::sort(handles.begin(), handles.end());
		std::sort(removed.begin(), removed.end());
		CHECK(removed == handles);
	}

	context.flush();

	const single_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == single_tree_t::k_num_joblets_per_subtree);
}

TEST_CASE("tree of one subtree evicts and spills when full and keeps the order", "[joblet_tree][unit]")
{
	small_single_tree_t tree(1);

	std::vector<small_single_context_t> contexts(3);
	for (small_single_context_t& context : contexts)
		REQUIRE(context.initialize(tree));

	static constexpr uint32_t k_capacity = small_single_tree_t::k_num_joblets_per_subtree;

	// Fill the subtree with priority 3 work, then add higher priorities to force evictions and spills.
	std::vector<priority_job_t> joblets(k_capacity * 4);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
	{
		priority_job_t& joblet = joblets[joblet_index];
		joblet.priority = joblet_index < k_capacity ? 3 : uint32_t(joblet_index % 3);
		tree.add(contexts[joblet_index % contexts.size()], joblet, joblet.priority);
	}

	{
		for (small_single_context_t& context : contexts)
			context.flush();

		const auto stats = tree.get_stats();
		CHECK(stats.num_total_joblets == joblets.size());
		CHECK(stats.num_spilled_joblets != 0);
		CHECK(num_accounted_entries<small_single_tree_t>(stats) == k_capacity);
	}

	// Spill lists make no ordering guarantee, so verify that every joblet returns.
	std::vector<uint32_t> num_removed_by_priority(small_single_tree_t::k_num_priorities, 0);
	uint32_t num_removed = 0;
	uint32_t num_misses = 0;

	while (num_removed < joblets.size() && num_misses < 16)
	{
		joblet_t* joblet = tree.try_remove(contexts[num_removed % contexts.size()]);

		if (joblet == nullptr)
		{
			++num_misses;
			continue;
		}

		++num_removed_by_priority[static_cast<priority_job_t*>(joblet)->priority];
		++num_removed;
	}

	CHECK(num_removed == joblets.size());
	CHECK(num_removed_by_priority[3] == k_capacity);

	for (small_single_context_t& context : contexts)
		context.flush();

	const auto stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_capacity);
}

TEST_CASE("tree of one subtree ignores the steal mask of a masked removal", "[joblet_tree][unit]")
{
	single_tree_t tree(1);
	single_context_t adder(tree);
	single_context_t taker(tree);

	std::vector<priority_job_t> joblets(8);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
	{
		joblets[joblet_index].priority = uint32_t(joblet_index % 2) + 1;
		tree.add(adder, joblets[joblet_index], joblets[joblet_index].priority);
	}

	// Priorities excluded from the priority mask remain in the tree.
	CHECK(tree.try_remove(taker, 1U << 0, 0) == nullptr);
	CHECK(tree.try_remove(taker, 1U << 3, 0) == nullptr);

	// A steal mask of 0 still drains subtree 0 because every context owns it.
	for (uint32_t step = 0; step < 4; ++step)
	{
		joblet_t* joblet = tree.try_remove(taker, 1U << 2, 0);
		REQUIRE(joblet != nullptr);
		CHECK(static_cast<priority_job_t*>(joblet)->priority == 2);
	}

	CHECK(tree.try_remove(taker, 1U << 2, 0) == nullptr);

	for (uint32_t step = 0; step < 4; ++step)
	{
		joblet_t* joblet = tree.try_remove(taker, ~0U, single_tree_t::k_all_subtrees_mask);
		REQUIRE(joblet != nullptr);
		CHECK(static_cast<priority_job_t*>(joblet)->priority == 1);
	}

	CHECK(tree.try_remove(taker, ~0U, 0) == nullptr);

	adder.flush();
	taker.flush();
}

TEST_CASE("tree of one subtree takes spilled work in a masked removal", "[joblet_tree][unit]")
{
	small_single_tree_t tree(1);
	small_single_context_t context(tree);

	static constexpr uint32_t k_capacity = small_single_tree_t::k_num_joblets_per_subtree;

	std::vector<priority_job_t> joblets(k_capacity * 2);
	for (priority_job_t& joblet : joblets)
	{
		joblet.priority = 1;
		tree.add(context, joblet, 1);
	}

	CHECK(tree.get_stats().num_spilled_joblets != 0);

	uint32_t num_removed = 0;
	uint32_t num_misses = 0;
	while (num_removed < joblets.size() && num_misses < 16)
	{
		if (tree.try_remove(context, 1U << 1, 0) != nullptr)
			++num_removed;
		else
			++num_misses;
	}

	CHECK(num_removed == joblets.size());

	context.flush();
	CHECK(tree.get_stats().num_total_joblets == 0);
}

TEST_CASE("tree of one subtree answers contains_below from its subtree and its spill counts", "[joblet_tree][unit]")
{
	small_single_tree_t tree(1);
	small_single_context_t context(tree);

	static constexpr uint32_t k_capacity = small_single_tree_t::k_num_joblets_per_subtree;

	CHECK(!tree.contains_below(3));

	priority_job_t resident;
	tree.add(context, resident, 1);

	CHECK(!tree.contains_below(0));
	CHECK(!tree.contains_below(1));
	CHECK(tree.contains_below(2));
	CHECK(tree.contains_below(3));

	// A set bit may lie until a miss clears it, so drain to nullptr before the check.
	REQUIRE(tree.try_remove(context) == &resident);
	CHECK(tree.try_remove(context) == nullptr);
	CHECK(!tree.contains_below(3));

	// Overflow priority 0 into spill lists so contains_below must also check spill counts.
	std::vector<priority_job_t> joblets(k_capacity + 8);
	for (priority_job_t& joblet : joblets)
		tree.add(context, joblet, 0);

	CHECK(tree.get_stats().num_spilled_joblets != 0);
	CHECK(tree.contains_below(1));

	uint32_t num_removed = 0;
	while (tree.try_remove(context) != nullptr)
		++num_removed;

	CHECK(num_removed == joblets.size());
	CHECK(!tree.contains_below(1));

	context.flush();
}

TEST_CASE("tree of one subtree raises resident and spilled joblets with boost_n", "[joblet_tree][unit]")
{
	small_single_tree_t tree(1);
	small_single_context_t context(tree);
	small_single_tree_t::boost_context_t boost_context(tree);
	REQUIRE(boost_context.is_valid());

	static constexpr uint32_t k_capacity = small_single_tree_t::k_num_joblets_per_subtree;

	// Keep one priority 0 joblet in the tree so boost_n treats priority 3 work as starved.
	priority_job_t urgent;
	tree.add(context, urgent, 0);

	// Add twice the capacity at priority 3 so half of the joblets spill.
	std::vector<priority_job_t> joblets(k_capacity * 2);
	for (priority_job_t& joblet : joblets)
		tree.add(context, joblet, 3);

	CHECK(tree.get_stats().num_spilled_joblets != 0);

	// Repeat boost_n until priority 3 empties because a later call can promote an already boosted joblet.
	for (uint32_t call = 0; call < 64 && tree.get_stats().num_joblets[3] != 0; ++call)
		(void)tree.boost_n(boost_context, uint32_t(joblets.size()));

	const auto stats = tree.get_stats();
	CHECK(stats.num_joblets[0] == 1);
	CHECK(stats.num_joblets[3] == 0);
	CHECK(stats.num_joblets[1] + stats.num_joblets[2] == joblets.size());
	CHECK(stats.num_total_joblets == joblets.size() + 1);

	REQUIRE(tree.try_remove(context) == &urgent);

	uint32_t num_removed = 0;
	uint32_t num_misses = 0;
	while (num_removed < joblets.size() && num_misses < 16)
	{
		if (tree.try_remove(context) != nullptr)
			++num_removed;
		else
			++num_misses;
	}

	CHECK(num_removed == joblets.size());

	context.flush();
}

TEST_CASE("tree of one subtree serves a starved priority", "[joblet_tree][unit]")
{
	using starved_tree_t = joblet_tree_t<4, starved_single_settings_t>;

	starved_tree_t tree(1);
	starved_tree_t::thread_context_t context(tree);

	// Populate priority 1 and priority 3 work together.
	// With k_starved_removal_period set to 4, every fourth removal serves priority 3.
	std::vector<priority_job_t> joblets(400);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
	{
		joblets[joblet_index].priority = joblet_index < 200 ? 1 : 3;
		tree.add(context, joblets[joblet_index], joblets[joblet_index].priority);
	}

	uint32_t num_starved_before_drain = 0;
	for (uint32_t step = 0; step < 100; ++step)
	{
		joblet_t* joblet = tree.try_remove(context);
		REQUIRE(joblet != nullptr);

		if (static_cast<priority_job_t*>(joblet)->priority == 3)
			++num_starved_before_drain;
	}

	CHECK(num_starved_before_drain >= 20);

	uint32_t num_removed = 100;
	while (tree.try_remove(context) != nullptr)
		++num_removed;

	CHECK(num_removed == joblets.size());

	context.flush();
}

TEST_CASE("tree of one subtree keeps the tags", "[joblet_tree][unit]")
{
	using tagged_tree_t = joblet_tree_t<4, tagged_single_settings_t>;

	tagged_tree_t tree(1);
	tagged_tree_t::thread_context_t context(tree);

	std::vector<joblet_t> joblets(300);
	for (size_t joblet_index = 0; joblet_index < joblets.size(); ++joblet_index)
		tree.add(context, make_joblet_ptr(joblets[joblet_index], uint32_t(joblet_index % 8)), uint32_t(joblet_index % 4));

	uint32_t num_removed = 0;
	bool are_tags_kept = true;

	while (joblet_ptr_t joblet = tree.try_remove(context))
	{
		const size_t joblet_index = size_t(get_joblet(joblet) - joblets.data());
		are_tags_kept &= get_joblet_tag(joblet) == uint32_t(joblet_index % 8);
		++num_removed;
	}

	CHECK(num_removed == joblets.size());
	CHECK(are_tags_kept);

	context.flush();
}

TEST_CASE("tree of one subtree returns its idle bit to an add", "[joblet_tree][unit]")
{
	using idle_tree_t = joblet_tree_t<4, idle_single_settings_t>;

	idle_tree_t tree(1);
	idle_tree_t::thread_context_t worker(tree);
	idle_tree_t::thread_context_t producer(tree);

	joblet_t joblet;

	// No worker is idle, so add returns an empty idle mask.
	CHECK(tree.add(producer, joblet, 0) == joblet_idle_mask_t(0));
	REQUIRE(tree.try_remove(worker) == &joblet);

	// After the worker announces idle and misses, add returns bit 0 for the single subtree.
	tree.announce_idle(worker);
	CHECK(tree.try_remove(worker) == nullptr);

	const joblet_idle_mask_t idle_mask = tree.add(producer, joblet, 1);
	CHECK(uint64_t(idle_mask) == 1);
	CHECK(tree.claim_idle_worker(idle_mask) == 0);

	CHECK(tree.try_remove(worker) == &joblet);

	worker.flush();
	producer.flush();
}

// Deterministic no-miss test for single_subtree, matching test_joblet_tree_park.cpp.
// With no concurrent call, try_remove must return a joblet whenever the tree is non-empty.
// Aliased contexts leave stale bits via deferred clears, so a miss on one priority must continue to lower priorities.
TEST_CASE("tree of one subtree misses no work when no other call runs", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_contexts = 5;
	static constexpr uint32_t k_capacity = single_tree_t::k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_steps = 200000;

	single_tree_t tree(1);

	std::vector<single_context_t> contexts(k_num_contexts);
	for (single_context_t& context : contexts)
		REQUIRE(context.initialize(tree));

	std::vector<joblet_t> joblets(k_capacity + k_capacity / 4);
	std::vector<joblet_t*> free_joblets;
	free_joblets.reserve(joblets.size());

	for (joblet_t& joblet : joblets)
		free_joblets.push_back(&joblet);

	std::mt19937 random(3);
	uint32_t num_in_tree = 0;
	uint32_t num_missed = 0;
	uint32_t first_missed_step = 0;

	bool is_filling = true;
	uint32_t target = 1;

	for (uint32_t step = 0; step < k_num_steps; ++step)
	{
		if (num_in_tree >= target)
			is_filling = false;
		else if (num_in_tree == 0)
		{
			is_filling = true;
			const uint32_t wave = random() % 8;
			target = wave == 0 ? uint32_t(joblets.size()) : (wave < 4 ? 1 + random() % 64 : 1 + random() % 2048);
		}

		single_context_t& context = contexts[random() % k_num_contexts];
		const bool do_add = is_filling ? (random() % 4) != 0 : (random() % 4) == 0;

		if (do_add && !free_joblets.empty())
		{
			joblet_t* joblet = free_joblets.back();
			free_joblets.pop_back();

			tree.add(context, *joblet, random() % single_tree_t::k_num_priorities);
			++num_in_tree;
			continue;
		}

		joblet_t* joblet = tree.try_remove(context);

		if (joblet != nullptr)
		{
			free_joblets.push_back(joblet);
			--num_in_tree;
		}
		else if (num_in_tree != 0)
		{
			if (num_missed == 0)
				first_missed_step = step;

			++num_missed;
		}
	}

	INFO("first miss at step " << first_missed_step);
	CHECK(num_missed == 0);

	for (single_context_t& context : contexts)
	{
		while (tree.try_remove(context) != nullptr)
			--num_in_tree;
	}

	CHECK(num_in_tree == 0);

	for (single_context_t& context : contexts)
		context.flush();

	CHECK(tree.get_stats().num_free_entries == k_capacity);
}

// Four threads race adds and removals past capacity on subtree 0 to exercise concurrent evictions and spills.
// Every joblet must return exactly once and all free entries must recover.
TEST_CASE("tree of one subtree hands every joblet back under concurrent adds and removals", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_threads = 4;
	static constexpr uint32_t k_capacity = small_single_tree_t::k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_joblets_per_thread = k_capacity * 8;
	static constexpr uint32_t k_num_joblets = k_num_threads * k_num_joblets_per_thread;

	small_single_tree_t tree(1);

	std::vector<small_single_context_t> contexts(k_num_threads);
	for (small_single_context_t& context : contexts)
		REQUIRE(context.initialize(tree));

	std::vector<joblet_t> joblets(k_num_joblets);
	std::vector<std::atomic<uint32_t>> num_seen(k_num_joblets);
	std::atomic<uint32_t> num_removed{0};
	std::atomic<uint32_t> num_ready{0};

	std::vector<std::thread> threads;
	for (uint32_t thread_index = 0; thread_index < k_num_threads; ++thread_index)
	{
		threads.emplace_back([&, thread_index]()
		{
			small_single_context_t& context = contexts[thread_index];

			num_ready.fetch_add(1);
			while (num_ready.load() != k_num_threads)
				std::this_thread::yield();

			const auto take = [&](joblet_t* joblet)
			{
				num_seen[size_t(joblet - joblets.data())].fetch_add(1, std::memory_order_relaxed);
				num_removed.fetch_add(1, std::memory_order_relaxed);
			};

			for (uint32_t joblet_index = 0; joblet_index < k_num_joblets_per_thread; ++joblet_index)
			{
				tree.add(context, joblets[thread_index * k_num_joblets_per_thread + joblet_index], joblet_index % small_single_tree_t::k_num_priorities);

				if ((joblet_index % 3) == 0)
				{
					if (joblet_t* joblet = tree.try_remove(context))
						take(joblet);
				}
			}

			while (num_removed.load(std::memory_order_relaxed) != k_num_joblets)
			{
				if (joblet_t* joblet = tree.try_remove(context))
					take(joblet);
				else
					std::this_thread::yield();
			}

			context.flush();
		});
	}

	for (std::thread& thread : threads)
		thread.join();

	bool is_each_seen_once = true;
	for (const std::atomic<uint32_t>& count : num_seen)
		is_each_seen_once &= count.load() == 1;

	CHECK(is_each_seen_once);
	CHECK(num_removed.load() == k_num_joblets);

	const auto stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == k_capacity);
}
