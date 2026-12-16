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

// This file instantiates trees with non-default leaf counts, so it needs the full tree
// implementation.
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

// Tests for k_num_leaf_nodes_per_subtree from 1 to 32 (the rest of the suite covers 64).
// Each settings struct derives from joblet_test::test_settings_t so every build variant tests
// these leaf counts alongside its own setting flips.

namespace
{
	template<uint32_t num_leaves>
	using leaf_count_t = std::integral_constant<uint32_t, num_leaves>;

	template<uint32_t num_leaves>
	struct leaf_count_settings_t : joblet_test::test_settings_t
	{
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = num_leaves;
	};

	template<uint32_t num_leaves>
	struct starved_leaf_count_settings_t : joblet_test::test_settings_t
	{
		static constexpr uint32_t k_num_leaf_nodes_per_subtree = num_leaves;
		static constexpr uint32_t k_starved_removal_period = 4;
	};

	template<class tree_type>
	static uint32_t num_accounted_entries(const typename tree_type::tree_stats_t& stats)
	{
		return stats.num_free_entries + stats.num_total_joblets - stats.num_spilled_joblets;
	}
}

TEMPLATE_TEST_CASE("tree with configurable leaf count reports capacity and size", "[joblet_tree][unit]",
	leaf_count_t<1>, leaf_count_t<2>, leaf_count_t<4>, leaf_count_t<8>, leaf_count_t<16>, leaf_count_t<32>)
{
	static constexpr uint32_t k_num_leaves = TestType::value;
	using tree_type = joblet_tree_t<4, leaf_count_settings_t<k_num_leaves>>;

	static_assert(tree_type::k_num_leaf_nodes_per_subtree == k_num_leaves);
	static_assert(tree_type::k_num_joblets_per_subtree == k_num_leaves * tree_type::k_num_joblets_per_leaf_node);
	static_assert(tree_type::calculate_size(64) < joblet_tree_t<4>::calculate_size(64));

	constexpr uint32_t k_num_subtrees = 2;
	const size_t buffer_size = tree_type::calculate_size(k_num_subtrees);
	joblet_test::tree_buffer_t buffer(buffer_size);

	tree_type* tree = tree_type::make(buffer.data(), buffer.size(), k_num_subtrees);
	REQUIRE(tree != nullptr);
	REQUIRE(tree->is_valid());

	const typename tree_type::tree_stats_t stats = tree->get_stats();
	CHECK(stats.num_subtrees == k_num_subtrees);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_num_subtrees * tree_type::k_num_joblets_per_subtree);

	tree_type::destroy(tree);
}

