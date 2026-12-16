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
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

using namespace joblet;
using namespace joblet_test;

TEST_CASE("empty tree", "[joblet_tree][unit]")
{
	tree_t tree(0);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 0);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);
}

TEST_CASE("tree builds in a buffer the caller owns", "[joblet_tree][unit]")
{
	// tree_t::make builds a tree in caller-owned memory without an allocator.
	// The buffer stores the tree object at its start and the payload right after it.
	static_assert(tree_t::calculate_size(0) == sizeof(tree_t), "a tree of no subtrees holds no payload");
	static_assert(tree_t::calculate_size(2) > tree_t::calculate_size(1), "the payload grows with the subtrees");
	static_assert(tree_t::calculate_size(1) % tree_t::k_buffer_alignment == 0, "the arrays are padded to whole lines");

	constexpr uint32_t k_num_subtrees = 2;
	constexpr size_t k_buffer_size = tree_t::calculate_size(k_num_subtrees);

	// Allocate extra room so the misaligned pointer below still fits and fails only because of alignment.
	std::vector<uint8_t> storage(k_buffer_size + (2 * tree_t::k_buffer_alignment));
	uint8_t* buffer = storage.data() + (tree_t::k_buffer_alignment - (reinterpret_cast<uintptr_t>(storage.data()) % tree_t::k_buffer_alignment));

	CHECK(tree_t::make(buffer + 1, k_buffer_size, k_num_subtrees) == nullptr);
	CHECK(tree_t::make(buffer, k_buffer_size - 1, k_num_subtrees) == nullptr);
	CHECK(tree_t::make(nullptr, k_buffer_size, k_num_subtrees) == nullptr);

	// Fill the buffer with a non-zero pattern so uninitialized reads show up in the stats below.
	std::memset(buffer, 0xCD, k_buffer_size);

	tree_t* tree = tree_t::make(buffer, k_buffer_size, k_num_subtrees);

	REQUIRE(tree != nullptr);
	CHECK(reinterpret_cast<uint8_t*>(tree) == buffer);
	CHECK(tree->is_valid() == true);

	tree_stats_t stats = tree->get_stats();

	CHECK(stats.num_subtrees == k_num_subtrees);
	CHECK(stats.num_total_joblets == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	thread_context_t context;

	REQUIRE(context.initialize(*tree) == true);

	joblet_t joblet;

	tree->add(context, joblet, (uint32_t)joblet_priority_t::normal);

	CHECK(tree->get_stats().num_total_joblets == 1);
	CHECK(tree->try_remove(context) == &joblet);

	// Flush the context before tree destruction so it returns all cached entries and can bind to a new tree.
	context.flush();
	tree_t::destroy(tree);

	// Reuse the buffer for a smaller tree to verify that make resets all state and keeps no old data.
	tree = tree_t::make(buffer, k_buffer_size, 1);

	REQUIRE(tree != nullptr);
	CHECK(tree->get_stats().num_subtrees == 1);

	REQUIRE(context.initialize(*tree) == true);

	tree->add(context, joblet, (uint32_t)joblet_priority_t::high);

	CHECK(tree->get_stats().num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(tree->try_remove(context) == &joblet);

	context.flush();
	tree_t::destroy(tree);

	// A zero-subtree tree uses the same make path, reports invalid, and refuses context registration.
	tree = tree_t::make(buffer, tree_t::calculate_size(0), 0);

	REQUIRE(tree != nullptr);
	CHECK(tree->is_valid() == false);
	CHECK(context.initialize(*tree) == false);

	tree_t::destroy(tree);
	tree_t::destroy(nullptr);
}

TEST_CASE("tree builds in static storage", "[joblet_tree][unit]")
{
	// calculate_size is constexpr so callers can size a static buffer at compile time without an allocator.
	alignas(tree_t::k_buffer_alignment) static uint8_t buffer[tree_t::calculate_size(1)];

	tree_t* tree = tree_t::make(buffer, sizeof(buffer), 1);

	REQUIRE(tree != nullptr);

	{
		thread_context_t context(*tree);

		joblet_t joblet;

		tree->add(context, joblet, (uint32_t)joblet_priority_t::low);

		CHECK(tree->try_remove(context) == &joblet);
	}

	tree_t::destroy(tree);
}

TEST_CASE("tree builds on the heap", "[joblet_tree][unit]")
{
	// tree_t requires cache-line alignment, so heap allocation must use aligned operator new.
	// A heap-allocated tree owns its payload and frees it on destruction.
	std::unique_ptr<tree_t> tree = std::make_unique<tree_t>(2);

	CHECK((reinterpret_cast<uintptr_t>(tree.get()) % alignof(tree_t)) == 0);
	CHECK(tree->get_stats().num_subtrees == 2);

	thread_context_t context(*tree);

	joblet_t joblet;

	tree->add(context, joblet, (uint32_t)joblet_priority_t::normal);

	CHECK(tree->try_remove(context) == &joblet);

	// Flush the context before tree destruction so it returns all cached entries first.
	context.flush();
	tree.reset();
}

TEST_CASE("tree add/remove single threaded", "[joblet_tree][unit]")
{
	tree_t tree(2);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	joblet_t joblet0;
	tree.add(main_context, joblet0, (uint32_t)joblet_priority_t::realtime);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	joblet_t joblet1;
	tree.add(main_context, joblet1, (uint32_t)joblet_priority_t::high);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	joblet_t joblet2;
	tree.add(main_context, joblet2, (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 3);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	joblet_t joblet3;
	tree.add(main_context, joblet3, (uint32_t)joblet_priority_t::low);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 4);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 1);

	joblet_t joblet4;
	tree.add(main_context, joblet4, (uint32_t)joblet_priority_t::realtime);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 5);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 1);

	// Removals must return joblets in strict priority order from realtime down to low.
	joblet_t* entry0 = tree.try_remove(main_context);
	CHECK(entry0 != nullptr);
	CHECK((entry0 == &joblet0 || entry0 == &joblet4));

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 4);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 1);

	joblet_t* entry1 = tree.try_remove(main_context);
	CHECK(entry1 != nullptr);
	CHECK((entry1 == &joblet0 || entry1 == &joblet4));

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 3);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 1);

	joblet_t* entry2 = tree.try_remove(main_context);
	CHECK(entry2 != nullptr);
	CHECK(entry2 == &joblet1);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 2);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 1);

	joblet_t* entry3 = tree.try_remove(main_context);
	CHECK(entry3 != nullptr);
	CHECK(entry3 == &joblet2);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 1);

	joblet_t* entry4 = tree.try_remove(main_context);
	CHECK(entry4 != nullptr);
	CHECK(entry4 == &joblet3);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	joblet_t* entry5 = tree.try_remove(main_context);
	CHECK(entry5 == nullptr);

	stats = tree.get_stats();

	CHECK(stats.num_subtrees == 2);
	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::realtime] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	// Return cached free entries to the tree before destruction.
	main_context.flush();
}

