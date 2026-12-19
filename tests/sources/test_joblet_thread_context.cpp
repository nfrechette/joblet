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
#include <memory>
#include <thread>
#include <vector>

using namespace joblet;
using namespace joblet_test;

// These tests verify thread_context_t lifecycle, tree binding, explicit subtree indices,
// subtree aliasing, and free-entry cache flushes.

TEST_CASE("tree refuses an empty context", "[joblet_thread_context][unit]")
{
	tree_t tree(0);

	// A default-constructed context and a context rejected by a zero-subtree tree both leave the tree
	// pointer null. One invalid state avoids an extra branch on the hot path.
	thread_context_t context;

	CHECK(context.is_valid() == false);
	CHECK(context.initialize(tree) == false);
	CHECK(context.is_valid() == false);

	// An explicit subtree index also fails when the tree has no subtrees.
	CHECK(context.initialize(tree, 0) == false);

	// Constructors cannot return a bool, so callers check is_valid() after construction.
	thread_context_t constructed_context(tree);
	thread_context_t constructed_at_index_context(tree, 0);

	CHECK(constructed_context.is_valid() == false);
	CHECK(constructed_at_index_context.is_valid() == false);

	joblet_t joblet;

#if JOBLET_TEST_CAN_FORK
	// With k_validate_context enabled, an unbound context traps instead of failing silently.
	// Without validation, these calls are undefined behavior in release builds.
	if constexpr (test_settings_t::k_validate_context)
	{
		CHECK(terminates_with_trap([&]() { tree.add(context, joblet, (uint32_t)joblet_priority_t::normal); }));
		CHECK(terminates_with_trap([&]() { (void)tree.try_remove(context); }));
	}
#endif

	CHECK(tree.get_stats().num_total_joblets == 0);

	// The failed add did not touch the joblet, so a valid tree accepts it.
	tree_t usable_tree(1);

	thread_context_t usable_context;

	REQUIRE(usable_context.initialize(usable_tree) == true);
	CHECK(usable_context.is_valid() == true);

	usable_tree.add(usable_context, joblet, (uint32_t)joblet_priority_t::normal);

	CHECK(usable_tree.get_stats().num_total_joblets == 1);
	CHECK(usable_tree.try_remove(usable_context) == &joblet);

	// Flush cached free entries before the tree destructor checks slot accounting.
	usable_context.flush();
}

// Build this test only when k_validate_context is true and fork is available, because invalid
// context calls are undefined behavior without validation.
#if JOBLET_TEST_TRAPS_INVALID_CONTEXT && JOBLET_TEST_CAN_FORK
TEST_CASE("tree traps a context registered with another tree", "[joblet_thread_context][unit]")
{
	// The hot-path guard compares the context tree pointer against the target tree and traps on mismatch.
	tree_t first_tree(1);
	tree_t second_tree(1);

	thread_context_t context;

	REQUIRE(context.initialize(first_tree) == true);

	joblet_t joblet;

	CHECK(terminates_with_trap([&]() { second_tree.add(context, joblet, (uint32_t)joblet_priority_t::normal); }));
	CHECK(terminates_with_trap([&]() { (void)second_tree.try_remove(context); }));

	CHECK(second_tree.get_stats().num_total_joblets == 0);
	CHECK(first_tree.get_stats().num_total_joblets == 0);

	// The context remains usable with the tree it is bound to.
	first_tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);

	CHECK(first_tree.get_stats().num_total_joblets == 1);
	CHECK(first_tree.try_remove(context) == &joblet);

	// Re-initialization moves the context to second_tree, so first_tree now traps on it.
	REQUIRE(context.initialize(second_tree) == true);

	CHECK(terminates_with_trap([&]() { first_tree.add(context, joblet, (uint32_t)joblet_priority_t::normal); }));
	CHECK(terminates_with_trap([&]() { (void)first_tree.try_remove(context); }));

	second_tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);

	CHECK(second_tree.get_stats().num_total_joblets == 1);
	CHECK(second_tree.try_remove(context) == &joblet);

	// Re-initialization already flushed entries back to first_tree; flush remaining entries to second_tree.
	context.flush();
}
#endif