TEMPLATE_TEST_CASE("tree with configurable leaf count removes in priority order across subtrees and aliases", "[joblet_tree][unit]",
	leaf_count_t<1>, leaf_count_t<2>, leaf_count_t<4>, leaf_count_t<8>, leaf_count_t<16>, leaf_count_t<32>)
{
	static constexpr uint32_t k_num_leaves = TestType::value;
	using tree_type = joblet_tree_t<4, leaf_count_settings_t<k_num_leaves>>;
	using context_type = typename tree_type::thread_context_t;

	// Six contexts on two subtrees push the alias index up to 2, which exceeds k_num_leaves at 1
	// and 2 leaves. This verifies that the leaf lane mask does not corrupt the subtree lane.
	constexpr uint32_t k_num_subtrees = 2;
	constexpr uint32_t k_num_contexts = 6;
	constexpr uint32_t k_joblets_per_context_per_priority = 4;
	constexpr uint32_t k_joblets_per_priority = k_num_contexts * k_joblets_per_context_per_priority;
	constexpr uint32_t k_num_joblets = k_joblets_per_priority * tree_type::k_num_priorities;

	tree_type tree(k_num_subtrees);
	REQUIRE(tree.is_valid());

	context_type contexts[k_num_contexts];
	for (uint32_t i = 0; i < k_num_contexts; ++i)
		REQUIRE(contexts[i].initialize(tree));

	std::vector<joblet_t> joblets(k_num_joblets);

	for (uint32_t priority = tree_type::k_num_priorities; priority-- > 0; )
	{
		for (uint32_t ctx = 0; ctx < k_num_contexts; ++ctx)
		{
			for (uint32_t j = 0; j < k_joblets_per_context_per_priority; ++j)
			{
				const uint32_t index = (priority * k_joblets_per_priority)
					+ (ctx * k_joblets_per_context_per_priority) + j;
				tree.add(contexts[ctx], joblets[index], priority);
			}
		}
	}

	for (uint32_t i = 0; i < k_num_contexts; ++i)
		contexts[i].flush();

	typename tree_type::tree_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == k_num_joblets);
	CHECK(num_accounted_entries<tree_type>(stats) == k_num_subtrees * tree_type::k_num_joblets_per_subtree);

	std::vector<uint8_t> seen(k_num_joblets, 0);
	uint32_t num_removed = 0;
	uint32_t num_out_of_order = 0;
	uint32_t least_important_so_far = 0;

	// Rotate through all aliased contexts during drain so each context's bias advances across
	// leaves and subtrees.
	uint32_t next_ctx = 0;
	uint32_t consecutive_misses = 0;
	while (consecutive_misses < k_num_contexts)
	{
		joblet_t* joblet = tree.try_remove(contexts[next_ctx]);
		next_ctx = (next_ctx + 1) % k_num_contexts;

		if (joblet == nullptr)
		{
			++consecutive_misses;
			continue;
		}

		consecutive_misses = 0;

		const std::ptrdiff_t index = joblet - joblets.data();
		REQUIRE(index >= 0);
		REQUIRE(index < std::ptrdiff_t(k_num_joblets));
		CHECK(seen[size_t(index)] == 0);
		seen[size_t(index)] = 1;

		const uint32_t priority = uint32_t(index) / k_joblets_per_priority;
		if (priority < least_important_so_far)
			++num_out_of_order;
		else
			least_important_so_far = priority;

		++num_removed;
	}

	CHECK(num_removed == k_num_joblets);
	CHECK(num_out_of_order == 0);

	for (uint32_t i = 0; i < k_num_contexts; ++i)
		contexts[i].flush();

	stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == k_num_subtrees * tree_type::k_num_joblets_per_subtree);
}

TEMPLATE_TEST_CASE("tree with configurable leaf count handles borrow, eviction, and spill", "[joblet_tree][unit]",
	leaf_count_t<1>, leaf_count_t<2>, leaf_count_t<4>, leaf_count_t<8>)
{
	static constexpr uint32_t k_num_leaves = TestType::value;
	using tree_type = joblet_tree_t<4, leaf_count_settings_t<k_num_leaves>>;
	using context_type = typename tree_type::thread_context_t;

	constexpr uint32_t k_num_subtrees = 2;
	constexpr uint32_t k_subtree_capacity = tree_type::k_num_joblets_per_subtree;
	constexpr uint32_t k_tree_capacity = k_num_subtrees * k_subtree_capacity;
	constexpr uint32_t k_num_high = 32;
	constexpr uint32_t k_num_extra_low = 32;
	constexpr uint32_t k_total_joblets = k_tree_capacity + k_num_high + k_num_extra_low;

	tree_type tree(k_num_subtrees);
	context_type context0(tree, 0);
	context_type context1(tree, 1);
	REQUIRE(context0.is_valid());
	REQUIRE(context1.is_valid());

	std::vector<joblet_t> joblets(k_total_joblets);

	// Fill subtree 0, then force context 0 to borrow every slot of subtree 1.
	for (uint32_t i = 0; i < k_tree_capacity; ++i)
		tree.add(context0, joblets[i], uint32_t(joblet_priority_t::low));

	context0.flush();

	typename tree_type::tree_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == k_tree_capacity);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == 0);

	// Add high-priority joblets to a full tree so they evict low-priority joblets from subtree 0.
	for (uint32_t i = 0; i < k_num_high; ++i)
		tree.add(context0, joblets[k_tree_capacity + i], uint32_t(joblet_priority_t::high));

	// Add extra low-priority joblets; they spill directly because no lower priority exists.
	for (uint32_t i = 0; i < k_num_extra_low; ++i)
		tree.add(context0, joblets[k_tree_capacity + k_num_high + i], uint32_t(joblet_priority_t::low));

	context0.flush();

	stats = tree.get_stats();
	CHECK(stats.num_total_joblets == k_total_joblets);
	CHECK(stats.num_spilled_joblets == k_num_high + k_num_extra_low);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries<tree_type>(stats) == k_tree_capacity);
