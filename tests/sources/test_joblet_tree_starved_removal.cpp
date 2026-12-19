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

// This file instantiates starved_tree_t locally, so it needs the full tree implementation.
#define JOBLET_EXTERN_TEMPLATE_IMPL
#include "test_utils.h"

#include <joblet/joblet_tree.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <random>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// Verify the k_starved_removal_period setting: periodic service of lower priorities, strict priority
// 0 ordering, rotation across waiting priorities, spill-list service, per-context opt-out, and
// concurrent safety. See [Starved Removal] in joblet_tree.impl.h.
//
// The settings derive from test_settings_t so every build variant exercises these tests.

namespace
{
	static constexpr uint32_t k_test_period = 8;

	struct starved_settings_t : test_settings_t
	{
		static constexpr uint32_t k_starved_removal_period = k_test_period;
	};

	using starved_tree_t = joblet_tree_t<4, starved_settings_t>;
	using starved_context_t = starved_tree_t::thread_context_t;
	using starved_stats_t = starved_tree_t::tree_stats_t;

	template<class context_type>
	inline constexpr bool k_has_starved_removal = requires(context_type& context)
	{
		context.set_starved_removal_period(1u);
	};

	// Default settings omit this member, and the setting adds no size to a release context. In debug
	// builds on a 128-byte cache line, extra debug fields place the starved context on a second line.
	static_assert(!k_has_starved_removal<thread_context_t>);
	static_assert(k_has_starved_removal<starved_context_t>);
#if !defined(JOBLET_HAS_ASSERT_CHECKS)
	static_assert(sizeof(starved_context_t) == sizeof(thread_context_t));
#endif

	constexpr uint32_t k_realtime = (uint32_t)joblet_priority_t::realtime;
	constexpr uint32_t k_high = (uint32_t)joblet_priority_t::high;
	constexpr uint32_t k_normal = (uint32_t)joblet_priority_t::normal;
	constexpr uint32_t k_low = (uint32_t)joblet_priority_t::low;

	// Store each joblet's priority so tests can add it back at the same priority.
	struct tagged_joblet_t : joblet_t
	{
		uint32_t priority = 0;
	};

	template<class tree_type, class context_type>
	void add_tagged(tree_type& tree, context_type& context, std::vector<tagged_joblet_t>& joblets, uint32_t priority)
	{
		for (tagged_joblet_t& joblet : joblets)
		{
			joblet.priority = priority;
			tree.add(context, joblet, priority);
		}
	}

	template<class tree_type, class context_type>
	void check_tree_is_empty(tree_type& tree, context_type& context)
	{
		context.flush();

		const typename tree_type::tree_stats_t stats = tree.get_stats();

		CHECK(stats.num_total_joblets == 0);
		CHECK(stats.num_spilled_joblets == 0);
		CHECK(stats.num_free_entries == stats.num_subtrees * tree_type::k_num_joblets_per_subtree);
	}

	// Run num_calls removals, re-adding joblets at stream_priority. Record the call index and priority
	// of every other joblet that returns.
	template<class tree_type, class context_type>
	void run_stream(tree_type& tree, context_type& context, uint32_t stream_priority, uint32_t num_calls,
		std::vector<uint32_t>& out_calls, std::vector<uint32_t>& out_priorities)
	{
		for (uint32_t call = 1; call <= num_calls; ++call)
		{
			joblet_t* joblet = tree.try_remove(context);

			REQUIRE(joblet != nullptr);

			tagged_joblet_t* tagged = static_cast<tagged_joblet_t*>(joblet);

			if (tagged->priority == stream_priority)
			{
				tree.add(context, *joblet, stream_priority);
			}
			else
			{
				out_calls.push_back(call);
				out_priorities.push_back(tagged->priority);
			}
		}
	}

	template<class tree_type, class context_type>
	uint32_t drain_and_count(tree_type& tree, context_type& context)
	{
		uint32_t num_removed = 0;

		while (tree.try_remove(context) != nullptr)
			++num_removed;

		return num_removed;
	}
}