TEST_CASE("tree re-registers a context against another tree", "[joblet_thread_context][unit]")
{
	// A worker that outlives one tree can bind its context to a new tree with a different subtree count.
	std::unique_ptr<tree_t> tree = std::make_unique<tree_t>(4);

	thread_context_t context;

	REQUIRE(context.initialize(*tree) == true);

	joblet_t joblet;

	tree->add(context, joblet, (uint32_t)joblet_priority_t::normal);
	CHECK(tree->try_remove(context) == &joblet);

	// Flush before tree destruction so the context holds no entries from the old tree.
	context.flush();
	tree = std::make_unique<tree_t>(1);

	REQUIRE(context.initialize(*tree) == true);

	tree->add(context, joblet, (uint32_t)joblet_priority_t::high);

	CHECK(tree->get_stats().num_total_joblets == 1);
	CHECK(tree->try_remove(context) == &joblet);

	context.flush();
}

TEST_CASE("tree two contexts on one thread", "[joblet_thread_context][unit]")
{
	// Registration belongs to the context rather than the thread, so two contexts on one thread carry
	// independent descent lanes.
	tree_t tree(1);

	// One leaf of joblets makes the removal order depend only on each context's joblet lane.
	static constexpr uint32_t k_num_joblets = 64;

	std::vector<joblet_t> joblets(k_num_joblets);

	thread_context_t first_context;
	thread_context_t second_context;

	// Two consecutive registrations on one subtree assign adjacent joblet lanes.
	REQUIRE(first_context.initialize(tree) == true);
	REQUIRE(second_context.initialize(tree) == true);

	for (uint32_t i = 0; i < k_num_joblets; ++i)
		tree.add(first_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// Alternate removals across both contexts; each lane advances independently, so outputs interleave.
	uint32_t num_out_of_order = 0;

	for (uint32_t i = 0; i < k_num_joblets / 2; ++i)
	{
		joblet_t* first = tree.try_remove(first_context);
		joblet_t* second = tree.try_remove(second_context);

		REQUIRE(first != nullptr);
		REQUIRE(second != nullptr);

		if ((first - joblets.data()) != std::ptrdiff_t(i * 2))
			++num_out_of_order;

		if ((second - joblets.data()) != std::ptrdiff_t(i * 2 + 1))
			++num_out_of_order;
	}

	CHECK(num_out_of_order == 0);

	first_context.flush();
	second_context.flush();

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
}

TEST_CASE("tree context initialized at construction", "[joblet_thread_context][unit]")
{
	// Both tree-bound constructors initialize the context so it is usable without a separate initialize call.
	tree_t tree(2);

	thread_context_t first_context(tree);
	thread_context_t second_context(tree, 1);

	REQUIRE(first_context.is_valid() == true);
	REQUIRE(second_context.is_valid() == true);

	joblet_t first_joblet;
	joblet_t second_joblet;

	tree.add(first_context, first_joblet, (uint32_t)joblet_priority_t::normal);
	tree.add(second_context, second_joblet, (uint32_t)joblet_priority_t::normal);

	// Each context drains its own subtree before it steals, so each returns its own joblet.
	CHECK(tree.try_remove(second_context) == &second_joblet);
	CHECK(tree.try_remove(first_context) == &first_joblet);

	first_context.flush();
	second_context.flush();

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
}

TEST_CASE("tree registers a thread at the caller's own index", "[joblet_thread_context][unit]")
{
	// Explicit subtree indices let a thread pool pin each worker to a chosen subtree without advancing
	// the round-robin counter. Register in descending order so an ignored index would assign subtrees
	// in reverse; the final counter-based context then proves which context owns subtree 0.
	static constexpr uint32_t k_num_subtrees = 4;

	tree_t tree(k_num_subtrees);

	thread_context_t contexts[k_num_subtrees];
	joblet_t joblets[k_num_subtrees];

	for (uint32_t i = k_num_subtrees; i-- > 0;)
	{
		REQUIRE(contexts[i].initialize(tree, i) == true);

		tree.add(contexts[i], joblets[i], (uint32_t)joblet_priority_t::normal);
	}

	// Explicit indices do not advance the round-robin counter, so this context receives subtree 0.
	thread_context_t counter_context;

	REQUIRE(counter_context.initialize(tree) == true);

	CHECK(tree.try_remove(counter_context) == &joblets[0]);

	// Each remaining context drains its own assigned subtree before it steals.
	for (uint32_t i = 1; i < k_num_subtrees; ++i)
		CHECK(tree.try_remove(contexts[i]) == &joblets[i]);

	for (thread_context_t& context : contexts)
		context.flush();

	counter_context.flush();

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
}

TEST_CASE("tree registers two threads at one index", "[joblet_thread_context][unit]")
{
	// Two contexts with the same explicit index alias both the subtree and the start lane.
	// Together they must remove every joblet exactly once with no duplicates or misses.
	tree_t tree(2);

	thread_context_t first_context;
	thread_context_t second_context;

	REQUIRE(first_context.initialize(tree, 1) == true);
	REQUIRE(second_context.initialize(tree, 1) == true);

	// Put one leaf of joblets in the shared subtree so both contexts contend on the same masks.
	static constexpr uint32_t k_num_joblets = 64;

	std::vector<joblet_t> joblets(k_num_joblets);
	for (uint32_t i = 0; i < k_num_joblets; ++i)
		tree.add(first_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	std::vector<uint32_t> num_times_removed(k_num_joblets, 0);

	// Alternate contexts on every removal so their lanes overlap across the full leaf.
	for (uint32_t i = 0; i < k_num_joblets; ++i)
	{
		thread_context_t& context = (i % 2) == 0 ? first_context : second_context;

		joblet_t* joblet = tree.try_remove(context);

		REQUIRE(joblet != nullptr);

		const std::ptrdiff_t index = joblet - joblets.data();

		REQUIRE(index >= 0);
		REQUIRE(index < (std::ptrdiff_t)k_num_joblets);

		++num_times_removed[uint32_t(index)];
	}

	uint32_t num_missed = 0;
	uint32_t num_duplicated = 0;
	for (uint32_t i = 0; i < k_num_joblets; ++i)
	{
		if (num_times_removed[i] == 0)
			++num_missed;
		else if (num_times_removed[i] != 1)
			++num_duplicated;
	}

	CHECK(num_missed == 0);
	CHECK(num_duplicated == 0);

	first_context.flush();
	second_context.flush();

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
}

TEST_CASE("tree wraps an index past the last subtree", "[joblet_thread_context][unit]")
{
	// An explicit index past the last subtree wraps around the subtree count and advances the lane,
	// just as the round-robin counter does.
	tree_t tree(2);

	thread_context_t first_context;
	thread_context_t second_context;

	REQUIRE(first_context.initialize(tree, 0) == true);
	REQUIRE(second_context.initialize(tree, 2) == true);

	// One leaf of joblets isolates the lane offset between the two contexts.
	static constexpr uint32_t k_num_joblets = 64;

	std::vector<joblet_t> joblets(k_num_joblets);
	for (uint32_t i = 0; i < k_num_joblets; ++i)
		tree.add(first_context, joblets[i], (uint32_t)joblet_priority_t::normal);

	// Interleaved outputs prove that index 2 wrapped to subtree 0 and moved up by one lane.
	uint32_t num_out_of_order = 0;

	for (uint32_t i = 0; i < k_num_joblets / 2; ++i)
	{
		joblet_t* first = tree.try_remove(first_context);
		joblet_t* second = tree.try_remove(second_context);

		REQUIRE(first != nullptr);
		REQUIRE(second != nullptr);

		if ((first - joblets.data()) != std::ptrdiff_t(i * 2))
			++num_out_of_order;

		if ((second - joblets.data()) != std::ptrdiff_t(i * 2 + 1))
			++num_out_of_order;
	}

	CHECK(num_out_of_order == 0);

	first_context.flush();
	second_context.flush();

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
}

TEST_CASE("tree two threads aliasing one subtree", "[joblet_thread_context][unit]")
{
	// Repeat to increase the chance of concurrent mask contention.
	int iteration = GENERATE(range(0, 100)); (void)iteration;

	// One subtree forces every thread to alias the same allocation and work masks.
	tree_t tree(1);

	thread_context_t main_context(tree);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_subtrees == 1);

	// One producer and one consumer share a single subtree so every add and remove contends on the
	// same masks. This exercises single-subtree aliasing; the clear-vs-add stranding race needs thread
	// oversubscription and is covered by the oversubscription tests instead.
	std::vector<joblet_t> joblets(k_num_test_joblets);
	std::vector<std::atomic<bool>> joblet_removed(joblets.size());
	std::atomic<uint32_t> num_removed(0);
	std::atomic<uint32_t> num_removed_twice(0);
	std::atomic<uint32_t> num_unknown(0);
	std::atomic<bool> producer_finished(false);

	// Catch2 assertions are not thread-safe, so workers record errors in atomics for the main thread.
	auto consume_joblet = [&](joblet_t* joblet)
	{
		const std::ptrdiff_t index = joblet - joblets.data();
		if (index < 0 || index >= (std::ptrdiff_t)joblets.size())
			num_unknown.fetch_add(1, std::memory_order_relaxed);
		else if (joblet_removed[index].exchange(true, std::memory_order_acq_rel))
			num_removed_twice.fetch_add(1, std::memory_order_relaxed);

		num_removed.fetch_add(1, std::memory_order_relaxed);
	};

	// Cycle through all priorities so adds and clears contend across every priority mask.
	auto worker_body_add = [&]()
	{
		thread_context_t context(tree);

		for (uint32_t i = 0; i < k_num_test_joblets; ++i)
			tree.add(context, joblets[i], (i % k_num_priorities));

		producer_finished.store(true, std::memory_order_release);
	};

	static constexpr uint32_t k_num_empty_removals_before_giving_up = 1024;

	auto worker_body_remove = [&]()
	{
		thread_context_t context(tree);

		uint32_t num_empty_removals = 0;

		while (true)
		{
			joblet_t* joblet = tree.try_remove(context);
			if (joblet != nullptr)
			{
				num_empty_removals = 0;
				consume_joblet(joblet);
				continue;
			}

			// An empty try_remove is best-effort while the producer runs. Stop only after the producer
			// finishes and consecutive empty attempts reach the threshold.
			if (producer_finished.load(std::memory_order_acquire) && ++num_empty_removals >= k_num_empty_removals_before_giving_up)
				break;
		}
	};

	{
		std::thread producer(worker_body_add);
		std::thread consumer(worker_body_remove);

		producer.join();
		consumer.join();
	}

	// Drain any remaining joblets on the main thread now that both workers have joined.
	while (joblet_t* joblet = tree.try_remove(main_context))
		consume_joblet(joblet);

	CHECK(num_unknown.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed_twice.load(std::memory_order_relaxed) == 0);
	CHECK(num_removed.load(std::memory_order_relaxed) == k_num_test_joblets);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	// Flush cached entries and refill the subtree to full capacity to prove that concurrent aliasing
	// did not leak or duplicate any slots.
	main_context.flush();

	std::vector<joblet_t> refill(k_num_joblets_per_subtree);
	for (uint32_t i = 0; i < k_num_joblets_per_subtree; ++i)
		tree.add(main_context, refill[i], (uint32_t)joblet_priority_t::normal);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == k_num_joblets_per_subtree);

	while (tree.try_remove(main_context) != nullptr)
		;

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);

	main_context.flush();
}