#if defined(JOBLET_EVICTION_STATS)
	CHECK(stats.num_evictions == k_num_high);
#endif

	std::vector<uint8_t> seen(k_total_joblets, 0);
	uint32_t num_removed = 0;
	uint32_t num_high_first = 0;

	while (joblet_t* joblet = tree.try_remove(context0))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		REQUIRE(index >= 0);
		REQUIRE(index < std::ptrdiff_t(k_total_joblets));
		CHECK(seen[size_t(index)] == 0);
		seen[size_t(index)] = 1;

		if (num_removed < k_num_high)
		{
			const uint32_t idx = uint32_t(index);
			if (idx >= k_tree_capacity && idx < k_tree_capacity + k_num_high)
				++num_high_first;
		}

		++num_removed;
	}

	CHECK(num_removed == k_total_joblets);
	CHECK(num_high_first == k_num_high);

	context0.flush();
	context1.flush();

	stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_tree_capacity);
}

TEMPLATE_TEST_CASE("tree with configurable leaf count handles batch add across leaves and spill", "[joblet_tree][unit]",
	leaf_count_t<1>, leaf_count_t<2>, leaf_count_t<4>, leaf_count_t<8>)
{
	static constexpr uint32_t k_num_leaves = TestType::value;
	using tree_type = joblet_tree_t<4, leaf_count_settings_t<k_num_leaves>>;
	using context_type = typename tree_type::thread_context_t;

	constexpr uint32_t k_num_subtrees = 2;
	constexpr uint32_t k_tree_capacity = k_num_subtrees * tree_type::k_num_joblets_per_subtree;
	constexpr uint32_t k_num_spilled = 40;
	constexpr uint32_t k_num_joblets = k_tree_capacity + k_num_spilled;

	tree_type tree(k_num_subtrees);
	context_type context(tree, 0);
	REQUIRE(context.is_valid());

	std::vector<joblet_t> joblets(k_num_joblets);
	std::vector<joblet_t*> joblet_ptrs(k_num_joblets);
	for (uint32_t i = 0; i < k_num_joblets; ++i)
		joblet_ptrs[i] = &joblets[i];

	tree.add(context, joblet_ptrs.data(), k_num_joblets, uint32_t(joblet_priority_t::normal));
	context.flush();

	typename tree_type::tree_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == k_num_joblets);
	CHECK(stats.num_spilled_joblets == k_num_spilled);
	CHECK(num_accounted_entries<tree_type>(stats) == k_tree_capacity);

	std::vector<uint8_t> seen(k_num_joblets, 0);
	uint32_t num_removed = 0;

	while (joblet_t* joblet = tree.try_remove(context))
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		REQUIRE(index >= 0);
		REQUIRE(index < std::ptrdiff_t(k_num_joblets));
		CHECK(seen[size_t(index)] == 0);
		seen[size_t(index)] = 1;
		++num_removed;
	}

	CHECK(num_removed == k_num_joblets);

	context.flush();

	stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_tree_capacity);
}

