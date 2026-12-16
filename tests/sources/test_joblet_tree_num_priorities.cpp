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

// This file instantiates priority counts other than 4, so it requires the full tree implementation.
#define JOBLET_EXTERN_TEMPLATE_IMPL
#include "test_utils.h"

#include <joblet/joblet_tree.h>

#include <cstdint>
#include <type_traits>
#include <vector>

using namespace joblet;

// Verifies joblet_tree_t across priority counts other than the default 4 in test_utils.h.
// Counts 1 and 2 disable boost_n, count 3 is the minimum with boost_n, and 5, 8, and max exceed joblet_priority_t.
// Each case uses test_settings_t so every build variant exercises all priority counts.

namespace
{
	template<uint32_t num_priorities>
	using count_t = std::integral_constant<uint32_t, num_priorities>;

	// Read the priority upper bound from joblet_tree_t because k_max_priorities does not depend on the count.
	using max_count_t = count_t<joblet_tree_t<1>::k_max_priorities>;

	// Subtree capacity does not depend on the priority count, so all template cases share this constant.
	static constexpr uint32_t k_num_joblets_per_subtree = joblet_tree_t<1>::k_num_joblets_per_subtree;

	// Evaluates to true when boost_n is enabled for num_priorities without a hard compile error.
	template<uint32_t num_priorities>
	inline constexpr bool k_has_boost = requires(joblet_tree_t<num_priorities, joblet_test::test_settings_t>& tree, typename joblet_tree_t<num_priorities, joblet_test::test_settings_t>::boost_context_t& context)
	{
		tree.boost_n(context, 1u);
	};

	// Trees with 1 or 2 priorities have no boostable priority level, so boost_n is constrained out.
	static_assert(!k_has_boost<1>);
	static_assert(!k_has_boost<2>);
	static_assert(k_has_boost<3>);
	static_assert(k_has_boost<joblet_tree_t<1>::k_max_priorities>);

	// Computes a joblet's priority from its array index because the test adds one contiguous block per priority.
	static inline uint32_t priority_of_block(const std::vector<joblet_t>& joblets, const joblet_t* joblet, uint32_t block_size)
	{
		return uint32_t(joblet - joblets.data()) / block_size;
	}

	// Drains a single-subtree tree on one thread, where nullptr guarantees the tree is empty.
	// Tracks total removals, checks for duplicates, and counts priority inversions.
	template<typename tree_type>
	static void drain_by_block(tree_type& tree, typename tree_type::thread_context_t& context,
		const std::vector<joblet_t>& joblets, uint32_t block_size,
		std::vector<uint8_t>& seen, uint32_t& out_num_removed, uint32_t& out_num_out_of_order)
	{
		uint32_t least_important_so_far = 0;

		while (joblet_t* joblet = tree.try_remove(context))
		{
			const std::ptrdiff_t index = joblet - joblets.data();
			REQUIRE(index >= 0);
			REQUIRE(index < (std::ptrdiff_t)joblets.size());

			CHECK(seen[size_t(index)] == 0);
			seen[size_t(index)] = 1;

			const uint32_t priority = priority_of_block(joblets, joblet, block_size);

			if (priority < least_important_so_far)
				++out_num_out_of_order;

			if (priority > least_important_so_far)
				least_important_so_far = priority;

			++out_num_removed;
		}
	}

	// Conservation identity for flushed stats: free entries plus resident entries equal total capacity.
	template<typename tree_type>
	static uint32_t num_accounted_entries(const typename tree_type::tree_stats_t& stats)
	{
		return stats.num_free_entries + stats.num_total_joblets - stats.num_spilled_joblets;
	}
}

TEMPLATE_TEST_CASE("tree with any number of priorities removes in strict priority order", "[joblet_tree][unit]",
	count_t<1>, count_t<2>, count_t<3>, count_t<5>, count_t<8>, max_count_t)
{
	using tree_type = joblet_tree_t<TestType::value, joblet_test::test_settings_t>;
	static constexpr uint32_t k_num_priorities = TestType::value;

	static_assert(tree_type::k_num_priorities == k_num_priorities, "the tree reports the count it was made with");

	static constexpr uint32_t k_num_joblets_per_priority = 100;

	tree_type tree(1);

	typename tree_type::thread_context_t context(tree);
	REQUIRE(context.is_valid());

	std::vector<joblet_t> joblets(k_num_joblets_per_priority * k_num_priorities);

	// Add lowest priority first so FIFO or locality order would violate strict priority order.
	for (uint32_t priority = k_num_priorities; priority-- > 0; )
	{
		for (uint32_t i = 0; i < k_num_joblets_per_priority; ++i)
			tree.add(context, joblets[priority * k_num_joblets_per_priority + i], priority);
	}

	typename tree_type::tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_priority * k_num_priorities);
	CHECK(stats.num_spilled_joblets == 0);

	for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
		CHECK(stats.num_joblets[priority] == k_num_joblets_per_priority);

	std::vector<uint8_t> seen(joblets.size(), 0);
	uint32_t num_removed = 0;
	uint32_t num_out_of_order = 0;

	drain_by_block(tree, context, joblets, k_num_joblets_per_priority, seen, num_removed, num_out_of_order);

	CHECK(num_removed == k_num_joblets_per_priority * k_num_priorities);
	CHECK(num_out_of_order == 0);

	context.flush();
	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(num_accounted_entries<tree_type>(stats) == k_num_joblets_per_subtree);
}

