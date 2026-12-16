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
#include <vector>

using namespace joblet;
using namespace joblet_test;

// A thread context caches a batch of free entries from its own subtree to avoid atomic updates
// on the tree's free masks on every add or removal. These tests observe cache behavior through
// get_stats().num_free_entries, which excludes entries that a context currently holds.

TEST_CASE("tree add spends its cached entries before it touches the tree", "[joblet_tree][unit]")
{
	tree_t tree(1);

	thread_context_t main_context(tree);

	joblet_t first_joblet;
	joblet_t second_joblet;

	// The first add refills the empty cache from one leaf and uses one entry, so the tree's free
	// count drops by the full cache batch size.
	tree.add(main_context, first_joblet, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 1);
	CHECK(stats.num_free_entries == tree_capacity(stats) - tree_t::k_num_cached_free_entries);

	// The second add uses an entry from the cache, so the tree's free count does not change.
	tree.add(main_context, second_joblet, (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 2);
	CHECK(stats.num_free_entries == tree_capacity(stats) - tree_t::k_num_cached_free_entries);

	// Flush returns unused cached entries to the tree so the accounting identity holds.
	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_free_entries == tree_capacity(stats) - 2);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	CHECK(tree.try_remove(main_context) != nullptr);
	CHECK(tree.try_remove(main_context) != nullptr);

	main_context.flush();
}

#if JOBLET_TEST_HAS_RELEASE_CACHE
TEST_CASE("tree does not spend a stolen entry on an add", "[joblet_tree][unit]")
{
	// A stolen entry enters the release cache, which may hold a leaf from another subtree.
	// It must never move to the add cache, or later adds publish into a foreign subtree.
	static constexpr uint32_t k_num_subtrees = 2;

	tree_t tree(k_num_subtrees);

	// Pin each context to an explicit subtree so ownership is deterministic.
	thread_context_t thief_context;
	thread_context_t owner_context;

	REQUIRE(thief_context.initialize(tree, 0) == true);
	REQUIRE(owner_context.initialize(tree, 1) == true);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(owner_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// Flush owner_context so any missing free entries belong only to thief_context.
	owner_context.flush();

	uint32_t num_removed = 0;
	while (tree.try_remove(thief_context) != nullptr)
		++num_removed;

	CHECK(num_removed == k_num_joblets_per_subtree);

	// Every stolen entry comes from subtree 1, so thief_context holds them in its release cache.
	tree_stats_t stats = tree.get_stats();

	const uint32_t num_free_before_add = stats.num_free_entries;

	CHECK(stats.num_total_joblets == 0);
	CHECK(num_free_before_add < tree_capacity(stats));

	// This add must refill from subtree 0 rather than reuse a stolen entry, so num_free_entries
	// must drop by k_num_cached_free_entries.
	joblet_t own_joblet;

	tree.add(thief_context, own_joblet, (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 1);
	CHECK(stats.num_free_entries == num_free_before_add - tree_t::k_num_cached_free_entries);

	CHECK(tree.try_remove(thief_context) == &own_joblet);

	// Flush returns both caches to their respective subtrees.
	stats = flushed_stats(tree, { &thief_context, &owner_context });

	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));
}
#else
TEST_CASE("tree hands a stolen entry straight back", "[joblet_tree][unit]")
{
	// Without a release cache, a removal only caches entries from the leaf that the add cache
	// holds. A steal therefore returns every entry to the tree immediately.
	static constexpr uint32_t k_num_subtrees = 2;

	tree_t tree(k_num_subtrees);

	thread_context_t thief_context;
	thread_context_t owner_context;

	REQUIRE(thief_context.initialize(tree, 0) == true);
	REQUIRE(owner_context.initialize(tree, 1) == true);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(owner_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	owner_context.flush();

	uint32_t num_removed = 0;
	while (tree.try_remove(thief_context) != nullptr)
		++num_removed;

	CHECK(num_removed == k_num_joblets_per_subtree);

	// thief_context never added, so it caches no leaf and all free entries return without a flush.
	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	thief_context.flush();
}
#endif

TEST_CASE("tree bypasses the cache while work is spilled", "[joblet_tree][unit]")
{
	// A spilled joblet takes priority over the free entry cache. Removal offers a freed slot to
	// spilled work before it caches the slot, and add does not refill while work is spilled.
	tree_t tree(1);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree + 1);

	// One subtree and one priority prevent cross-subtree borrows and priority eviction.
	for (uint32_t i = 0; i < k_num_joblets_per_subtree + 1; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_spilled_joblets == 1);
	CHECK(stats.num_free_entries == 0);

	// This removal hands its slot directly to the spilled joblet instead of the cache.
	CHECK(tree.try_remove(main_context) != nullptr);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	while (tree.try_remove(main_context) != nullptr)
		;

	main_context.flush();
}