TEMPLATE_TEST_CASE("tree with configurable leaf count boosts resident and spilled joblets", "[joblet_tree][unit]",
	leaf_count_t<1>, leaf_count_t<2>, leaf_count_t<4>, leaf_count_t<8>)
{
	static constexpr uint32_t k_num_leaves = TestType::value;
	using tree_type = joblet_tree_t<4, leaf_count_settings_t<k_num_leaves>>;
	using context_type = typename tree_type::thread_context_t;
	using boost_context_type = typename tree_type::boost_context_t;

	constexpr uint32_t k_num_subtrees = 2;
	constexpr uint32_t k_tree_capacity = k_num_subtrees * tree_type::k_num_joblets_per_subtree;
	constexpr uint32_t k_num_low = k_tree_capacity + 32;

	tree_type tree(k_num_subtrees);
	context_type context(tree, 0);
	boost_context_type boost_context(tree);
	REQUIRE(context.is_valid());
	REQUIRE(boost_context.is_valid());

	std::vector<joblet_t> low_joblets(k_num_low);
	joblet_t realtime_joblet;

	for (uint32_t i = 0; i < k_num_low; ++i)
		tree.add(context, low_joblets[i], uint32_t(joblet_priority_t::low));

	tree.add(context, realtime_joblet, uint32_t(joblet_priority_t::realtime));
	context.flush();

	REQUIRE(tree.get_stats().num_spilled_joblets > 0);

	// The first call raises 24 low-priority joblets to normal. Subsequent calls wrap the boost
	// cursor past the end of the tree, reach the spill turn, and raise joblets to high.
	uint32_t num_boosted = tree.boost_n(boost_context, 24);
	CHECK(num_boosted == 24);
	CHECK(tree.get_stats().num_joblets[uint32_t(joblet_priority_t::normal)] == 24);

	for (uint32_t call = 1; call < 16; ++call)
		num_boosted += tree.boost_n(boost_context, 24);

	CHECK(num_boosted > 24);
	CHECK(tree.get_stats().num_joblets[uint32_t(joblet_priority_t::high)] > 0);

	uint32_t num_removed = 0;
	while (tree.try_remove(context) != nullptr)
		++num_removed;

	CHECK(num_removed == k_num_low + 1);

	context.flush();

	const typename tree_type::tree_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_tree_capacity);
}

TEMPLATE_TEST_CASE("tree with configurable leaf count supports masked and starved removal", "[joblet_tree][unit]",
	leaf_count_t<1>, leaf_count_t<2>, leaf_count_t<8>)
{
	static constexpr uint32_t k_num_leaves = TestType::value;
	using tree_type = joblet_tree_t<4, starved_leaf_count_settings_t<k_num_leaves>>;
	using context_type = typename tree_type::thread_context_t;

	constexpr uint32_t k_num_subtrees = 2;
	constexpr uint32_t k_num_per_priority = 40;

	tree_type tree(k_num_subtrees);
	context_type context0(tree, 0);
	context_type context1(tree, 1);
	REQUIRE(context0.is_valid());
	REQUIRE(context1.is_valid());

	// Place high-priority work on subtree 1 and low-priority work on both subtrees.
	std::vector<joblet_t> high_joblets(k_num_per_priority);
	std::vector<joblet_t> low_joblets(k_num_per_priority);

	for (uint32_t i = 0; i < k_num_per_priority; ++i)
	{
		tree.add(context1, high_joblets[i], uint32_t(joblet_priority_t::high));
		tree.add((i & 1) == 0 ? context0 : context1, low_joblets[i], uint32_t(joblet_priority_t::low));
	}

	context0.flush();
	context1.flush();

	// Masked removal limited to low priority on subtree 0 must return only a low-priority joblet.
	const uint32_t low_mask = 1U << uint32_t(joblet_priority_t::low);
	joblet_t* masked_result = tree.try_remove(context0, low_mask, 0ULL);
	REQUIRE(masked_result != nullptr);
	CHECK(masked_result >= low_joblets.data());
	CHECK(masked_result < low_joblets.data() + low_joblets.size());

	// With k_starved_removal_period = 4, ordinary removals must serve at least one low-priority
	// joblet before all high-priority joblets drain.
	uint32_t num_low_removed = 1;
	uint32_t num_high_removed = 0;
	bool saw_low_before_all_high = false;

	while (joblet_t* joblet = tree.try_remove(context0))
	{
		if (joblet >= high_joblets.data() && joblet < high_joblets.data() + high_joblets.size())
		{
			++num_high_removed;
		}
		else
		{
			REQUIRE(joblet >= low_joblets.data());
			REQUIRE(joblet < low_joblets.data() + low_joblets.size());
			if (num_high_removed < k_num_per_priority)
				saw_low_before_all_high = true;
			++num_low_removed;
		}
	}

	CHECK(saw_low_before_all_high);
	CHECK(num_high_removed == k_num_per_priority);
	CHECK(num_low_removed == k_num_per_priority);

	context0.flush();
	context1.flush();

	const typename tree_type::tree_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == k_num_subtrees * tree_type::k_num_joblets_per_subtree);
}