// The tests below cover context-side free-entry cache flushes (explicit flush, destructor,
// re-initialization, and post-destruction safety). Tree-side cache behavior is in
// test_joblet_tree_free_entry_cache.cpp.

TEST_CASE("context flush returns every entry it holds", "[joblet_thread_context][unit]")
{
	tree_t tree(1);

	thread_context_t context(tree);

	joblet_t joblet;

	// The first add caches a batch of free entries, so tree stats show fewer free entries until flush.
	tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_free_entries < tree_capacity(stats) - 1);

	CHECK(tree.try_remove(context) == &joblet);

	context.flush();

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// A second flush on an empty cache is a safe no-op.
	context.flush();

	stats = tree.get_stats();

	CHECK(stats.num_free_entries == tree_capacity(stats));
}

TEST_CASE("context destructor returns every entry it holds", "[joblet_thread_context][unit]")
{
	// A worker-scoped context returns its cached free entries automatically on destruction.
	tree_t tree(1);

	{
		thread_context_t context(tree);

		joblet_t joblet;

		tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);

		CHECK(tree.try_remove(context) == &joblet);

		const tree_stats_t held_stats = tree.get_stats();

		CHECK(held_stats.num_free_entries < tree_capacity(held_stats));
	}

	const tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));
}

TEST_CASE("context initialize returns every entry it holds", "[joblet_thread_context][unit]")
{
	// Re-initialization must flush cached entries to the old binding before it replaces the tree state.
	tree_t tree(2);

	thread_context_t context;

	REQUIRE(context.initialize(tree, 0) == true);

	joblet_t joblet;

	tree.add(context, joblet, (uint32_t)joblet_priority_t::normal);

	CHECK(tree.try_remove(context) == &joblet);

	tree_stats_t stats = tree.get_stats();

	CHECK(stats.num_free_entries < tree_capacity(stats));

	// Bind the context to another subtree on the same tree and verify that cached entries return.
	REQUIRE(context.initialize(tree, 1) == true);

	stats = tree.get_stats();

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));

	context.flush();
}