TEST_CASE("tree batch add spends its cached entries first", "[joblet_tree][unit]")
{
	// Batch add consumes cached entries before it reserves from the tree, so a thread never
	// spills while it holds free entries.
	tree_t tree(1);

	thread_context_t main_context(tree);

	static constexpr uint32_t k_num_batch_joblets = 3;

	static_assert(k_num_batch_joblets < tree_t::k_num_cached_free_entries,
		"the batch below has to fit in what one refill leaves in the cache");

	joblet_t single_joblet;
	std::vector<joblet_t> joblets(k_num_batch_joblets);
	std::vector<joblet_t*> pointers(k_num_batch_joblets);

	for (uint32_t index = 0; index < k_num_batch_joblets; ++index)
		pointers[index] = &joblets[index];

	// Prime the context's free entry cache with a single add.
	tree.add(main_context, single_joblet, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_free_entries == tree_capacity(stats) - tree_t::k_num_cached_free_entries);

	// The batch fits in the cached entries, so the tree's free count does not change.
	tree.add(main_context, pointers.data(), k_num_batch_joblets, (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_batch_joblets + 1);
	CHECK(stats.num_free_entries == tree_capacity(stats) - tree_t::k_num_cached_free_entries);

	stats = flushed_stats(tree, { &main_context });

	CHECK(stats.num_free_entries == tree_capacity(stats) - (k_num_batch_joblets + 1));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	while (tree.try_remove(main_context) != nullptr)
		;

	main_context.flush();
}

TEST_CASE("tree fills a subtree exactly with the cache in hand", "[joblet_tree][unit]")
{
	// Guards against a refill that reserves more entries than it can use. A sequence of adds
	// equal to subtree capacity must empty the cache and fill the subtree with zero spills.
	tree_t tree(1);

	thread_context_t main_context(tree);

	std::vector<joblet_t> joblets(k_num_joblets_per_subtree);

	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// Check stats without a flush: the adds must consume every entry that refills reserved.
	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);
	CHECK(stats.num_spilled_joblets == 0);
	CHECK(stats.num_free_entries == 0);
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	while (tree.try_remove(main_context) != nullptr)
		;

	main_context.flush();
}

#if JOBLET_TEST_HAS_RELEASE_CACHE
TEST_CASE("tree does not spill while a context holds entries of that subtree", "[joblet_tree][unit]")
{
	// A single add must not spill while its context holds free entries for the same subtree.
	// Promotion from the release cache to the add cache runs before the spilled-work check so a
	// context with an empty add cache does not spill while its release cache holds local entries.
	tree_t tree(1);

	// Two contexts share subtree 0 so filler can saturate the tree while drainer holds cached entries.
	thread_context_t filler;
	thread_context_t drainer;

	REQUIRE(filler.initialize(tree, 0) == true);
	REQUIRE(drainer.initialize(tree, 0) == true);

	static constexpr uint32_t k_num_warm_up_joblets = 2048;

	std::vector<joblet_t> warm_up(k_num_warm_up_joblets);
	std::vector<joblet_t> fill(k_num_joblets_per_subtree);
	joblet_t late_joblet;

	// Populate and drain so drainer ends the sweep with local entries in its release cache.
	for (uint32_t index = 0; index < k_num_warm_up_joblets; ++index)
		tree.add(filler, warm_up[index], (uint32_t)joblet_priority_t::normal);

	filler.flush();

	while (tree.try_remove(drainer) != nullptr)
		;

	const uint32_t num_held = k_num_joblets_per_subtree - tree.get_stats().num_free_entries;

	REQUIRE(num_held != 0);

	// Saturate all free slots that remain in the tree and force filler to spill.
	for (uint32_t index = 0; index < k_num_joblets_per_subtree; ++index)
		tree.add(filler, fill[index], (uint32_t)joblet_priority_t::normal);

	const uint32_t num_spilled_before = tree.get_stats().num_spilled_joblets;

	// drainer holds local entries in its release cache, so this add must use one instead of spill.
	tree.add(drainer, late_joblet, (uint32_t)joblet_priority_t::normal);

	CHECK(tree.get_stats().num_spilled_joblets == num_spilled_before);

	while (tree.try_remove(drainer) != nullptr)
		;
	while (tree.try_remove(filler) != nullptr)
		;

	drainer.flush();
	filler.flush();
}
#endif