TEMPLATE_TEST_CASE("tiny tree survives concurrent overflow and steal", "[joblet_tree][unit]",
	leaf_count_t<1>, leaf_count_t<2>, leaf_count_t<8>)
{
	static constexpr uint32_t k_num_leaves = TestType::value;
	using tree_type = joblet_tree_t<4, leaf_count_settings_t<k_num_leaves>>;
	using context_type = typename tree_type::thread_context_t;

	constexpr uint32_t k_num_subtrees = 2;
	constexpr uint32_t k_num_threads = 4;
	constexpr uint32_t k_tree_capacity = k_num_subtrees * tree_type::k_num_joblets_per_subtree;
	// Exceed total tree capacity so workers force concurrent overflow and cross-subtree steals.
	constexpr uint32_t k_joblets_per_thread = (k_tree_capacity / k_num_threads) + 64;
	constexpr uint32_t k_total_joblets = k_num_threads * k_joblets_per_thread;

	tree_type tree(k_num_subtrees);
	REQUIRE(tree.is_valid());

	std::vector<joblet_t> joblets(k_total_joblets);
	std::vector<std::atomic<uint32_t>> seen(k_total_joblets);
	for (std::atomic<uint32_t>& count : seen)
		count.store(0, std::memory_order_relaxed);

	std::atomic<uint32_t> num_ready{0};
	std::atomic<uint32_t> num_invalid_contexts{0};
	std::atomic<uint32_t> num_removed{0};
	std::atomic<uint32_t> num_unknown{0};

	std::vector<std::thread> workers;
	workers.reserve(k_num_threads);

	for (uint32_t thread_idx = 0; thread_idx < k_num_threads; ++thread_idx)
	{
		workers.emplace_back([&, thread_idx]()
			{
				context_type context(tree);
				if (!context.is_valid())
				{
					num_invalid_contexts.fetch_add(1, std::memory_order_relaxed);
					return;
				}

				// Synchronize start so all workers contend on the tiny tree at the same time.
				num_ready.fetch_add(1, std::memory_order_release);
				while (num_ready.load(std::memory_order_acquire) != k_num_threads)
					std::this_thread::yield();

				const uint32_t start = thread_idx * k_joblets_per_thread;
				for (uint32_t i = 0; i < k_joblets_per_thread; ++i)
					tree.add(context, joblets[start + i], i % tree_type::k_num_priorities);

				while (num_removed.load(std::memory_order_acquire) < k_total_joblets)
				{
					joblet_t* joblet = tree.try_remove(context);
					if (joblet == nullptr)
						continue;

					// Catch2 macros are not thread safe; tally mismatches atomically and check after join.
					const std::ptrdiff_t index = joblet - joblets.data();
					if (index < 0 || index >= std::ptrdiff_t(k_total_joblets))
						num_unknown.fetch_add(1, std::memory_order_relaxed);
					else
						seen[size_t(index)].fetch_add(1, std::memory_order_relaxed);

					num_removed.fetch_add(1, std::memory_order_release);
				}
			});
	}

	for (std::thread& worker : workers)
		worker.join();

	CHECK(num_invalid_contexts.load(std::memory_order_relaxed) == 0);
	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed.load(std::memory_order_relaxed) == k_total_joblets);

	uint32_t num_missing = 0;
	uint32_t num_duplicates = 0;
	for (uint32_t i = 0; i < k_total_joblets; ++i)
	{
		const uint32_t count = seen[i].load(std::memory_order_relaxed);
		if (count == 0)
			++num_missing;
		else if (count > 1)
			++num_duplicates;
	}

	CHECK(num_missing == 0);
	CHECK(num_duplicates == 0);

	const typename tree_type::tree_stats_t stats = tree.get_stats();
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == k_tree_capacity);
}
