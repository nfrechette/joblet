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

// This file instantiates tagged_tree_t locally, so it needs the full tree implementation.
#define JOBLET_EXTERN_TEMPLATE_IMPL
#include "test_utils.h"

#include <joblet/joblet_tree.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// Verify that k_joblet_tags preserves each joblet's tag from add to try_remove across every path:
// resident entries, spill lists, evictions, spill-list boosts, and bulk steals. See [Joblet Tags]
// in joblet_tree.impl.h.
//
// The settings derive from test_settings_t so every build variant exercises these tests.

namespace
{
	struct tagged_settings_t : test_settings_t
	{
		static constexpr bool k_joblet_tags = true;
	};

	using tagged_tree_t = joblet_tree_t<4, tagged_settings_t>;
	using tagged_context_t = tagged_tree_t::thread_context_t;
	using tagged_boost_context_t = tagged_tree_t::boost_context_t;
	using tagged_stats_t = tagged_tree_t::tree_stats_t;

	// Default trees use joblet_t references and pointers; tagged trees use joblet_ptr_t.
	static_assert(std::is_same_v<tree_t::joblet_arg_t, joblet_t&>);
	static_assert(std::is_same_v<tree_t::joblet_handle_t, joblet_t*>);
	static_assert(std::is_same_v<tagged_tree_t::joblet_arg_t, joblet_ptr_t>);
	static_assert(std::is_same_v<tagged_tree_t::joblet_handle_t, joblet_ptr_t>);
	static_assert(std::is_same_v<decltype(std::declval<tagged_tree_t&>().try_remove(std::declval<tagged_context_t&>())), joblet_ptr_t>);
	static_assert(!std::is_same_v<tagged_context_t, thread_context_t>);

	// Require explicit tag construction and extraction so raw pointers and tagged pointers never
	// convert implicitly.
	static_assert(!std::is_convertible_v<joblet_t&, joblet_ptr_t>);
	static_assert(!std::is_convertible_v<joblet_t*, joblet_ptr_t>);
	static_assert(!std::is_convertible_v<joblet_ptr_t, joblet_t*>);

	// joblet_ptr_t must fit in one pointer-sized register to preserve tail calls in the descent.
	static_assert(sizeof(joblet_ptr_t) == sizeof(joblet_t*));

	constexpr uint32_t k_realtime = (uint32_t)joblet_priority_t::realtime;
	constexpr uint32_t k_normal = (uint32_t)joblet_priority_t::normal;
	constexpr uint32_t k_low = (uint32_t)joblet_priority_t::low;

	// Derive each joblet's expected tag from its array index.
	inline uint32_t tag_for(size_t index)
	{
		return uint32_t(index % (k_joblet_max_tag + 1));
	}

	struct tag_drain_result_t
	{
		uint32_t num_removed = 0;
		uint32_t num_removed_twice = 0;
		uint32_t num_unknown = 0;
		uint32_t num_wrong_tags = 0;
	};

	inline void record_removal(joblet_ptr_t joblet, const std::vector<joblet_t>& joblets, std::vector<bool>& removed, tag_drain_result_t& result)
	{
		++result.num_removed;

		const std::ptrdiff_t index = get_joblet(joblet) - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
		{
			++result.num_unknown;
			return;
		}

		if (removed[index])
			++result.num_removed_twice;

		removed[index] = true;

		if (get_joblet_tag(joblet) != tag_for(size_t(index)))
			++result.num_wrong_tags;
	}

	inline tag_drain_result_t drain(tagged_tree_t& tree, tagged_context_t& context, const std::vector<joblet_t>& joblets)
	{
		tag_drain_result_t result;
		std::vector<bool> removed(joblets.size());

		while (joblet_ptr_t joblet = tree.try_remove(context))
			record_removal(joblet, joblets, removed, result);

		return result;
	}
}

TEST_CASE("joblet_ptr_t holds a joblet and a tag", "[joblet_tree][unit]")
{
	joblet_t joblet;

	for (uint32_t tag = 0; tag <= k_joblet_max_tag; ++tag)
	{
		const joblet_ptr_t tagged = make_joblet_ptr(joblet, tag);

		CHECK(get_joblet(tagged) == &joblet);
		CHECK(get_joblet_tag(tagged) == tag);
		CHECK(bool(tagged));
		CHECK(tagged != nullptr);
	}

	const joblet_ptr_t null_joblet = nullptr;

	CHECK(!null_joblet);
	CHECK(get_joblet(null_joblet) == nullptr);
	CHECK(get_joblet_tag(null_joblet) == 0);
	CHECK(make_joblet_ptr(joblet, 3) == make_joblet_ptr(joblet, 3));
	CHECK(make_joblet_ptr(joblet, 3) != make_joblet_ptr(joblet, 4));
}