TEST_CASE("starved removal serves a waiting priority once a period", "[joblet_tree][unit]")
{
	// Run a continuous high-priority stream with four low-priority joblets behind it. Strict order would
	// never serve the low joblets; starved removal serves one at the end of each period.
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_low = 4;

	starved_tree_t tree(1);

	starved_context_t context(tree);

	REQUIRE(context.is_valid());
	CHECK(context.get_starved_removal_period() == k_test_period);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> low_joblets(k_num_low);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, context, low_joblets, k_low);

	std::vector<uint32_t> calls;
	std::vector<uint32_t> priorities;

	run_stream(tree, context, k_high, 10 * k_test_period, calls, priorities);

	REQUIRE(calls.size() == k_num_low);

	for (uint32_t index = 0; index < k_num_low; ++index)
	{
		CHECK(calls[index] == (index + 1) * k_test_period);
		CHECK(priorities[index] == k_low);
	}

	CHECK(drain_and_count(tree, context) == k_num_stream);
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal serves every waiting joblet in turn", "[joblet_tree][unit]")
{
	// Re-add both the high stream and the low joblets so all low joblets wait continuously. Starved
	// removal uses its own cursor so each lap serves every low joblet instead of repeating one lane.
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_low = 16;
	static constexpr uint32_t k_period = 16;
	static constexpr uint32_t k_num_laps = 8;

	starved_tree_t tree(1);

	starved_context_t context(tree);

	context.set_starved_removal_period(k_period);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> low_joblets(k_num_low);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, context, low_joblets, k_low);

	std::vector<uint32_t> num_served(k_num_low, 0);
	uint32_t num_low = 0;

	for (uint32_t call = 1; call <= k_num_laps * k_num_low * k_period; ++call)
	{
		joblet_t* joblet = tree.try_remove(context);

		REQUIRE(joblet != nullptr);

		tagged_joblet_t* tagged = static_cast<tagged_joblet_t*>(joblet);

		if (tagged->priority == k_low)
		{
			CHECK(call % k_period == 0);
			++num_served[size_t(tagged - low_joblets.data())];
			++num_low;
		}

		tree.add(context, *joblet, tagged->priority);
	}

	CHECK(num_low == k_num_laps * k_num_low);

	// Every low joblet must run. With k_free_entry_release_cache enabled, a re-added low joblet reuses
	// its previous slot so each lap serves it once. Without the cache, a re-add may land behind the
	// cursor and run twice in one lap.
	for (uint32_t index = 0; index < k_num_low; ++index)
	{
		CHECK(num_served[index] >= 1);

		if constexpr (test_settings_t::k_free_entry_release_cache)
			CHECK(num_served[index] == k_num_laps);
	}

	CHECK(drain_and_count(tree, context) == k_num_stream + k_num_low);
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal never passes over priority 0", "[joblet_tree][unit]")
{
	// A period of 1 triggers starved removal on every call. Priority 0 (realtime) always runs first; once
	// realtime is empty, starved calls serve low before high.
	static constexpr uint32_t k_num_realtime = 20;
	static constexpr uint32_t k_num_high = 10;
	static constexpr uint32_t k_num_low = 5;

	starved_tree_t tree(1);

	starved_context_t context(tree);

	context.set_starved_removal_period(1);

	std::vector<tagged_joblet_t> realtime_joblets(k_num_realtime);
	std::vector<tagged_joblet_t> high_joblets(k_num_high);
	std::vector<tagged_joblet_t> low_joblets(k_num_low);

	// Add lower priorities first so add order cannot match priority order.
	add_tagged(tree, context, low_joblets, k_low);
	add_tagged(tree, context, high_joblets, k_high);
	add_tagged(tree, context, realtime_joblets, k_realtime);

	std::vector<uint32_t> priorities;

	while (joblet_t* joblet = tree.try_remove(context))
		priorities.push_back(static_cast<tagged_joblet_t*>(joblet)->priority);

	REQUIRE(priorities.size() == k_num_realtime + k_num_high + k_num_low);

	for (uint32_t index = 0; index < priorities.size(); ++index)
	{
		const uint32_t expected_priority = index < k_num_realtime ? k_realtime
			: index < k_num_realtime + k_num_low ? k_low
			: k_high;

		CHECK(priorities[index] == expected_priority);
	}

	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal rotates between the waiting priorities", "[joblet_tree][unit]")
{
	// With both normal and low work behind a high stream, starved calls rotate between normal and low.
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_waiting = 4;
	static constexpr uint32_t k_period = 2;

	starved_tree_t tree(1);

	starved_context_t context(tree);

	context.set_starved_removal_period(k_period);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> normal_joblets(k_num_waiting);
	std::vector<tagged_joblet_t> low_joblets(k_num_waiting);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, context, normal_joblets, k_normal);
	add_tagged(tree, context, low_joblets, k_low);

	std::vector<uint32_t> calls;
	std::vector<uint32_t> priorities;

	run_stream(tree, context, k_high, 4 * k_num_waiting * k_period, calls, priorities);

	REQUIRE(calls.size() == 2 * k_num_waiting);

	for (uint32_t index = 0; index < calls.size(); ++index)
	{
		CHECK(calls[index] == (index + 1) * k_period);
		CHECK(priorities[index] == ((index % 2) == 0 ? k_normal : k_low));
	}

	CHECK(drain_and_count(tree, context) == k_num_stream);
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal takes spilled joblets of the served priority oldest first", "[joblet_tree][unit]")
{
	// Fill one subtree with high work so all low joblets spill. With period 1, starved removal drains
	// the served priority's spill lists first and returns the low joblets in add order.
	static constexpr uint32_t k_num_spilled = 16;

	starved_tree_t tree(1);

	starved_context_t context(tree);

	context.set_starved_removal_period(1);

	std::vector<tagged_joblet_t> high_joblets(k_num_joblets_per_subtree);
	std::vector<tagged_joblet_t> low_joblets(k_num_spilled);

	add_tagged(tree, context, high_joblets, k_high);
	add_tagged(tree, context, low_joblets, k_low);

	REQUIRE(tree.get_stats().num_spilled_joblets == k_num_spilled);

	for (uint32_t index = 0; index < k_num_spilled; ++index)
		CHECK(tree.try_remove(context) == &low_joblets[index]);

	CHECK(tree.get_stats().num_spilled_joblets == 0);
	CHECK(drain_and_count(tree, context) == k_num_joblets_per_subtree);
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal takes waiting work from another subtree", "[joblet_tree][unit]")
{
	// Place low work in subtree 1 while context 0 drains subtree 0. Starved removal scans the root like
	// a steal, so it reaches subtree 1.
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_low = 4;

	starved_tree_t tree(2);

	starved_context_t context(tree, 0);
	starved_context_t other_context(tree, 1);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> low_joblets(k_num_low);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, other_context, low_joblets, k_low);

	std::vector<uint32_t> calls;
	std::vector<uint32_t> priorities;

	run_stream(tree, context, k_high, 10 * k_test_period, calls, priorities);

	REQUIRE(calls.size() == k_num_low);

	for (uint32_t index = 0; index < k_num_low; ++index)
		CHECK(calls[index] == (index + 1) * k_test_period);

	CHECK(drain_and_count(tree, context) == k_num_stream);

	other_context.flush();
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal keeps the order strict for a context with a period of 0", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_low = 4;

	starved_tree_t tree(1);

	starved_context_t context(tree);

	context.set_starved_removal_period(0);

	// The period belongs to the context rather than the binding, so re-initializing keeps it at 0.
	REQUIRE(context.initialize(tree));
	CHECK(context.get_starved_removal_period() == 0);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> low_joblets(k_num_low);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, context, low_joblets, k_low);

	std::vector<uint32_t> calls;
	std::vector<uint32_t> priorities;

	run_stream(tree, context, k_high, 100 * k_test_period, calls, priorities);

	CHECK(calls.empty());

	// Restore a non-zero period and re-initialize the context to verify that starved removal resumes
	// and resets its counter.
	context.set_starved_removal_period(4);
	REQUIRE(context.initialize(tree));
	CHECK(context.get_starved_removal_period() == 4);

	run_stream(tree, context, k_high, 4 * k_num_low, calls, priorities);

	REQUIRE(calls.size() == k_num_low);

	for (uint32_t index = 0; index < k_num_low; ++index)
		CHECK(calls[index] == (index + 1) * 4);

	CHECK(drain_and_count(tree, context) == k_num_stream);
	check_tree_is_empty(tree, context);
}