TEMPLATE_TEST_CASE("tree with any number of priorities returns every joblet that spilled", "[joblet_tree][unit]",
	count_t<1>, count_t<2>, count_t<3>, count_t<5>, count_t<8>, max_count_t)
{
	using tree_type = joblet_tree_t<TestType::value, joblet_test::test_settings_t>;
	static constexpr uint32_t k_num_priorities = TestType::value;

	// Fill the subtree with all priorities, then add an equal count at priority 0.
	// Priority 0 adds evict lower priorities into the spill lists.
	// With one priority, no eviction occurs and the new joblets spill directly.
	static constexpr uint32_t k_num_first_joblets = k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_second_joblets = k_num_joblets_per_subtree;
	static constexpr uint32_t k_num_joblets = k_num_first_joblets + k_num_second_joblets;

	tree_type tree(1);

	typename tree_type::thread_context_t context(tree);
	REQUIRE(context.is_valid());

	std::vector<joblet_t> joblets(k_num_joblets);

	// Store each joblet's priority separately because this test interleaves priorities across the array.
	std::vector<uint32_t> priority_of(k_num_joblets);

	for (uint32_t i = 0; i < k_num_first_joblets; ++i)
	{
		priority_of[i] = i % k_num_priorities;
		tree.add(context, joblets[i], priority_of[i]);
	}

	for (uint32_t i = k_num_first_joblets; i < k_num_joblets; ++i)
	{
		priority_of[i] = 0;
		tree.add(context, joblets[i], 0);
	}

	context.flush();

	typename tree_type::tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets);
	CHECK(stats.num_spilled_joblets == k_num_second_joblets);
	CHECK(num_accounted_entries<tree_type>(stats) == k_num_joblets_per_subtree);

	// Per-priority stats count both resident and spilled joblets.
	std::vector<uint32_t> num_added(k_num_priorities, 0);

	for (uint32_t i = 0; i < k_num_joblets; ++i)
		++num_added[priority_of[i]];

	for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
		CHECK(stats.num_joblets[priority] == num_added[priority]);

	// Verify every joblet returns exactly once; spill lists make no ordering guarantee.
	std::vector<uint8_t> seen(k_num_joblets, 0);
	uint32_t num_removed = 0;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)joblets.size());

		CHECK(seen[size_t(index)] == 0);
		seen[size_t(index)] = 1;

		++num_removed;
	}

	CHECK(num_removed == k_num_joblets);

	context.flush();
	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(num_accounted_entries<tree_type>(stats) == k_num_joblets_per_subtree);
}

TEMPLATE_TEST_CASE("tree with any number of priorities reports what it contains below each priority", "[joblet_tree][unit]",
	count_t<1>, count_t<2>, count_t<3>, count_t<5>, count_t<8>, max_count_t)
{
	using tree_type = joblet_tree_t<TestType::value, joblet_test::test_settings_t>;
	static constexpr uint32_t k_num_priorities = TestType::value;

	// Test one joblet at each priority in a fresh tree.
	// A fresh tree avoids stale root bits from k_defer_cached_leaf_clear after prior removals.
	for (uint32_t added_priority = 0; added_priority < k_num_priorities; ++added_priority)
	{
		tree_type tree(1);

		typename tree_type::thread_context_t context(tree);
		REQUIRE(context.is_valid());

		for (uint32_t asked_priority = 0; asked_priority < k_num_priorities; ++asked_priority)
			CHECK(tree.contains_below(asked_priority) == false);

		joblet_t joblet;
		tree.add(context, joblet, added_priority);

		for (uint32_t asked_priority = 0; asked_priority < k_num_priorities; ++asked_priority)
			CHECK(tree.contains_below(asked_priority) == (added_priority < asked_priority));

		REQUIRE(tree.try_remove(context) == &joblet);

		context.flush();
	}
}