TEST_CASE("tree with tags returns each joblet with its tag", "[joblet_tree][unit]")
{
	tagged_tree_t tree(1);
	tagged_context_t context(tree);

	std::vector<joblet_t> joblets(k_num_test_joblets);

	// Add across all priorities so removal exercises every level of the priority walk.
	for (size_t index = 0; index < joblets.size(); ++index)
		tree.add(context, make_joblet_ptr(joblets[index], tag_for(index)), uint32_t(index % k_num_priorities));

	const tag_drain_result_t result = drain(tree, context, joblets);

	CHECK(result.num_removed == k_num_test_joblets);
	CHECK(result.num_removed_twice == 0);
	CHECK(result.num_unknown == 0);
	CHECK(result.num_wrong_tags == 0);

	const tagged_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
}

TEST_CASE("tree with tags returns each joblet with its tag from a masked removal", "[joblet_tree][unit]")
{
	tagged_tree_t tree(2);
	tagged_context_t context(tree, 0);
	tagged_context_t other_context(tree, 1);

	std::vector<joblet_t> joblets(k_num_test_joblets);

	// Split joblets across two subtrees so masked removal exercises cross-subtree steals.
	for (size_t index = 0; index < joblets.size(); ++index)
	{
		tagged_context_t& adder = (index % 2) == 0 ? context : other_context;
		tree.add(adder, make_joblet_ptr(joblets[index], tag_for(index)), uint32_t(index % k_num_priorities));
	}

	tag_drain_result_t result;
	std::vector<bool> removed(joblets.size());

	while (joblet_ptr_t joblet = tree.try_remove(context, tagged_tree_t::k_all_priorities_mask))
		record_removal(joblet, joblets, removed, result);

	CHECK(result.num_removed == k_num_test_joblets);
	CHECK(result.num_removed_twice == 0);
	CHECK(result.num_unknown == 0);
	CHECK(result.num_wrong_tags == 0);
}

TEST_CASE("tree with tags returns each joblet of a batch with its tag", "[joblet_tree][unit]")
{
	static constexpr uint32_t k_batch_size = 100;

	tagged_tree_t tree(1);
	tagged_context_t context(tree);

	std::vector<joblet_t> joblets(k_num_test_joblets);
	std::vector<joblet_ptr_t> batch;

	// Use a batch size larger than one leaf so batch add spans multiple leaves.
	for (size_t start = 0; start < joblets.size(); start += k_batch_size)
	{
		batch.clear();

		for (size_t index = start; index < start + k_batch_size && index < joblets.size(); ++index)
			batch.push_back(make_joblet_ptr(joblets[index], tag_for(index)));

		tree.add(context, batch.data(), uint32_t(batch.size()), uint32_t((start / k_batch_size) % k_num_priorities));
	}

	const tag_drain_result_t result = drain(tree, context, joblets);

	CHECK(result.num_removed == k_num_test_joblets);
	CHECK(result.num_removed_twice == 0);
	CHECK(result.num_unknown == 0);
	CHECK(result.num_wrong_tags == 0);
}

TEST_CASE("tree with tags keeps the tags of spilled and evicted joblets", "[joblet_tree][unit]")
{
	// Fill the subtree with low joblets and spill extra low joblets behind them. Normal adds then evict
	// low joblets onto the spill list, moving each tag into the joblet state word; draining moves tags
	// back into entries and off the spill lists.
	static constexpr uint32_t k_num_spilled_low_joblets = 300;
	static constexpr uint32_t k_num_low_joblets = k_num_joblets_per_subtree + k_num_spilled_low_joblets;
	static constexpr uint32_t k_num_normal_joblets = 50;

	tagged_tree_t tree(1);
	tagged_context_t context(tree);

	std::vector<joblet_t> joblets(k_num_low_joblets + k_num_normal_joblets);

	for (size_t index = 0; index < k_num_low_joblets; ++index)
		tree.add(context, make_joblet_ptr(joblets[index], tag_for(index)), k_low);

	for (size_t index = k_num_low_joblets; index < joblets.size(); ++index)
		tree.add(context, make_joblet_ptr(joblets[index], tag_for(index)), k_normal);

	tagged_stats_t stats = tree.get_stats();

	REQUIRE(stats.num_spilled_joblets == k_num_spilled_low_joblets + k_num_normal_joblets);
	REQUIRE(stats.num_total_joblets == joblets.size());

	const tag_drain_result_t result = drain(tree, context, joblets);

	CHECK(result.num_removed == joblets.size());
	CHECK(result.num_removed_twice == 0);
	CHECK(result.num_unknown == 0);
	CHECK(result.num_wrong_tags == 0);

	context.flush();
	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_joblets_per_subtree);
}