TEST_CASE("context flush does nothing without a registration", "[joblet_thread_context][unit]")
{
	// Flush must be safe on an unbound context so partial setup cleanup can call it unconditionally.
	thread_context_t unregistered;

	unregistered.flush();

	CHECK(unregistered.is_valid() == false);

	// Flush must also be safe after a failed initialize call.
	tree_t tree(0);

	thread_context_t refused;

	CHECK(refused.initialize(tree) == false);

	refused.flush();

	CHECK(refused.is_valid() == false);
}

TEST_CASE("context flush does nothing after its tree is destroyed", "[joblet_thread_context][unit]")
{
	// After a context flushes and its tree is destroyed, later flush calls must not touch the freed
	// memory or a new tree constructed at the same address.
	tree_buffer_t buffer(tree_t::calculate_size(4));

	tree_t* tree = tree_t::make(buffer.data(), buffer.size(), 4);

	REQUIRE(tree != nullptr);

	thread_context_t context(*tree);

	joblet_t joblet;

	tree->add(context, joblet, (uint32_t)joblet_priority_t::normal);
	CHECK(tree->try_remove(context) == &joblet);

	// Flush before tree destruction so the tree destructor sees all slots returned.
	context.flush();
	tree_t::destroy(tree);

	context.flush();

	// A new tree at the same address must remain untouched when the empty context flushes again.
	tree = tree_t::make(buffer.data(), buffer.size(), 1);

	REQUIRE(tree != nullptr);

	context.flush();

	const tree_stats_t stats = tree->get_stats();

	CHECK(stats.num_free_entries == tree_capacity(stats));

	tree_t::destroy(tree);
}