TEMPLATE_TEST_CASE("tree with any number of priorities boosts one priority a call and never into priority 0", "[joblet_tree][unit]",
	count_t<3>, count_t<5>, count_t<8>, max_count_t)
{
	using tree_type = joblet_tree_t<TestType::value, joblet_test::test_settings_t>;
	static constexpr uint32_t k_num_priorities = TestType::value;

	tree_type tree(1);

	typename tree_type::thread_context_t context(tree);
	REQUIRE(context.is_valid());

	typename tree_type::boost_context_t boost_context(tree);
	REQUIRE(boost_context.is_valid());

	// Hold one priority 0 joblet in the tree so boost_n treats lower priorities as starved.
	joblet_t blocker;
	tree.add(context, blocker, 0);

	// Verify each priority below 0 climbs by one level per boost_n call and stops at priority 1.
	for (uint32_t start_priority = 1; start_priority < k_num_priorities; ++start_priority)
	{
		joblet_t boosted_joblet;
		tree.add(context, boosted_joblet, start_priority);

		uint32_t expected_priority = start_priority;

		// Issue extra calls past the climb distance to prove the joblet stops at priority 1.
		for (uint32_t call = 0; call < k_num_priorities + 1; ++call)
		{
			const uint32_t num_boosted = tree.boost_n(boost_context, 8);

			// boost_n raises priorities 2 and below, and never promotes priority 1 to priority 0.
			const bool can_be_raised = expected_priority >= 2;

			CHECK(num_boosted == (can_be_raised ? 1u : 0u));

			if (can_be_raised)
				--expected_priority;

			const typename tree_type::tree_stats_t stats = tree.get_stats();

			for (uint32_t priority = 0; priority < k_num_priorities; ++priority)
			{
				const uint32_t expected_count = (priority == 0 ? 1u : 0u) + (priority == expected_priority ? 1u : 0u);
				CHECK(stats.num_joblets[priority] == expected_count);
			}
		}

		// Confirm the priority 0 blocker still exits before the boosted joblet.
		REQUIRE(tree.try_remove(context) == &blocker);
		REQUIRE(tree.try_remove(context) == &boosted_joblet);
		REQUIRE(tree.try_remove(context) == nullptr);

		tree.add(context, blocker, 0);
	}

	// An empty tree has no work to boost.
	REQUIRE(tree.try_remove(context) == &blocker);
	CHECK(tree.boost_n(boost_context, 8) == 0);

	context.flush();
}

TEMPLATE_TEST_CASE("tree with any number of priorities adds a batch at its first and its last priority", "[joblet_tree][unit]",
	count_t<1>, count_t<2>, count_t<3>, count_t<5>, count_t<8>, max_count_t)
{
	using tree_type = joblet_tree_t<TestType::value, joblet_test::test_settings_t>;
	static constexpr uint32_t k_num_priorities = TestType::value;

	// Exceed one 64-entry leaf so each batch spans two leaves.
	static constexpr uint32_t k_num_joblets_per_batch = 70;

	tree_type tree(1);

	typename tree_type::thread_context_t context(tree);
	REQUIRE(context.is_valid());

	std::vector<joblet_t> joblets(k_num_joblets_per_batch * 2);

	std::vector<joblet_t*> first_batch;
	std::vector<joblet_t*> last_batch;

	for (uint32_t i = 0; i < k_num_joblets_per_batch; ++i)
	{
		first_batch.push_back(&joblets[i]);
		last_batch.push_back(&joblets[k_num_joblets_per_batch + i]);
	}

	// Add the lowest priority batch first so removal order must invert insertion order.
	const uint32_t first_priority = 0;
	const uint32_t last_priority = k_num_priorities - 1;

	tree.add(context, last_batch.data(), k_num_joblets_per_batch, last_priority);
	tree.add(context, first_batch.data(), k_num_joblets_per_batch, first_priority);

	typename tree_type::tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_batch * 2);

	// With one priority, both batches merge into priority 0.
	if (k_num_priorities == 1)
	{
		CHECK(stats.num_joblets[0] == k_num_joblets_per_batch * 2);
	}
	else
	{
		CHECK(stats.num_joblets[first_priority] == k_num_joblets_per_batch);
		CHECK(stats.num_joblets[last_priority] == k_num_joblets_per_batch);
	}

	// Drain all joblets and verify priority 0 exits completely before the lowest priority when both exist.
	std::vector<uint8_t> seen(joblets.size(), 0);
	uint32_t num_removed = 0;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)joblets.size());

		CHECK(seen[size_t(index)] == 0);
		seen[size_t(index)] = 1;

		if (k_num_priorities > 1)
			CHECK((uint32_t(index) >= k_num_joblets_per_batch) == (num_removed >= k_num_joblets_per_batch));

		++num_removed;
	}

	CHECK(num_removed == k_num_joblets_per_batch * 2);

	context.flush();
	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(num_accounted_entries<tree_type>(stats) == k_num_joblets_per_subtree);
}
