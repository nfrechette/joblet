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

#include <cstdint>

using namespace joblet;
using namespace joblet_test;

// These tests verify boost_context_t lifecycle and tree binding rules.
// Priority boost behavior on tree contents is in test_joblet_tree_boost.cpp.

TEST_CASE("boost context refuses a tree with no subtrees", "[joblet_boost_context][unit]")
{
	tree_t tree(0);

	boost_context_t context;

	CHECK(context.is_valid() == false);
	CHECK(context.initialize(tree) == false);
	CHECK(context.is_valid() == false);

	// Constructors cannot return a status bool, so callers check is_valid() after construction.
	boost_context_t constructed_context(tree);

	CHECK(constructed_context.is_valid() == false);

	// A boost with an invalid context or an empty tree must do nothing and return 0.
	CHECK(tree.boost_n(context, 8) == 0);
}

TEST_CASE("tree refuses a boost context that is not bound to it", "[joblet_boost_context][unit]")
{
	tree_t tree(1);
	tree_t other_tree(1);

	thread_context_t thread_context(tree);

	REQUIRE(thread_context.is_valid());

	// Add one normal joblet above two low joblets so a valid boost raises both low joblets.
	joblet_t normal_joblet;
	joblet_t low_joblets[2];

	tree.add(thread_context, normal_joblet, (uint32_t)joblet_priority_t::normal);
	tree.add(thread_context, low_joblets[0], (uint32_t)joblet_priority_t::low);
	tree.add(thread_context, low_joblets[1], (uint32_t)joblet_priority_t::low);

	// Both an unbound context and a context bound to another tree must fail the tree check.
	boost_context_t empty_context;
	boost_context_t foreign_context(other_tree);

	REQUIRE(foreign_context.is_valid());

	CHECK(tree.boost_n(empty_context, 8) == 0);
	CHECK(tree.boost_n(foreign_context, 8) == 0);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 1);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 2);

	// Re-initialize the context for the target tree; the old binding must stop working at once.
	REQUIRE(foreign_context.initialize(tree));

	CHECK(other_tree.boost_n(foreign_context, 8) == 0);
	CHECK(tree.boost_n(foreign_context, 8) == 2);

	stats = tree.get_stats();

	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::normal] == 3);
	CHECK(stats.num_joblets[(uint32_t)joblet_priority_t::low] == 0);

	uint32_t num_removed = 0;
	while (tree.try_remove(thread_context) != nullptr)
		++num_removed;

	CHECK(num_removed == 3);

	thread_context.flush();
}

#if defined(JOBLET_HAS_ASSERT_CHECKS) && JOBLET_TEST_CAN_FORK
TEST_CASE("assert checks catch boost context generation mismatch at reused tree address", "[joblet_boost_context][unit]")
{
	// A new tree at the same address gets a new generation ID, so debug builds trap the stale context.
	tree_buffer_t buffer(tree_t::calculate_size(1));
	tree_t* tree = tree_t::make(buffer.data(), buffer.size(), 1);
	REQUIRE(tree != nullptr);

	boost_context_t stale_context(*tree);
	REQUIRE(stale_context.is_valid());

	tree_t::destroy(tree);

	tree = tree_t::make(buffer.data(), buffer.size(), 1);
	REQUIRE(tree != nullptr);

	CHECK(terminates_with_trap([&]() { (void)tree->boost_n(stale_context, 8); }));

	tree_t::destroy(tree);
}
#endif