namespace
{
	// Verify rotation between two waiting priorities behind a priority-1 stream for non-default
	// priority counts.
	template<uint32_t num_priorities>
	void check_rotation_at_count()
	{
		static_assert(num_priorities >= 3);

		using count_tree_t = joblet_tree_t<num_priorities, starved_settings_t>;
		using count_context_t = typename count_tree_t::thread_context_t;

		static constexpr uint32_t k_num_stream = 64;
		static constexpr uint32_t k_num_waiting = 3;
		static constexpr uint32_t k_middle = (num_priorities + 1) / 2;
		static constexpr uint32_t k_least = num_priorities - 1;

		count_tree_t tree(1);

		count_context_t context(tree);

		std::vector<tagged_joblet_t> stream(k_num_stream);
		std::vector<tagged_joblet_t> middle_joblets(k_num_waiting);
		std::vector<tagged_joblet_t> least_joblets(k_num_waiting);

		// At 3 priorities, k_middle equals k_least so only one priority waits.
		const uint32_t num_waiting_priorities = k_middle == k_least ? 1 : 2;

		add_tagged(tree, context, stream, 1);
		if (num_waiting_priorities == 2)
			add_tagged(tree, context, middle_joblets, k_middle);
		add_tagged(tree, context, least_joblets, k_least);

		std::vector<uint32_t> calls;
		std::vector<uint32_t> priorities;

		run_stream(tree, context, 1, 4 * k_num_waiting * k_test_period, calls, priorities);

		REQUIRE(calls.size() == num_waiting_priorities * k_num_waiting);

		for (uint32_t index = 0; index < calls.size(); ++index)
		{
			CHECK(calls[index] == (index + 1) * k_test_period);

			if (num_waiting_priorities == 2)
				CHECK(priorities[index] == ((index % 2) == 0 ? k_middle : k_least));
		}

		CHECK(drain_and_count(tree, context) == k_num_stream);
		check_tree_is_empty(tree, context);
	}
}