TEST_CASE("tree with tags keeps the tags of spilled joblets that a boost moves", "[joblet_tree][unit]")
{
	// Boost relinks spilled joblets between drain lists and must preserve each joblet's tag in the link
	// word.
	static constexpr uint32_t k_num_spilled_low_joblets = 200;
	static constexpr uint32_t k_num_low_joblets = k_num_joblets_per_subtree + k_num_spilled_low_joblets;

	tagged_tree_t tree(1);
	tagged_context_t context(tree);
	tagged_boost_context_t boost_context(tree);

	std::vector<joblet_t> joblets(k_num_low_joblets + 1);

	for (size_t index = 0; index < k_num_low_joblets; ++index)
		tree.add(context, make_joblet_ptr(joblets[index], tag_for(index)), k_low);

	// Add one realtime joblet so the low joblets sit below the highest priority and qualify for boost.
	tree.add(context, make_joblet_ptr(joblets[k_num_low_joblets], tag_for(k_num_low_joblets)), k_realtime);

	// Set the budget above subtree capacity so boost_n moves both resident entries and a prefix of the
	// spill list.
	static constexpr uint32_t k_budget = k_num_joblets_per_subtree + 100;
	CHECK(tree.boost_n(boost_context, k_budget) > k_num_joblets_per_subtree);

	const tag_drain_result_t result = drain(tree, context, joblets);

	CHECK(result.num_removed == joblets.size());
	CHECK(result.num_removed_twice == 0);
	CHECK(result.num_unknown == 0);
	CHECK(result.num_wrong_tags == 0);
}

TEST_CASE("tree with tags keeps the tags of joblets that a bulk steal moves", "[joblet_tree][unit]")
{
	// Bulk steal copies entry words with their tags into the thief's subtree. Multiple thieves and a
	// start barrier create the reservation contention required to arm bulk steal.
	static constexpr uint32_t k_num_thieves = 3;
	static constexpr uint32_t k_num_joblets = 64 * tagged_tree_t::k_num_joblets_per_leaf_node;

	tagged_tree_t tree(k_num_thieves + 1);
	tagged_context_t producer_context(tree, 0);

	std::vector<joblet_t> joblets(k_num_joblets);

	for (size_t index = 0; index < joblets.size(); ++index)
		tree.add(producer_context, make_joblet_ptr(joblets[index], tag_for(index)), k_normal);

	std::vector<tagged_context_t> thief_contexts(k_num_thieves);
	for (uint32_t thief_index = 0; thief_index < k_num_thieves; ++thief_index)
		REQUIRE(thief_contexts[thief_index].initialize(tree, thief_index + 1));

	std::vector<std::atomic<uint32_t>> num_times_removed(joblets.size());
	for (std::atomic<uint32_t>& count : num_times_removed)
		count.store(0, std::memory_order_relaxed);

	std::atomic<uint32_t> num_removed{0};
	std::atomic<uint32_t> num_unknown{0};
	std::atomic<uint32_t> num_wrong_tags{0};
	std::atomic<uint32_t> num_ready{0};

	std::vector<std::thread> thieves;

	for (tagged_context_t& context : thief_contexts)
	{
		thieves.emplace_back([&]()
			{
				num_ready.fetch_add(1, std::memory_order_release);

				while (num_ready.load(std::memory_order_acquire) != k_num_thieves)
					std::this_thread::yield();

				while (num_removed.load(std::memory_order_acquire) != k_num_joblets)
				{
					const joblet_ptr_t joblet = tree.try_remove(context);

					if (!joblet)
						continue;	// try_remove is best effort, so retry on null.

					const std::ptrdiff_t index = get_joblet(joblet) - joblets.data();

					if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
					{
						num_unknown.fetch_add(1, std::memory_order_relaxed);
					}
					else
					{
						num_times_removed[index].fetch_add(1, std::memory_order_relaxed);

						if (get_joblet_tag(joblet) != tag_for(size_t(index)))
							num_wrong_tags.fetch_add(1, std::memory_order_relaxed);
					}

					num_removed.fetch_add(1, std::memory_order_release);
				}
			});
	}

	for (std::thread& thief : thieves)
		thief.join();

	uint32_t num_removed_twice = 0;
	for (const std::atomic<uint32_t>& count : num_times_removed)
	{
		if (count.load(std::memory_order_relaxed) > 1)
			++num_removed_twice;
	}

	CHECK(num_removed.load() == k_num_joblets);
	CHECK(num_unknown.load() == 0);
	CHECK(num_wrong_tags.load() == 0);
	CHECK(num_removed_twice == 0);
}