TEST_CASE("context re-registers after its tree is destroyed without returning stale entries", "[joblet_thread_context][unit]")
{
	// A flushed context bound to a destroyed tree must not return stale entries into a new, smaller
	// tree at the same address during re-initialization.
	tree_buffer_t buffer(tree_t::calculate_size(4));

	tree_t* tree = tree_t::make(buffer.data(), buffer.size(), 4);

	REQUIRE(tree != nullptr);

	thread_context_t context;

	REQUIRE(context.initialize(*tree, 3) == true);

	joblet_t joblet;

	tree->add(context, joblet, (uint32_t)joblet_priority_t::normal);
	CHECK(tree->try_remove(context) == &joblet);

	context.flush();
	tree_t::destroy(tree);

	// Use fewer subtrees so a stale leaf index from the old tree would fall out of bounds.
	tree = tree_t::make(buffer.data(), buffer.size(), 1);

	REQUIRE(tree != nullptr);
	REQUIRE(context.initialize(*tree) == true);

	tree_stats_t stats = tree->get_stats();

	CHECK(stats.num_subtrees == 1);
	CHECK(stats.num_free_entries == tree_capacity(stats));
	CHECK(num_accounted_entries(stats) == tree_capacity(stats));

	// Verify that the context works normally with the new tree.
	tree->add(context, joblet, (uint32_t)joblet_priority_t::high);

	CHECK(tree->get_stats().num_total_joblets == 1);
	CHECK(tree->try_remove(context) == &joblet);

	stats = flushed_stats(*tree, { &context });

	CHECK(stats.num_total_joblets == 0);
	CHECK(stats.num_free_entries == tree_capacity(stats));

	tree_t::destroy(tree);
}