TEST_CASE("starved removal rotates at other counts of priorities", "[joblet_tree][unit]")
{
	check_rotation_at_count<3>();
	check_rotation_at_count<5>();
	check_rotation_at_count<8>();
	check_rotation_at_count<joblet_impl::k_max_priorities>();
}

TEST_CASE("starved removal loses no joblet against concurrent removals", "[joblet_tree][unit]")
{
	// Workers remove and re-add joblets at random priorities while the tree overflows. Starved calls
	// race ordinary removals, steals, and spill handoffs.
	static constexpr uint32_t k_num_workers = 3;
	static constexpr uint32_t k_num_joblets = k_num_workers * k_num_joblets_per_subtree + 2000;
	static constexpr uint32_t k_num_rounds = 16;

	struct counted_joblet_t : joblet_t
	{
		std::atomic<uint32_t> num_runs{ 0 };
	};

	starved_tree_t tree(k_num_workers);

	std::vector<starved_context_t> contexts(k_num_workers);

	for (uint32_t worker_index = 0; worker_index < k_num_workers; ++worker_index)
	{
		REQUIRE(contexts[worker_index].initialize(tree, worker_index));

		// Keep worker 0 at period 0 so strict and starved removals run concurrently.
		contexts[worker_index].set_starved_removal_period(worker_index == 0 ? 0 : worker_index + 1);
	}

	std::vector<counted_joblet_t> joblets(k_num_joblets);

	{
		std::mt19937 generator(4321);

		for (uint32_t joblet_index = 0; joblet_index < k_num_joblets; ++joblet_index)
		{
			const uint32_t priority = generator() % k_num_priorities;
			tree.add(contexts[joblet_index % k_num_workers], joblets[joblet_index], priority);
		}
	}

	REQUIRE(tree.get_stats().num_spilled_joblets > 0);

	std::atomic<uint32_t> num_completed{ 0 };
	std::atomic<uint32_t> num_unknown{ 0 };
	std::atomic<uint32_t> num_ready{ 0 };

	std::vector<std::thread> workers;

	for (uint32_t worker_index = 0; worker_index < k_num_workers; ++worker_index)
	{
		workers.emplace_back([&, worker_index]
			{
				starved_context_t& context = contexts[worker_index];
				std::mt19937 generator(worker_index + 1);

				// Synchronize worker startup so threads contend instead of one worker draining alone.
				num_ready.fetch_add(1, std::memory_order_acq_rel);
				while (num_ready.load(std::memory_order_acquire) != k_num_workers)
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
						tree.add(context, counted, generator() % k_num_priorities);
					else
						num_completed.fetch_add(1, std::memory_order_relaxed);
				}

				context.flush();
			});
	}

	for (std::thread& worker : workers)
		worker.join();

	CHECK(num_unknown.load() == 0);
	CHECK(num_completed.load() == k_num_joblets);

	uint32_t num_wrong_runs = 0;

	for (const counted_joblet_t& joblet : joblets)
		num_wrong_runs += joblet.num_runs.load(std::memory_order_relaxed) != k_num_rounds ? 1 : 0;

	CHECK(num_wrong_runs == 0);

	const starved_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_workers * k_num_joblets_per_subtree);
}