TEST_CASE("tree reports whether it holds subtrees", "[joblet_tree][unit]")
{
	// is_valid lets a caller check tree state before context registration.
	// A failed allocation produces a zero-subtree tree, so this check covers both cases.
	{
		tree_t tree(0);

		CHECK(tree.is_valid() == false);
	}

	tree_t tree(2);

	CHECK(tree.is_valid() == true);

	// A context bound to a valid tree reports valid too.
	thread_context_t context(tree);

	CHECK(context.is_valid() == true);
}

TEST_CASE("tree add/remove with no subtrees", "[joblet_tree][unit]")
{
	tree_t tree(0);

	CHECK(tree.is_valid() == false);

	// A zero-subtree tree cannot assign a subtree, so context registration fails.
	// Refusal belongs to the context rather than the thread, so this test runs on one thread.
	thread_context_t main_context;

	CHECK(main_context.initialize(tree) == false);

	joblet_t joblet;

#if JOBLET_TEST_CAN_FORK
	// With k_validate_context enabled, an unbound context traps instead of a silent failure.
	// Without it, these calls invoke undefined behavior in release builds.
	if constexpr (test_settings_t::k_validate_context)
	{
		CHECK(terminates_with_trap([&]() { tree.add(main_context, joblet, (uint32_t)joblet_priority_t::normal); }));
		CHECK(terminates_with_trap([&]() { (void)tree.try_remove(main_context); }));
	}
#endif

	CHECK(tree.get_stats().num_total_joblets == 0);

	// The refused add must leave the joblet clean so a valid tree can accept it later.
	tree_t usable_tree(1);

	// A context whose first registration fails must still bind to a valid tree later.
	CHECK(main_context.initialize(usable_tree) == true);

	usable_tree.add(main_context, joblet, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = usable_tree.get_stats();

	CHECK(stats.num_total_joblets == 1);

	CHECK(usable_tree.try_remove(main_context) == &joblet);

	stats = usable_tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	main_context.flush();
}

TEST_CASE("two trees are independent", "[joblet_tree][unit]")
{
	// Two trees share no memory, registration counters, or work masks.
	// Use different subtree counts so the trees are distinct, and heap-allocate the first to destroy it early.
	std::unique_ptr<tree_t> first_tree_owner = std::make_unique<tree_t>(1);
	tree_t& first_tree = *first_tree_owner;
	tree_t second_tree(2);

	thread_context_t first_context;
	thread_context_t second_context;

	// Each tree owns its own registration counter, so both contexts bind to subtree 0 of their tree.
	REQUIRE(first_context.initialize(first_tree) == true);
	REQUIRE(second_context.initialize(second_tree) == true);

	static constexpr uint32_t k_num_joblets_per_tree = 8;

	std::vector<joblet_t> first_joblets(k_num_joblets_per_tree);
	std::vector<joblet_t> second_joblets(k_num_joblets_per_tree);

	// Interleave adds between both trees so cross-tree mask corruption shows up in the stats below.
	for (uint32_t i = 0; i < k_num_joblets_per_tree; ++i)
	{
		first_tree.add(first_context, first_joblets[i], (uint32_t)joblet_priority_t::normal);
		second_tree.add(second_context, second_joblets[i], (uint32_t)joblet_priority_t::high);
	}

	const tree_stats_t first_stats = first_tree.get_stats();
	const tree_stats_t second_stats = second_tree.get_stats();

	CHECK(first_stats.num_subtrees == 1);
	CHECK(first_stats.num_total_joblets == k_num_joblets_per_tree);
	CHECK(first_stats.num_joblets[(uint32_t)joblet_priority_t::normal] == k_num_joblets_per_tree);
	CHECK(first_stats.num_joblets[(uint32_t)joblet_priority_t::high] == 0);

	CHECK(second_stats.num_subtrees == 2);
	CHECK(second_stats.num_total_joblets == k_num_joblets_per_tree);
	CHECK(second_stats.num_joblets[(uint32_t)joblet_priority_t::high] == k_num_joblets_per_tree);
	CHECK(second_stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 0);

	// Empty the first tree and verify that the second tree keeps all its joblets.
	uint32_t num_first_removed = 0;
	uint32_t num_first_foreign = 0;

	while (joblet_t* joblet = first_tree.try_remove(first_context))
	{
		const auto It = std::find_if(first_joblets.begin(), first_joblets.end(), [&](joblet_t& j) { return &j == joblet; });

		if (It == first_joblets.end())
			++num_first_foreign;

		++num_first_removed;
	}

	CHECK(num_first_removed == k_num_joblets_per_tree);
	CHECK(num_first_foreign == 0);
	CHECK(first_tree.get_stats().num_total_joblets == 0);
	CHECK(second_tree.get_stats().num_total_joblets == k_num_joblets_per_tree);

	// Destroy the first tree and verify that the second tree keeps its memory and work intact.
	first_context.flush();
	first_tree_owner.reset();

	CHECK(second_tree.get_stats().num_total_joblets == k_num_joblets_per_tree);

	uint32_t num_second_removed = 0;
	uint32_t num_second_foreign = 0;

	while (joblet_t* joblet = second_tree.try_remove(second_context))
	{
		const auto It = std::find_if(second_joblets.begin(), second_joblets.end(), [&](joblet_t& j) { return &j == joblet; });

		if (It == second_joblets.end())
			++num_second_foreign;

		++num_second_removed;
	}

	CHECK(num_second_removed == k_num_joblets_per_tree);
	CHECK(num_second_foreign == 0);

	second_context.flush();
}