#if defined(JOBLET_HAS_ASSERT_CHECKS) && JOBLET_TEST_CAN_FORK
TEST_CASE("assert checks catch context generation mismatch at reused tree address", "[joblet_thread_context][unit]")
{
	// A new tree at the same address and size passes pointer and subtree bounds checks.
	// In debug builds, the monotonic tree generation ID catches the stale context on every operation.
	tree_buffer_t buffer(tree_t::calculate_size(2));
	tree_t* tree = tree_t::make(buffer.data(), buffer.size(), 2);
	REQUIRE(tree != nullptr);

	thread_context_t stale_context(*tree);
	REQUIRE(stale_context.is_valid());

	stale_context.flush();
	tree_t::destroy(tree);

	tree = tree_t::make(buffer.data(), buffer.size(), 2);
	REQUIRE(tree != nullptr);

	joblet_t joblet;
	joblet_t* batch[1] = { &joblet };

	CHECK(terminates_with_trap([&]() { tree->add(stale_context, joblet, (uint32_t)joblet_priority_t::normal); }));
	CHECK(terminates_with_trap([&]() { tree->add(stale_context, batch, 1, (uint32_t)joblet_priority_t::normal); }));
	CHECK(terminates_with_trap([&]() { (void)tree->try_remove(stale_context); }));
	CHECK(terminates_with_trap([&]() { (void)tree->try_remove(stale_context, tree_t::k_all_priorities_mask); }));

	tree_t::destroy(tree);
}

TEST_CASE("assert checks catch tree destruction with unflushed contexts", "[joblet_thread_context][unit]")
{
	// Case 1: context holds cached free entries and does not flush before tree destruction.
	CHECK(terminates_with_trap([]()
	{
		tree_buffer_t buffer(tree_t::calculate_size(1));
		tree_t* tree = tree_t::make(buffer.data(), buffer.size(), 1);
		thread_context_t context(*tree);

		joblet_t joblet;
		tree->add(context, joblet, (uint32_t)joblet_priority_t::normal);
		(void)tree->try_remove(context);

		// Omit context.flush() before tree destruction.
		tree_t::destroy(tree);
	}));

	// Case 2: context is bound to the tree with no cached entries and does not flush.
	CHECK(terminates_with_trap([]()
	{
		tree_buffer_t buffer(tree_t::calculate_size(1));
		tree_t* tree = tree_t::make(buffer.data(), buffer.size(), 1);
		thread_context_t context(*tree);

		// Omit context.flush() before tree destruction.
		tree_t::destroy(tree);
	}));

	// Case 3: context flushes once, then runs again without a second flush before tree destruction.
	CHECK(terminates_with_trap([]()
	{
		tree_buffer_t buffer(tree_t::calculate_size(1));
		tree_t* tree = tree_t::make(buffer.data(), buffer.size(), 1);
		thread_context_t context(*tree);

		context.flush();

		joblet_t joblet;
		tree->add(context, joblet, (uint32_t)joblet_priority_t::normal);
		(void)tree->try_remove(context);

		// Omit the second context.flush() before tree destruction.
		tree_t::destroy(tree);
	}));
}
#endif