TEST_CASE("starved removal under a priority mask serves only the priorities of the mask", "[joblet_tree][unit]")
{
	// Use a mask with high and low only. Starved calls serve low from subtree 1 and skip normal;
	// realtime sits outside the mask, so it does not block starved turns.
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_waiting = 4;
	static constexpr uint32_t k_mask = (1U << k_high) | (1U << k_low);

	starved_tree_t tree(2);

	starved_context_t context(tree, 0);
	starved_context_t other_context(tree, 1);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> normal_joblets(k_num_waiting);
	std::vector<tagged_joblet_t> low_joblets(k_num_waiting);
	std::vector<tagged_joblet_t> realtime_joblets(k_num_waiting);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, context, normal_joblets, k_normal);
	add_tagged(tree, other_context, low_joblets, k_low);
	add_tagged(tree, other_context, realtime_joblets, k_realtime);

	std::vector<uint32_t> calls;
	std::vector<uint32_t> priorities;

	for (uint32_t call = 1; call <= 10 * k_test_period; ++call)
	{
		joblet_t* joblet = tree.try_remove(context, k_mask);

		REQUIRE(joblet != nullptr);

		tagged_joblet_t* tagged = static_cast<tagged_joblet_t*>(joblet);

		if (tagged->priority == k_high)
		{
			tree.add(context, *joblet, k_high);
		}
		else
		{
			calls.push_back(call);
			priorities.push_back(tagged->priority);
		}
	}

	REQUIRE(calls.size() == k_num_waiting);

	for (uint32_t index = 0; index < k_num_waiting; ++index)
	{
		CHECK(calls[index] == (index + 1) * k_test_period);
		CHECK(priorities[index] == k_low);
	}

	// Drain the remaining high stream, then the unmasked realtime and normal joblets.
	uint32_t num_high = 0;
	while (tree.try_remove(context, 1U << k_high) != nullptr)
		++num_high;

	CHECK(num_high == k_num_stream);
	CHECK(drain_and_count(tree, context) == 2 * k_num_waiting);

	other_context.flush();
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal under a priority mask keeps the order strict for a context with a period of 0", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_low = 4;
	static constexpr uint32_t k_mask = (1U << k_high) | (1U << k_low);

	starved_tree_t tree(1);

	starved_context_t context(tree);

	context.set_starved_removal_period(0);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> low_joblets(k_num_low);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, context, low_joblets, k_low);

	for (uint32_t call = 1; call <= 100 * k_test_period; ++call)
	{
		joblet_t* joblet = tree.try_remove(context, k_mask);

		REQUIRE(joblet != nullptr);
		REQUIRE(static_cast<tagged_joblet_t*>(joblet)->priority == k_high);

		tree.add(context, *joblet, k_high);
	}

	CHECK(drain_and_count(tree, context) == k_num_stream + k_num_low);
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal under a priority mask takes spilled joblets of the served priority oldest first", "[joblet_tree][unit]")
{
	// Verify that masked starved removal drains spilled joblets of the served priority oldest first.
	static constexpr uint32_t k_num_spilled = 16;
	static constexpr uint32_t k_mask = (1U << k_high) | (1U << k_low);

	starved_tree_t tree(1);

	starved_context_t context(tree);

	context.set_starved_removal_period(1);

	std::vector<tagged_joblet_t> high_joblets(k_num_joblets_per_subtree);
	std::vector<tagged_joblet_t> low_joblets(k_num_spilled);

	add_tagged(tree, context, high_joblets, k_high);
	add_tagged(tree, context, low_joblets, k_low);

	REQUIRE(tree.get_stats().num_spilled_joblets == k_num_spilled);

	for (uint32_t index = 0; index < k_num_spilled; ++index)
		CHECK(tree.try_remove(context, k_mask) == &low_joblets[index]);

	CHECK(tree.get_stats().num_spilled_joblets == 0);
	CHECK(drain_and_count(tree, context) == k_num_joblets_per_subtree);
	check_tree_is_empty(tree, context);
}

TEST_CASE("starved removal under a steal mask serves only the subtrees of the mask", "[joblet_tree][unit]")
{
	// Restrict stealing to subtree 2 with k_steal_mask. Starved calls take low work from subtree 2 and
	// never from subtree 1, then fall back to the high stream.
	static constexpr uint32_t k_num_stream = 64;
	static constexpr uint32_t k_num_waiting = 4;
	static constexpr uint64_t k_steal_mask = 1ULL << 2;

	starved_tree_t tree(3);

	starved_context_t context(tree, 0);
	starved_context_t outside_context(tree, 1);
	starved_context_t inside_context(tree, 2);

	std::vector<tagged_joblet_t> stream(k_num_stream);
	std::vector<tagged_joblet_t> outside_joblets(k_num_waiting);
	std::vector<tagged_joblet_t> inside_joblets(k_num_waiting);

	add_tagged(tree, context, stream, k_high);
	add_tagged(tree, outside_context, outside_joblets, k_low);
	add_tagged(tree, inside_context, inside_joblets, k_low);

	std::vector<uint32_t> calls;

	for (uint32_t call = 1; call <= 10 * k_test_period; ++call)
	{
		joblet_t* joblet = tree.try_remove(context, starved_tree_t::k_all_priorities_mask, k_steal_mask);

		REQUIRE(joblet != nullptr);

		tagged_joblet_t* tagged = static_cast<tagged_joblet_t*>(joblet);

		if (tagged->priority == k_high)
		{
			tree.add(context, *joblet, k_high);
		}
		else
		{
			calls.push_back(call);

			const bool is_inside = tagged >= inside_joblets.data() && tagged < inside_joblets.data() + k_num_waiting;
			CHECK(is_inside);
		}
	}

	REQUIRE(calls.size() == k_num_waiting);

	for (uint32_t index = 0; index < k_num_waiting; ++index)
		CHECK(calls[index] == (index + 1) * k_test_period);

	// Drain the remaining high stream and the low joblets in subtree 1.
	CHECK(drain_and_count(tree, context) == k_num_stream + k_num_waiting);

	outside_context.flush();
	inside_context.flush();
	check_tree_is_empty(tree, context);
}
